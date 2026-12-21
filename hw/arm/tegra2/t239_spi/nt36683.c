/*
 * Novatek NT36683 touch controller, SPI interface (console touch panel,
 * chip select 0 of SPI 0x03230000 in the device tree).
 *
 * The controller exposes a flat memory space up to 0x40000 bytes. Every
 * transfer starts with one command byte:
 *   0xff            set page: the next two bytes give address bits 22:15
 *                   and 14:7
 *   0x80 | offset   write the following bytes from page + offset
 *   offset          read: one dummy byte follows, then data from
 *                   page + offset
 * Addresses increase by one per data byte.
 *
 * hid resets the controller (0x69 then 0x5a written to SWRST_N8 at
 * 0x3f0fe) and then reads the six-byte chip ID at 0x1f64e, or 0x3f004 on
 * newer parts. It accepts byte 0 = 0x00 and bytes 3-5 = 83 66 03 (NT36683).
 * hid then downloads the controller firmware into its memory and has the
 * hardware CRC engine check it, region by region: it writes the start
 * (0x3f114/0x3f118/0x3f12c), length and expected CRC, sets 0x3f136 = 1
 * and polls 0x3f134 bit 1 (done), or polls 0x3f133 bits 0 and 1 (busy) for
 * the later regions. The engine here finishes at once and never reports a
 * mismatch; the firmware itself is not run.
 *
 * Setting BOOT_RDY (0x3f10d bit 0) starts the downloaded firmware. Its event
 * buffer is at 0x25100, laid out as in Novatek's NT36xxx drivers: host
 * command at +0x50, reset state at +0x60 (0xa3 once running normally; hid
 * clears it and waits for 0xa3 again), firmware information at +0x78
 * (version, then its complement, which hid checks) and the project ID at
 * +0x9a. Host commands are taken at once. Writing 0x69 to SWRST_N8 resets to
 * the bootloader. The firmware information values are placeholders: hid
 * reads them, but what it requires of them is not known yet.
 *
 * Host command 0x73 uses a second mailbox at 0x26c28: hid writes the reply
 * length to +2 and parameters from +3, sets +0 = 1, waits for +1 = 2, reads
 * the reply from +0x17 and sets +0 = 2. What the command asks for is not
 * known; requests are logged and answered with zeros, except the one below.
 *
 * hid:sys 1362 returns the three reply bytes of the request with parameters
 * 00 0a 00 de b0 3f, one per word, and omm waits (up to 4 x 3 s, then
 * panics with 0xffaca) for bits 3, 4 and 7 of the first. The firmware's
 * reply on the console is not known; those three bits are set here so omm
 * sees the touch panel come up.
 *
 * Everything else is plain memory for now, with each address range hid
 * reads and writes logged the first time ("-d guest_errors").
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "hw/ssi/ssi.h"
#include "migration/vmstate.h"

#define TYPE_NT36683 "nt36683"
OBJECT_DECLARE_SIMPLE_TYPE(Nt36683State, NT36683)

#define MEM_SIZE            0x40000
#define ADDR_CHIP_ID_OLD    0x1f64e
#define ADDR_CHIP_ID        0x3f004
#define ADDR_SWRST_N8       0x3f0fe
#define ADDR_CRC_BUSY       0x3f133     /* bit 0, bit 1: regions 2 and 3 busy */
#define ADDR_CRC_STATUS     0x3f134     /* bit 1: region 1 done */
#define ADDR_CRC_START      0x3f136

#define ADDR_BOOT_RDY       0x3f10d

#define CRC_STATUS_DONE     (1u << 1)

#define SWRST_BOOTLOADER    0x69

#define EVENT_BUF           0x25100
#define ADDR_HOST_CMD       (EVENT_BUF + 0x50)
#define ADDR_RESET_STATE    (EVENT_BUF + 0x60)
#define ADDR_FW_INFO        (EVENT_BUF + 0x78)
#define ADDR_PROJECT_ID     (EVENT_BUF + 0x9a)

#define RESET_STATE_NORMAL_RUN 0xa3

#define ADDR_MBOX           0x26c28     /* request: 1 = start, 2 = done */
#define ADDR_MBOX_STATUS    (ADDR_MBOX + 1)
#define ADDR_MBOX_LENGTH    (ADDR_MBOX + 2)
#define ADDR_MBOX_PARAMS    (ADDR_MBOX + 3)
#define ADDR_MBOX_REPLY     (ADDR_MBOX + 0x17)
#define MBOX_PARAMS_SIZE    (ADDR_MBOX_REPLY - ADDR_MBOX_PARAMS)

#define MBOX_STATUS_DONE    2

/* The request behind hid:sys 1362, and the bits omm waits for. */
static const uint8_t panel_state_request[] = { 0x00, 0x0a, 0x00, 0xde, 0xb0, 0x3f };
#define PANEL_STATE_READY   0x98

enum {
    PHASE_CMD,      /* expecting the command byte */
    PHASE_PAGE_HI,
    PHASE_PAGE_LO,
    PHASE_DUMMY,    /* read: the byte before data */
    PHASE_DATA,
};

struct Nt36683State {
    SSIPeripheral parent_obj;

    uint8_t mem[MEM_SIZE];
    uint32_t page;

    int phase;
    bool reading;
    uint32_t addr;          /* next data address */
    uint32_t start;         /* first data address of this transfer */
    uint32_t count;         /* data bytes in this transfer */
    uint8_t page_hi;
    bool running;           /* downloaded firmware started */

    uint8_t seen[MEM_SIZE / 8];
    unsigned writes_logged;
};

static void nt36683_reset_memory(Nt36683State *s)
{
    static const uint8_t chip_id[6] = { 0x00, 0xff, 0xff, 0x83, 0x66, 0x03 };

    memset(s->mem, 0, sizeof(s->mem));
    memcpy(&s->mem[ADDR_CHIP_ID_OLD], chip_id, sizeof(chip_id));
    memcpy(&s->mem[ADDR_CHIP_ID], chip_id, sizeof(chip_id));
    s->running = false;
}

static void nt36683_start_firmware(Nt36683State *s)
{
    static const uint8_t fw_info[] = {
        0x10, 0xef,     /* firmware version and its complement */
        18, 32,         /* sensing channels, x and y */
        0x04, 0x38,     /* maximum x, 1080 */
        0x07, 0x80,     /* maximum y, 1920 */
    };

    s->running = true;
    memset(&s->mem[ADDR_FW_INFO], 0, 39);
    memcpy(&s->mem[ADDR_FW_INFO], fw_info, sizeof(fw_info));
    s->mem[ADDR_RESET_STATE] = RESET_STATE_NORMAL_RUN;
}

/* What the controller does once a write transfer completes. */
static void nt36683_write_done(Nt36683State *s)
{
    uint32_t end = s->start + s->count;

#define WROTE(a) (s->start <= (a) && (a) < end)
    if (WROTE(ADDR_SWRST_N8) && s->mem[ADDR_SWRST_N8] == SWRST_BOOTLOADER) {
        s->running = false;
        s->mem[ADDR_RESET_STATE] = 0;
    }
    if (WROTE(ADDR_BOOT_RDY) && (s->mem[ADDR_BOOT_RDY] & 1)) {
        nt36683_start_firmware(s);
    }
    if (s->running && WROTE(ADDR_RESET_STATE)) {
        s->mem[ADDR_RESET_STATE] = RESET_STATE_NORMAL_RUN;
    }
    if (s->running && WROTE(ADDR_MBOX) && s->mem[ADDR_MBOX] == 1) {
        unsigned i;

        qemu_log_mask(LOG_UNIMP, "nt36683: command 0x%02x, reply length %u, parameters",
                      s->mem[ADDR_HOST_CMD], s->mem[ADDR_MBOX_LENGTH]);
        for (i = 0; i < MBOX_PARAMS_SIZE; i++) {
            qemu_log_mask(LOG_UNIMP, " %02x", s->mem[ADDR_MBOX_PARAMS + i]);
        }
        qemu_log_mask(LOG_UNIMP, "\n");
        memset(&s->mem[ADDR_MBOX_REPLY], 0, s->mem[ADDR_MBOX_LENGTH]);
        if (memcmp(&s->mem[ADDR_MBOX_PARAMS], panel_state_request,
                   sizeof(panel_state_request)) == 0) {
            s->mem[ADDR_MBOX_REPLY] = PANEL_STATE_READY;
        }
        s->mem[ADDR_MBOX_STATUS] = MBOX_STATUS_DONE;
        s->mem[ADDR_HOST_CMD] = 0;
    }
    if (WROTE(ADDR_MBOX) && s->mem[ADDR_MBOX] != 1) {
        s->mem[ADDR_MBOX_STATUS] = 0;
    }
    if (s->running && WROTE(ADDR_HOST_CMD) && !WROTE(ADDR_MBOX)) {
        /* Mailbox commands are taken when the mailbox starts them. */
        if (s->mem[ADDR_HOST_CMD] != 0x73) {
            s->mem[ADDR_HOST_CMD] = 0;
        }
    }
#undef WROTE
}

/* Log a finished transfer if it touched an address not seen before. */
/* T239_TRACE_NT36683: log every transfer (off by default, read once). */
static bool nt36683_trace(void)
{
    static int on = -1;

    if (on < 0) {
        on = getenv("T239_TRACE_NT36683") != NULL;
    }
    return on;
}

static void nt36683_log_transfer(Nt36683State *s)
{
    uint32_t i;
    bool fresh = false;

    if (s->count == 0) {
        return;
    }
    for (i = s->start; i < s->start + s->count && i < MEM_SIZE; i++) {
        if (!(s->seen[i / 8] & (1u << (i % 8)))) {
            s->seen[i / 8] |= 1u << (i % 8);
            fresh = true;
        }
    }
    if (nt36683_trace() && s->count < 512) {
        fresh = true;
    }
    if (!s->reading && s->writes_logged < 512) {
        s->writes_logged++;
        fresh = true;
    }
    if (fresh) {
        qemu_log_mask(LOG_GUEST_ERROR, "nt36683: %s 0x%05x, %u bytes:",
                      s->reading ? "read " : "write", s->start, s->count);
        for (i = 0; i < MIN(s->count, 16); i++) {
            qemu_log_mask(LOG_GUEST_ERROR, " %02x",
                          s->start + i < MEM_SIZE ? s->mem[s->start + i] : 0);
        }
        qemu_log_mask(LOG_GUEST_ERROR, "%s\n", s->count > 16 ? " ..." : "");
    }
}

static uint32_t nt36683_transfer(SSIPeripheral *dev, uint32_t val)
{
    Nt36683State *s = NT36683(dev);
    uint8_t ret = 0;

    switch (s->phase) {
    case PHASE_CMD:
        if (val == 0xff) {
            s->phase = PHASE_PAGE_HI;
        } else {
            s->reading = !(val & 0x80);
            s->addr = s->start = s->page + (val & 0x7f);
            s->count = 0;
            s->phase = s->reading ? PHASE_DUMMY : PHASE_DATA;
        }
        break;
    case PHASE_PAGE_HI:
        s->page_hi = val;
        s->phase = PHASE_PAGE_LO;
        break;
    case PHASE_PAGE_LO:
        s->page = ((uint32_t)s->page_hi << 15) | ((val & 0xff) << 7);
        s->phase = PHASE_CMD;       /* further bytes are ignored */
        break;
    case PHASE_DUMMY:
        s->phase = PHASE_DATA;
        break;
    case PHASE_DATA:
        if (s->addr < MEM_SIZE) {
            if (s->reading) {
                ret = s->mem[s->addr];
            } else {
                s->mem[s->addr] = val;
                if (s->addr == ADDR_CRC_START && (val & 1)) {
                    s->mem[ADDR_CRC_STATUS] |= CRC_STATUS_DONE;
                    s->mem[ADDR_CRC_BUSY] = 0;
                    s->mem[ADDR_CRC_START] = 0;
                }
            }
        }
        s->addr++;
        s->count++;
        break;
    }
    return ret;
}

static int nt36683_set_cs(SSIPeripheral *dev, bool select)
{
    Nt36683State *s = NT36683(dev);

    if (!select) {
        if (s->phase == PHASE_DATA) {
            nt36683_log_transfer(s);
            if (!s->reading) {
                nt36683_write_done(s);
            }
        }
        s->phase = PHASE_CMD;
    }
    return 0;
}

static void nt36683_realize(SSIPeripheral *dev, Error **errp)
{
    Nt36683State *s = NT36683(dev);

    nt36683_reset_memory(s);
    s->phase = PHASE_CMD;
}

static int nt36683_post_load(void *opaque, int version_id)
{
    Nt36683State *s = opaque;

    /*
     * page is (0..0xff) << 15 | (0..0xff) << 7, start is page + 0..0x7f, so
     * both fit in 23 bits. addr keeps counting past MEM_SIZE (and wraps)
     * during long transfers, so it has no useful bound.
     */
    if (s->phase < PHASE_CMD || s->phase > PHASE_DATA ||
        s->page > 0x7fffff || s->start > 0x7fffff) {
        error_report("nt36683: invalid saved state (phase %d, page 0x%x, "
                     "start 0x%x)", s->phase, s->page, s->start);
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_nt36683 = {
    .name = "t239-nt36683",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = nt36683_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_SSI_PERIPHERAL(parent_obj, Nt36683State),
        VMSTATE_UINT8_ARRAY(mem, Nt36683State, MEM_SIZE),
        VMSTATE_UINT32(page, Nt36683State),
        VMSTATE_INT32(phase, Nt36683State),
        VMSTATE_BOOL(reading, Nt36683State),
        VMSTATE_UINT32(addr, Nt36683State),
        VMSTATE_UINT32(start, Nt36683State),
        VMSTATE_UINT32(count, Nt36683State),
        VMSTATE_UINT8(page_hi, Nt36683State),
        VMSTATE_BOOL(running, Nt36683State),
        VMSTATE_END_OF_LIST()
    }
};

static void nt36683_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    SSIPeripheralClass *k = SSI_PERIPHERAL_CLASS(klass);

    k->realize = nt36683_realize;
    k->transfer = nt36683_transfer;
    k->set_cs = nt36683_set_cs;
    k->cs_polarity = SSI_CS_LOW;
    dc->vmsd = &vmstate_nt36683;
    dc->desc = "Novatek NT36683 touch controller (SPI)";
}

static const TypeInfo nt36683_info = {
    .name = TYPE_NT36683,
    .parent = TYPE_SSI_PERIPHERAL,
    .instance_size = sizeof(Nt36683State),
    .class_init = nt36683_class_init,
};

static void nt36683_register_types(void)
{
    type_register_static(&nt36683_info);
}

type_init(nt36683_register_types)
