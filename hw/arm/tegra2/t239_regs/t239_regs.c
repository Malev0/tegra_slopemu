/*
 * T239 register file: a block whose registers only need to hold their
 * values. Used for blocks the firmware polls in a loop (the fan
 * tachometer, the PWM controllers), where the unimplemented-device log
 * would print every access. The first read of each register and the
 * first writes are logged instead.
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
#include "t239_regs.h"

OBJECT_DECLARE_SIMPLE_TYPE(T239RegsState, T239_REGS)

#define MAX_WRITE_LOGS 64

struct T239RegsState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    char *name;
    uint32_t size;
    uint32_t reset0;          /* value of the register at offset 0 */
    uint32_t num_init;        /* "init": offset, value pairs applied at reset */
    uint32_t *init;

    uint32_t *regs;
    unsigned long *read_seen;
    unsigned write_logs;
    hwaddr poll_off;          /* polling detector: same register read in a row */
    uint32_t poll_count;
    unsigned poll_logs;
};

static uint64_t t239_regs_read(void *opaque, hwaddr off, unsigned size)
{
    T239RegsState *s = opaque;
    uint32_t v = s->regs[off / 4];

    if (!test_and_set_bit(off / 4, s->read_seen)) {
        qemu_log_mask(LOG_UNIMP, "%s: first read of 0x%03" HWADDR_PRIx " = 0x%08x\n",
                      s->name, off, v);
    }
    if (off == s->poll_off) {
        if (++s->poll_count == 1000 && s->poll_logs < 32) {
            s->poll_logs++;
            qemu_log_mask(LOG_UNIMP, "%s: 0x%03" HWADDR_PRIx " polled 1000 times, still 0x%08x\n",
                          s->name, off, v);
        }
    } else {
        s->poll_off = off;
        s->poll_count = 1;
    }
    return v;
}

static void t239_regs_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    T239RegsState *s = opaque;

    if (s->regs[off / 4] != v && s->write_logs < MAX_WRITE_LOGS) {
        s->write_logs++;
        qemu_log_mask(LOG_UNIMP, "%s: write 0x%03" HWADDR_PRIx " = 0x%08x\n",
                      s->name, off, (uint32_t)v);
    }
    s->regs[off / 4] = v;
}

static const MemoryRegionOps t239_regs_ops = {
    .read = t239_regs_read,
    .write = t239_regs_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void t239_regs_reset(DeviceState *dev)
{
    T239RegsState *s = T239_REGS(dev);

    uint32_t i;

    memset(s->regs, 0, s->size);
    s->regs[0] = s->reset0;
    s->poll_off = (hwaddr)-1;
    s->poll_count = 0;
    for (i = 0; i + 1 < s->num_init; i += 2) {
        if (s->init[i] < s->size) {
            s->regs[s->init[i] / 4] = s->init[i + 1];
        }
    }
}

static void t239_regs_realize(DeviceState *dev, Error **errp)
{
    T239RegsState *s = T239_REGS(dev);

    if (!s->name || s->size < 4 || (s->size & 3)) {
        error_setg(errp, "t239-regs needs a name and a size that is a multiple of 4");
        return;
    }
    s->regs = g_new0(uint32_t, s->size / 4);
    s->read_seen = bitmap_new(s->size / 4);
    memory_region_init_io(&s->iomem, OBJECT(dev), &t239_regs_ops, s, s->name, s->size);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
}

static const VMStateDescription vmstate_t239_regs = {
    .name = "t239-regs",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_VBUFFER_UINT32(regs, T239RegsState, 1, NULL, size),
        VMSTATE_END_OF_LIST()
    }
};

static Property t239_regs_props[] = {
    DEFINE_PROP_STRING("name", T239RegsState, name),
    DEFINE_PROP_UINT32("size", T239RegsState, size, 0x10000),
    DEFINE_PROP_UINT32("reset0", T239RegsState, reset0, 0),
    DEFINE_PROP_ARRAY("init", T239RegsState, num_init, init, qdev_prop_uint32, uint32_t),
    DEFINE_PROP_END_OF_LIST(),
};

static void t239_regs_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = t239_regs_realize;
    dc->reset = t239_regs_reset;
    dc->vmsd = &vmstate_t239_regs;
    device_class_set_props(dc, t239_regs_props);
    dc->desc = "T239 register file";
}

static const TypeInfo t239_regs_info = {
    .name = TYPE_T239_REGS,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(T239RegsState),
    .class_init = t239_regs_class_init,
};

static void t239_regs_register_types(void)
{
    type_register_static(&t239_regs_info);
}

type_init(t239_regs_register_types)
