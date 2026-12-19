/*
 * Cypress CCG6 USB-C PD controller (Switch 2, I2C 0x08), Host Processor
 * Interface (HPI) side.
 *
 * Registers are 16-bit addressed (low byte first on the wire). Device
 * registers sit at 0x0000, port n's at (n + 1) * 0x1000. What the Switch 2
 * usb.gen2 driver (nnd::pd::ccg6) needs at bring-up, from its code:
 *   0x0000 DEVICE_MODE: bits 1:0 active image (2 = FW2), bits 3:2 nonzero
 *          for two ports (the driver keeps an event per port and waits on
 *          port 1's, so the model must report both);
 *   0x0006 INTR_REG: bit 0 device event, bit n+1 port n event; write 1 to
 *          clear;
 *   0x0007 JUMP_TO_BOOT ('J' starts a firmware update), 0x0008 RESET_REQ
 *          ('R', then 1 for a device reset);
 *   0x0010 versions (bootloader, FW1, FW2; 8 bytes each), FW2 at 0x0020 -
 *          the driver flashes the controller unless FW2 is exactly the
 *          version it carries;
 *   0x002c command register, with its data written to 0x0800 first;
 *   0x007e RESPONSE (code, length): 0x80 reset complete, 0x02 success;
 *   0xf000 UCSI mailbox: VERSION, CCI (0xf004), CONTROL (0xf008),
 *          MESSAGE_IN (0xf010), MESSAGE_OUT (0xf020). A CONTROL write runs
 *          the command at once and raises INTR_REG bit 7.
 * Events raise INTR_REG and pull the interrupt line (active low) until the
 * host clears them; queued events follow one at a time.
 *
 * Writes to command registers this model doesn't know are answered with
 * success and logged (-d unimp) so the protocol can be filled in.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/bswap.h"
#include "hw/i2c/i2c.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"
#include "qom/object.h"
#include "ccg6.h"

OBJECT_DECLARE_SIMPLE_TYPE(Ccg6State, CCG6)

#define REG_SPACE_SIZE      0x10000

#define REG_DEVICE_MODE     0x0000
#define REG_SILICON_ID      0x0002
#define REG_INTR            0x0006
#define REG_JUMP_TO_BOOT    0x0007
#define REG_RESET_REQ       0x0008
#define REG_VERSIONS        0x0010
#define REG_FW2_VERSION     0x0020
#define REG_COMMAND         0x002c
#define REG_RESPONSE        0x007e
#define REG_WRITE_DATA      0x0800
#define REG_WRITE_DATA_END  0x1000

/* UCSI mailbox (the PPM side of the UCSI interface), CCG layout. */
#define REG_UCSI_VERSION    0xf000
#define REG_UCSI_CCI        0xf004
#define REG_UCSI_CONTROL    0xf008
#define REG_UCSI_MSG_IN     0xf010
#define REG_UCSI_MSG_OUT    0xf020

#define INTR_UCSI           (1u << 7)

#define CCI_DATA_LEN_SHIFT  8
#define CCI_NOT_SUPPORTED   (1u << 25)
#define CCI_CANCEL_COMPLETE (1u << 26)
#define CCI_RESET_COMPLETE  (1u << 27)
#define CCI_ACK_COMPLETE    (1u << 29)
#define CCI_ERROR           (1u << 30)
#define CCI_CMD_COMPLETE    (1u << 31)

enum {
    UCSI_PPM_RESET = 0x01,
    UCSI_CANCEL = 0x02,
    UCSI_CONNECTOR_RESET = 0x03,
    UCSI_ACK_CC_CI = 0x04,
    UCSI_SET_NOTIFICATION_ENABLE = 0x05,
    UCSI_GET_CAPABILITY = 0x06,
    UCSI_GET_CONNECTOR_CAPABILITY = 0x07,
    UCSI_GET_ALTERNATE_MODES = 0x0c,
    UCSI_GET_CAM_SUPPORTED = 0x0d,
    UCSI_GET_CURRENT_CAM = 0x0e,
    UCSI_GET_PDOS = 0x10,
    UCSI_GET_CABLE_PROPERTY = 0x11,
    UCSI_GET_CONNECTOR_STATUS = 0x12,
    UCSI_GET_ERROR_STATUS = 0x13,
};

#define RESPONSE_SUCCESS        0x02
#define RESPONSE_RESET_COMPLETE 0x80

#define EVENT_QUEUE_SIZE    16

typedef struct Ccg6Event {
    uint8_t code;
    uint8_t length;
} Ccg6Event;

struct Ccg6State {
    I2CSlave parent_obj;
    qemu_irq irq;

    uint8_t regs[REG_SPACE_SIZE];
    uint8_t intr_before_write;
    uint16_t ucsi_notifications;

    /* Current transfer. */
    uint32_t addr;
    uint32_t addr_bytes;
    uint32_t write_start;
    uint32_t write_len;

    Ccg6Event queue[EVENT_QUEUE_SIZE];
    uint32_t queue_head;
    uint32_t queue_len;
};

/* FW2 version the Switch 2 23.0.1 usb.gen2 expects (it flashes otherwise). */
static const uint8_t ccg6_fw2_version[8] = { 0xde, 0x00, 0x00, 0x35, 0x61, 0x63, 0x01, 0x15 };

static void ccg6_update_irq(Ccg6State *s)
{
    /* Active low. */
    qemu_set_irq(s->irq, s->regs[REG_INTR] == 0);
}

static void ccg6_post_next(Ccg6State *s)
{
    Ccg6Event *ev;

    if ((s->regs[REG_INTR] & 1) || s->queue_len == 0) {
        return;
    }
    ev = &s->queue[s->queue_head];
    s->queue_head = (s->queue_head + 1) % EVENT_QUEUE_SIZE;
    s->queue_len--;

    s->regs[REG_RESPONSE] = ev->code;
    s->regs[REG_RESPONSE + 1] = ev->length;
    s->regs[REG_INTR] |= 1;
    ccg6_update_irq(s);
}

static void ccg6_queue_event(Ccg6State *s, uint8_t code, uint8_t length)
{
    if (s->queue_len == EVENT_QUEUE_SIZE) {
        qemu_log_mask(LOG_GUEST_ERROR, "ccg6: event queue full, dropping 0x%02x\n", code);
        return;
    }
    s->queue[(s->queue_head + s->queue_len) % EVENT_QUEUE_SIZE] = (Ccg6Event){ code, length };
    s->queue_len++;
    ccg6_post_next(s);
}

static void ccg6_set_cci(Ccg6State *s, uint32_t cci)
{
    stl_le_p(&s->regs[REG_UCSI_CCI], cci);
    s->regs[REG_INTR] |= INTR_UCSI;
    ccg6_update_irq(s);
}

/* The host wrote UCSI CONTROL: run the command and post its CCI. */
static void ccg6_ucsi_command(Ccg6State *s)
{
    uint8_t *ctrl = &s->regs[REG_UCSI_CONTROL];
    uint8_t *msg = &s->regs[REG_UCSI_MSG_IN];
    uint8_t cmd = ctrl[0];
    uint32_t len = 0;
    uint32_t cci = CCI_CMD_COMPLETE;

    memset(msg, 0, 16);
    switch (cmd) {
    case UCSI_PPM_RESET:
        s->ucsi_notifications = 0;
        cci = CCI_RESET_COMPLETE;
        break;
    case UCSI_CANCEL:
        cci = CCI_CMD_COMPLETE | CCI_CANCEL_COMPLETE;
        break;
    case UCSI_ACK_CC_CI:
        cci = CCI_ACK_COMPLETE;
        break;
    case UCSI_SET_NOTIFICATION_ENABLE:
        s->ucsi_notifications = lduw_le_p(&ctrl[2]);
        break;
    case UCSI_CONNECTOR_RESET:
        break;
    case UCSI_GET_CAPABILITY:
        /* bmAttributes: PD, USB type-C current; one connector; UCSI 1.1, PD 3.0 */
        stl_le_p(&msg[0], (1u << 1) | (1u << 6));
        msg[4] = 2;                       /* bNumConnectors */
        msg[5] = 0;                       /* bmOptionalFeatures */
        msg[8] = 0;                       /* bNumAltModes */
        stw_le_p(&msg[10], 0x0200);       /* bcdBCVersion */
        stw_le_p(&msg[12], 0x0300);       /* bcdPDVersion */
        stw_le_p(&msg[14], 0x0110);       /* bcdUSBTypeCVersion */
        len = 16;
        break;
    case UCSI_GET_CONNECTOR_CAPABILITY:
        /* DRP, USB2/3 capable, provider and consumer */
        msg[0] = (1u << 2) | (1u << 5) | (1u << 6);
        msg[1] = (1u << 0) | (1u << 1);
        len = 2;
        break;
    case UCSI_GET_CONNECTOR_STATUS:
        /* No change pending, nothing attached. */
        len = 9;
        break;
    case UCSI_GET_ALTERNATE_MODES:
    case UCSI_GET_CAM_SUPPORTED:
    case UCSI_GET_CURRENT_CAM:
    case UCSI_GET_PDOS:
    case UCSI_GET_CABLE_PROPERTY:
    case UCSI_GET_ERROR_STATUS:
        len = 0;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "ccg6: UCSI command 0x%02x not supported\n", cmd);
        cci = CCI_CMD_COMPLETE | CCI_NOT_SUPPORTED | CCI_ERROR;
        break;
    }
    qemu_log_mask(LOG_UNIMP, "ccg6: UCSI command 0x%02x (%02x %02x %02x %02x) -> cci 0x%08x\n",
                  cmd, ctrl[1], ctrl[2], ctrl[3], ctrl[4], cci | (len << CCI_DATA_LEN_SHIFT));
    ccg6_set_cci(s, cci | (len << CCI_DATA_LEN_SHIFT));
}

static void ccg6_power_on(Ccg6State *s)
{
    memset(s->regs, 0, sizeof(s->regs));
    s->queue_head = s->queue_len = 0;

    /* FW2 running, two ports (Switch 2 has USB-C on the bottom and the top). */
    s->regs[REG_DEVICE_MODE] = 0x02 | (1u << 2);
    s->regs[REG_SILICON_ID] = 0x00;
    s->regs[REG_SILICON_ID + 1] = 0x30;
    memcpy(&s->regs[REG_VERSIONS + 8], ccg6_fw2_version, 8);   /* FW1 */
    memcpy(&s->regs[REG_FW2_VERSION], ccg6_fw2_version, 8);    /* FW2 */
    stw_le_p(&s->regs[REG_UCSI_VERSION], 0x0110);              /* UCSI 1.1 */
    s->ucsi_notifications = 0;

    ccg6_update_irq(s);
    ccg6_queue_event(s, RESPONSE_RESET_COMPLETE, 0);
}

/* A write transfer ended: act on the registers it wrote. */
static void ccg6_handle_write(Ccg6State *s, uint32_t reg, uint32_t len)
{
    if (reg == REG_INTR) {
        /* Write 1 to clear. The value was stored by the transfer: undo that. */
        uint8_t clear = s->regs[REG_INTR];
        s->regs[REG_INTR] = s->intr_before_write & ~clear;
        ccg6_update_irq(s);
        ccg6_post_next(s);
        return;
    }
    if (reg >= REG_WRITE_DATA && reg < REG_WRITE_DATA_END) {
        return;     /* command data */
    }
    if (reg >= REG_UCSI_MSG_OUT && reg < REG_UCSI_MSG_OUT + 16) {
        return;     /* UCSI command data */
    }
    if (reg == REG_UCSI_CONTROL) {
        ccg6_ucsi_command(s);
        return;
    }
    if (reg == REG_RESET_REQ) {
        if (s->regs[REG_RESET_REQ] == 'R' && len >= 2 && s->regs[REG_RESET_REQ + 1] == 1) {
            qemu_log_mask(LOG_UNIMP, "ccg6: device reset\n");
            ccg6_power_on(s);
        } else {
            ccg6_queue_event(s, RESPONSE_SUCCESS, 0);
        }
        return;
    }
    if (reg == REG_JUMP_TO_BOOT) {
        qemu_log_mask(LOG_UNIMP, "ccg6: jump to boot (0x%02x) - firmware update not modelled\n",
                      s->regs[REG_JUMP_TO_BOOT]);
        ccg6_queue_event(s, RESPONSE_SUCCESS, 0);
        return;
    }

    {
        char line[96];
        int n = snprintf(line, sizeof(line), "ccg6: command 0x%04x:", reg);
        for (uint32_t i = 0; i < len && i < 8 && n < (int)sizeof(line) - 4; i++) {
            n += snprintf(line + n, sizeof(line) - n, " %02x", s->regs[(reg + i) % REG_SPACE_SIZE]);
        }
        qemu_log_mask(LOG_UNIMP, "%s\n", line);
    }
    ccg6_queue_event(s, RESPONSE_SUCCESS, 0);
}

static int ccg6_send(I2CSlave *i2c, uint8_t data)
{
    Ccg6State *s = CCG6(i2c);

    if (s->addr_bytes < 2) {
        if (s->addr_bytes == 0) {
            s->addr = data;
        } else {
            s->addr |= data << 8;
        }
        s->addr_bytes++;
        s->write_start = s->addr;
        return 0;
    }
    if (s->addr % REG_SPACE_SIZE == REG_INTR) {
        /* Keep INTR's value aside; ccg6_handle_write clears the bits written. */
        s->intr_before_write = s->regs[REG_INTR];
    }
    s->regs[s->addr % REG_SPACE_SIZE] = data;
    s->addr++;
    s->write_len++;
    return 0;
}

static uint8_t ccg6_recv(I2CSlave *i2c)
{
    Ccg6State *s = CCG6(i2c);
    uint8_t value = s->regs[s->addr % REG_SPACE_SIZE];

    s->addr++;
    return value;
}

static int ccg6_event(I2CSlave *i2c, enum i2c_event event)
{
    Ccg6State *s = CCG6(i2c);

    switch (event) {
    case I2C_START_SEND:
        s->addr_bytes = 0;
        s->write_len = 0;
        break;
    case I2C_FINISH:
        if (s->write_len > 0) {
            ccg6_handle_write(s, s->write_start % REG_SPACE_SIZE, s->write_len);
            s->write_len = 0;
        }
        break;
    default:
        break;
    }
    return 0;
}

static void ccg6_reset(DeviceState *dev)
{
    ccg6_power_on(CCG6(dev));
}

static void ccg6_realize(DeviceState *dev, Error **errp)
{
    Ccg6State *s = CCG6(dev);

    qdev_init_gpio_out_named(dev, &s->irq, "int", 1);
}

static const VMStateDescription vmstate_ccg6 = {
    .name = TYPE_CCG6,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, Ccg6State),
        VMSTATE_UINT8_ARRAY(regs, Ccg6State, REG_SPACE_SIZE),
        VMSTATE_UINT8(intr_before_write, Ccg6State),
        VMSTATE_UINT16(ucsi_notifications, Ccg6State),
        VMSTATE_UINT32(addr, Ccg6State),
        VMSTATE_UINT32(addr_bytes, Ccg6State),
        VMSTATE_UINT32(write_start, Ccg6State),
        VMSTATE_UINT32(write_len, Ccg6State),
        VMSTATE_UINT32(queue_head, Ccg6State),
        VMSTATE_UINT32(queue_len, Ccg6State),
        VMSTATE_END_OF_LIST()
    }
};

static void ccg6_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);

    dc->realize = ccg6_realize;
    dc->reset = ccg6_reset;
    dc->vmsd = &vmstate_ccg6;
    sc->send = ccg6_send;
    sc->recv = ccg6_recv;
    sc->event = ccg6_event;
}

static const TypeInfo ccg6_info = {
    .name          = TYPE_CCG6,
    .parent        = TYPE_I2C_SLAVE,
    .instance_size = sizeof(Ccg6State),
    .class_init    = ccg6_class_init,
};

static void ccg6_register_types(void)
{
    type_register_static(&ccg6_info);
}

type_init(ccg6_register_types)
