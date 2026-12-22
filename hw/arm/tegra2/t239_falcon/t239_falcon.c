/*
 * T239 Falcon-based engine (VIC and its relatives), high-level.
 *
 * The microcontroller's firmware is not run. Like the original emulator's
 * TSEC and VIC models, the Falcon register block only behaves as the
 * driver expects from a firmware that loaded and halted:
 *   DMATRFCMD (falcon + 0x118): bit 1 IDLE always set, transfers complete
 *                               at once (each one is logged)
 *   CPUCTL    (falcon + 0x100): STARTCPU (bit 1) leaves the CPU HALTED
 *                               (bit 4)
 *   DMACTL    (falcon + 0x10c): IMEM/DMEM scrubbing (bits 2:1) reads done
 *   falcon + 0x788: the boot trigger T239's host1x driver uses for VIC.
 *                   Writing bit 0 starts the CPU; the driver then waits for
 *                   bit 7 and for the firmware to clear the 0xabcd1234 it
 *                   left in falcon + 0x094. Both happen at once here.
 *   riscv + 0x388:  with "riscv" set, the engine boots its RISC-V core instead
 *                   (NVDEC). Bit 0 starts it; the driver then waits for the boot
 *                   ROM's result in riscv + 0x65c to be 3 (passed), and for the
 *                   handshake in falcon + 0x094. Both happen at once here.
 * Everything else holds the value written.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/sysbus.h"
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"
#include "t239_falcon.h"

OBJECT_DECLARE_SIMPLE_TYPE(T239FalconState, T239_FALCON)

#define FALCON_CPUCTL         0x100
#define FALCON_CPUCTL_STARTCPU (1u << 1)
#define FALCON_CPUCTL_HALTED  (1u << 4)
#define FALCON_DMACTL         0x10c
#define FALCON_DMACTL_SCRUB   (3u << 1)
#define FALCON_DMATRFBASE     0x110
#define FALCON_DMATRFMOFFS    0x114
#define FALCON_DMATRFCMD      0x118
#define FALCON_DMATRFCMD_IDLE (1u << 1)
#define FALCON_DMATRFFBOFFS   0x11c
#define FALCON_BOOT_HANDSHAKE 0x094
#define FALCON_BOOT_TRIGGER   0x788
#define FALCON_BOOT_DONE      (1u << 7)
#define RISCV_CPUCTL          0x388
#define RISCV_CPUCTL_START    (1u << 0)
#define RISCV_CPUCTL_ACTIVE   (1u << 7)
#define RISCV_BR_RETCODE      0x65c
#define RISCV_BR_RETCODE_PASS 3
#define RISCV_SIZE            0x700

#define MAX_LOGS              64
#define MAX_WRITE_LOGS        256

struct T239FalconState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    char *name;
    uint32_t size;
    uint32_t falcon;          /* offset of the Falcon register block */
    uint32_t riscv;           /* that of the RISC-V core, 0 if not used */
    uint32_t *regs;
    unsigned long *read_seen;
    unsigned logs;
    unsigned write_logs;
};

static uint64_t t239_falcon_read(void *opaque, hwaddr off, unsigned size)
{
    T239FalconState *s = opaque;
    uint32_t v = s->regs[off / 4];

    if (off == s->falcon + FALCON_DMATRFCMD) {
        v |= FALCON_DMATRFCMD_IDLE;
    } else if (off == s->falcon + FALCON_DMACTL) {
        v &= ~FALCON_DMACTL_SCRUB;
    }
    if (!test_and_set_bit(off / 4, s->read_seen)) {
        qemu_log_mask(LOG_UNIMP, "%s: first read of 0x%04" HWADDR_PRIx " = 0x%08x\n", s->name, off, v);
    }
    return v;
}

static void t239_falcon_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    T239FalconState *s = opaque;

    if (off != s->falcon + FALCON_DMATRFCMD && s->write_logs < MAX_WRITE_LOGS) {
        s->write_logs++;
        qemu_log_mask(LOG_UNIMP, "%s: write 0x%04" HWADDR_PRIx " = 0x%08x\n", s->name, off, (uint32_t)v);
    }
    if (off == s->falcon + FALCON_DMATRFCMD) {
        if (s->logs < MAX_LOGS) {
            s->logs++;
            qemu_log_mask(LOG_UNIMP, "%s: falcon DMA %s 0x%x bytes: base 0x%x00 + 0x%x -> %s 0x%x\n",
                          s->name, (v & (1u << 5)) ? "write" : "read", 4u << (((uint32_t)v >> 8) & 7),
                          s->regs[(s->falcon + FALCON_DMATRFBASE) / 4],
                          s->regs[(s->falcon + FALCON_DMATRFFBOFFS) / 4],
                          (v & (1u << 4)) ? "IMEM" : "DMEM",
                          s->regs[(s->falcon + FALCON_DMATRFMOFFS) / 4]);
        }
    } else if (off == s->falcon + FALCON_BOOT_TRIGGER && (v & 1)) {
        if (s->logs < MAX_LOGS) {
            s->logs++;
            qemu_log_mask(LOG_UNIMP, "%s: falcon boot (not run): handshake 0x%08x answered\n",
                          s->name, s->regs[(s->falcon + FALCON_BOOT_HANDSHAKE) / 4]);
        }
        v |= FALCON_BOOT_DONE;
        s->regs[(s->falcon + FALCON_BOOT_HANDSHAKE) / 4] = 0;
    } else if (s->riscv && off == s->riscv + RISCV_CPUCTL && (v & RISCV_CPUCTL_START)) {
        if (s->logs < MAX_LOGS) {
            s->logs++;
            qemu_log_mask(LOG_UNIMP, "%s: RISC-V core started (not run): reported booted\n",
                          s->name);
        }
        v = (v & ~RISCV_CPUCTL_START) | RISCV_CPUCTL_ACTIVE;
        s->regs[(s->riscv + RISCV_BR_RETCODE) / 4] = RISCV_BR_RETCODE_PASS;
        s->regs[(s->falcon + FALCON_BOOT_HANDSHAKE) / 4] = 0;
    } else if (off == s->falcon + FALCON_CPUCTL && (v & FALCON_CPUCTL_STARTCPU)) {
        if (s->logs < MAX_LOGS) {
            s->logs++;
            qemu_log_mask(LOG_UNIMP, "%s: falcon started (not run): reported halted\n", s->name);
        }
        v = (v & ~FALCON_CPUCTL_STARTCPU) | FALCON_CPUCTL_HALTED;
    }
    s->regs[off / 4] = v;
}

static const MemoryRegionOps t239_falcon_ops = {
    .read = t239_falcon_read,
    .write = t239_falcon_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void t239_falcon_reset(DeviceState *dev)
{
    T239FalconState *s = T239_FALCON(dev);

    memset(s->regs, 0, s->size);
    s->regs[(s->falcon + FALCON_CPUCTL) / 4] = FALCON_CPUCTL_HALTED;
}

static void t239_falcon_realize(DeviceState *dev, Error **errp)
{
    T239FalconState *s = T239_FALCON(dev);

    if (!s->name || s->size < 0x1200 || (s->size & 3) || s->falcon + 0x200 > s->size ||
        (s->riscv && s->riscv + RISCV_SIZE > s->size)) {
        error_setg(errp, "t239-falcon needs a name, a size and a Falcon offset inside it");
        return;
    }
    s->regs = g_new0(uint32_t, s->size / 4);
    s->read_seen = bitmap_new(s->size / 4);
    memory_region_init_io(&s->iomem, OBJECT(dev), &t239_falcon_ops, s, s->name, s->size);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
}

static const VMStateDescription vmstate_t239_falcon = {
    .name = "t239-falcon",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_VBUFFER_UINT32(regs, T239FalconState, 1, NULL, size),
        VMSTATE_END_OF_LIST()
    }
};

static Property t239_falcon_props[] = {
    DEFINE_PROP_STRING("name", T239FalconState, name),
    DEFINE_PROP_UINT32("size", T239FalconState, size, 0x40000),
    DEFINE_PROP_UINT32("falcon", T239FalconState, falcon, 0x1000),
    DEFINE_PROP_UINT32("riscv", T239FalconState, riscv, 0),
    DEFINE_PROP_END_OF_LIST(),
};

static void t239_falcon_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = t239_falcon_realize;
    dc->reset = t239_falcon_reset;
    dc->vmsd = &vmstate_t239_falcon;
    device_class_set_props(dc, t239_falcon_props);
    dc->desc = "T239 Falcon engine (firmware not run)";
}

static const TypeInfo t239_falcon_info = {
    .name = TYPE_T239_FALCON,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(T239FalconState),
    .class_init = t239_falcon_class_init,
};

static void t239_falcon_register_types(void)
{
    type_register_static(&t239_falcon_info);
}

type_init(t239_falcon_register_types)
