/*
 * T239 MIPI pad calibration (0x03990000).
 *
 * vi2 resets the block, programs the DSI pad configuration, starts a
 * calibration through 0x20 bit 0 and reads the status at 0x28 once.
 * vi2 polls while bit 0 (active) is set, then requires bit 16 (done)
 * and writes the status back to clear it; otherwise the modeset fails
 * and vi2 retries the whole display bring-up. The model keeps every
 * register, completes a calibration at once and reports the status in
 * T239_MIPICAL_STATUS (default T239_MIPICAL_DONE). T239_TRACE_MIPICAL=1 logs accesses with the
 * caller's LR.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/sysbus.h"
#include "migration/vmstate.h"
#include "hw/core/cpu.h"
#include "target/arm/cpu.h"

#define TYPE_T239_MIPICAL "t239-mipical"
OBJECT_DECLARE_SIMPLE_TYPE(T239MipiCalState, T239_MIPICAL)

#define MIPICAL_SIZE        0x100
#define MIPICAL_START       0x20
#define MIPICAL_STATUS      0x28
#define T239_MIPICAL_DONE   0x00010000u  /* bit 16 done, bit 0 active */

struct T239MipiCalState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    uint32_t regs[MIPICAL_SIZE / 4];
    uint32_t done_status;
    bool trace;
};

static uint64_t mipical_lr(void)
{
    return current_cpu ? ARM_CPU(current_cpu)->env.xregs[30] : 0;
}

static uint64_t mipical_read(void *opaque, hwaddr off, unsigned size)
{
    T239MipiCalState *s = opaque;
    uint32_t v = s->regs[off / 4];

    if (s->trace) {
        qemu_log_mask(LOG_UNIMP, "t239-mipical: read 0x%02" HWADDR_PRIx
                      " = 0x%08x lr 0x%" PRIx64 "\n", off, v, mipical_lr());
    }
    return v;
}

static void mipical_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    T239MipiCalState *s = opaque;

    if (s->trace) {
        qemu_log_mask(LOG_UNIMP, "t239-mipical: write 0x%02" HWADDR_PRIx
                      " = 0x%08x lr 0x%" PRIx64 "\n", off, (uint32_t)v,
                      mipical_lr());
    }
    if (off == MIPICAL_START) {
        /* The calibration completes at once; the start bit self-clears. */
        s->regs[off / 4] = v & ~1u;
        if (v & 1) {
            s->regs[MIPICAL_STATUS / 4] = s->done_status;
        }
        return;
    }
    if (off == MIPICAL_STATUS) {
        s->regs[off / 4] &= ~(uint32_t)v; /* write one to clear */
        return;
    }
    s->regs[off / 4] = v;
}

static const MemoryRegionOps mipical_ops = {
    .read = mipical_read,
    .write = mipical_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void mipical_reset(DeviceState *dev)
{
    T239MipiCalState *s = T239_MIPICAL(dev);

    memset(s->regs, 0, sizeof(s->regs));
}

static void mipical_realize(DeviceState *dev, Error **errp)
{
    T239MipiCalState *s = T239_MIPICAL(dev);
    const char *status = getenv("T239_MIPICAL_STATUS");
    const char *trace = getenv("T239_TRACE_MIPICAL");

    s->done_status = status ? strtoul(status, NULL, 0) : T239_MIPICAL_DONE;
    s->trace = trace && *trace && *trace != '0';
    memory_region_init_io(&s->iomem, OBJECT(dev), &mipical_ops, s,
                          TYPE_T239_MIPICAL, MIPICAL_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
}

static const VMStateDescription vmstate_mipical = {
    .name = TYPE_T239_MIPICAL,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, T239MipiCalState, MIPICAL_SIZE / 4),
        VMSTATE_END_OF_LIST()
    },
};

static void mipical_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = mipical_realize;
    dc->reset = mipical_reset;
    dc->vmsd = &vmstate_mipical;
}

static const TypeInfo mipical_info = {
    .name = TYPE_T239_MIPICAL,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(T239MipiCalState),
    .class_init = mipical_class_init,
};

static void mipical_register_types(void)
{
    type_register_static(&mipical_info);
}

type_init(mipical_register_types)
