/*
 * InvenSense ICM-426xx 6-axis IMU, SPI register interface (console sixaxis
 * sensor on SPI 0x0c260000).
 *
 * Which ICM-426xx part the Switch 2 uses is not known; hid reads WHO_AM_I
 * (0x75) first. The ID is a property so it can be changed once hid's
 * expectation is known. Every register hid reads or writes is logged the
 * first time ("-d guest_errors") so its init sequence can be studied.
 *
 * Register banks: REG_BANK_SEL (0x76) selects one of 8 banks of 0x80
 * registers. Bank 0 holds a still sensor: 1 g on +Z, no rotation, 25 C.
 * Reads auto-increment, writes too. DEVICE_CONFIG.SOFT_RESET (0x11 bit 0)
 * restores defaults and sets INT_STATUS.RESET_DONE.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/ssi/ssi.h"
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"

#define TYPE_ICM426XX "icm426xx"
OBJECT_DECLARE_SIMPLE_TYPE(Icm426xxState, ICM426XX)

#define NUM_BANKS 8
#define BANK_SIZE 0x80

#define REG_DEVICE_CONFIG 0x11
#define REG_TEMP_DATA1    0x1d
#define REG_ACCEL_DATA_Z1 0x23
#define REG_INT_STATUS    0x2d
#define REG_WHO_AM_I      0x75
#define REG_BANK_SEL      0x76

#define INT_STATUS_DATA_RDY   (1u << 3)
#define INT_STATUS_RESET_DONE (1u << 4)

struct Icm426xxState {
    SSIPeripheral parent_obj;

    uint8_t who_am_i;
    uint8_t regs[NUM_BANKS][BANK_SIZE];
    uint8_t bank;

    bool have_cmd;
    bool reading;
    uint8_t addr;

    uint8_t seen_read[NUM_BANKS][BANK_SIZE / 8];
    unsigned writes_logged;
};

static void icm426xx_defaults(Icm426xxState *s)
{
    memset(s->regs, 0, sizeof(s->regs));
    s->bank = 0;
    s->regs[0][REG_WHO_AM_I] = s->who_am_i;
    /* Still, level device: +1 g on Z at the default +-16 g range (2048 LSB/g). */
    s->regs[0][REG_ACCEL_DATA_Z1] = 0x08;
    s->regs[0][REG_ACCEL_DATA_Z1 + 1] = 0x00;
    s->regs[0][REG_INT_STATUS] = INT_STATUS_RESET_DONE | INT_STATUS_DATA_RDY;
}

static uint8_t icm426xx_read(Icm426xxState *s, uint8_t addr)
{
    uint8_t v;

    if (addr >= BANK_SIZE) {
        return 0;
    }
    if (addr == REG_BANK_SEL) {
        return s->bank;
    }
    v = s->regs[s->bank][addr];
    if (!(s->seen_read[s->bank][addr / 8] & (1u << (addr % 8)))) {
        s->seen_read[s->bank][addr / 8] |= 1u << (addr % 8);
        qemu_log_mask(LOG_GUEST_ERROR, "icm426xx: read bank %u reg 0x%02x = 0x%02x\n",
                      s->bank, addr, v);
    }
    if (s->bank == 0 && addr == REG_INT_STATUS) {
        /* Read to clear, except data ready: the sensor always has data. */
        s->regs[0][REG_INT_STATUS] = INT_STATUS_DATA_RDY;
    }
    return v;
}

static void icm426xx_write(Icm426xxState *s, uint8_t addr, uint8_t value)
{
    if (addr >= BANK_SIZE) {
        return;
    }
    if (s->writes_logged < 256) {
        s->writes_logged++;
        qemu_log_mask(LOG_GUEST_ERROR, "icm426xx: write bank %u reg 0x%02x <= 0x%02x\n",
                      s->bank, addr, value);
    }
    if (addr == REG_BANK_SEL) {
        s->bank = value & (NUM_BANKS - 1);
        return;
    }
    if (s->bank == 0 && addr == REG_DEVICE_CONFIG && (value & 1)) {
        icm426xx_defaults(s);
        return;
    }
    if (s->bank == 0 && addr == REG_WHO_AM_I) {
        return;
    }
    s->regs[s->bank][addr] = value;
}

static uint32_t icm426xx_transfer(SSIPeripheral *dev, uint32_t val)
{
    Icm426xxState *s = ICM426XX(dev);
    uint8_t ret = 0xff;

    if (!s->have_cmd) {
        s->have_cmd = true;
        s->reading = val & 0x80;
        s->addr = val & 0x7f;
        return 0xff;
    }
    if (s->reading) {
        ret = icm426xx_read(s, s->addr);
    } else {
        icm426xx_write(s, s->addr, val);
    }
    s->addr = (s->addr + 1) & 0x7f;
    return ret;
}

static int icm426xx_set_cs(SSIPeripheral *dev, bool select)
{
    Icm426xxState *s = ICM426XX(dev);

    if (!select) {
        s->have_cmd = false;
    }
    return 0;
}

static void icm426xx_realize(SSIPeripheral *dev, Error **errp)
{
    Icm426xxState *s = ICM426XX(dev);

    icm426xx_defaults(s);
}

static const VMStateDescription vmstate_icm426xx = {
    .name = "t239-icm426xx",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_SSI_PERIPHERAL(parent_obj, Icm426xxState),
        VMSTATE_UINT8_2DARRAY(regs, Icm426xxState, NUM_BANKS, BANK_SIZE),
        VMSTATE_UINT8(bank, Icm426xxState),
        VMSTATE_BOOL(have_cmd, Icm426xxState),
        VMSTATE_BOOL(reading, Icm426xxState),
        VMSTATE_UINT8(addr, Icm426xxState),
        VMSTATE_END_OF_LIST()
    }
};

static Property icm426xx_props[] = {
    DEFINE_PROP_UINT8("who-am-i", Icm426xxState, who_am_i, 0x47),
    DEFINE_PROP_END_OF_LIST(),
};

static void icm426xx_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    SSIPeripheralClass *k = SSI_PERIPHERAL_CLASS(klass);

    k->realize = icm426xx_realize;
    k->transfer = icm426xx_transfer;
    k->set_cs = icm426xx_set_cs;
    k->cs_polarity = SSI_CS_LOW;
    device_class_set_props(dc, icm426xx_props);
    dc->vmsd = &vmstate_icm426xx;
    dc->desc = "InvenSense ICM-426xx IMU (SPI)";
}

static const TypeInfo icm426xx_info = {
    .name = TYPE_ICM426XX,
    .parent = TYPE_SSI_PERIPHERAL,
    .instance_size = sizeof(Icm426xxState),
    .class_init = icm426xx_class_init,
};

static void icm426xx_register_types(void)
{
    type_register_static(&icm426xx_info);
}

type_init(icm426xx_register_types)
