/*
 * NVIDIA T239 HDA (HDMI/DP audio) controller, register level.
 *
 * The block at 0x03510000 has three parts, as on other Tegra parts:
 *   0x0000  IPFS wrapper (FPCI enable, interrupt mask): plain storage
 *   0x1000  emulated PCI configuration space; BAR0 sizes as 16 KiB
 *   0x8000  the Intel HD Audio controller registers
 * The ADSP firmware brings it up: it enables FPCI, programs the command
 * register and BAR0, then writes GCTL.CRST and polls until it reads back.
 * GCTL.CRST is modelled; STATESTS reports no codecs (no display attached);
 * the remaining controller registers hold what is written.
 *
 * Set T239_TRACE_HDA=1 to log every access.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "migration/vmstate.h"
#include "qom/object.h"

#define TYPE_T239_HDA "t239-hda"
OBJECT_DECLARE_SIMPLE_TYPE(T239HdaState, T239_HDA)

#define HDA_SIZE        0x10000
#define HDA_CFG         0x1000
#define HDA_CFG_BAR0    (HDA_CFG + 0x10)
#define HDA_CTRL        0x8000

#define HDA_GCAP        0x00    /* 16-bit */
#define HDA_VMIN        0x02
#define HDA_VMAJ        0x03
#define HDA_GCTL        0x08
#define HDA_STATESTS    0x0e    /* 16-bit */
#define HDA_GCTL_CRST   (1u << 0)

struct T239HdaState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq;
    uint8_t regs[HDA_SIZE];
    bool trace;
};

static uint32_t hda_get(T239HdaState *s, hwaddr a, unsigned size)
{
    uint32_t v = 0;

    for (unsigned i = 0; i < size; i++) {
        v |= (uint32_t)s->regs[a + i] << (8 * i);
    }
    return v;
}

static void hda_put(T239HdaState *s, hwaddr a, uint32_t v, unsigned size)
{
    for (unsigned i = 0; i < size; i++) {
        s->regs[a + i] = v >> (8 * i);
    }
}

static void t239_hda_reset_ctrl(T239HdaState *s)
{
    memset(&s->regs[HDA_CTRL], 0, 0x4000);
    /* 4 output, 4 input streams, no bidirectional ones; 64-bit addressing. */
    hda_put(s, HDA_CTRL + HDA_GCAP, 0x4401, 2);
    s->regs[HDA_CTRL + HDA_VMIN] = 0x00;
    s->regs[HDA_CTRL + HDA_VMAJ] = 0x01;
}

static uint64_t t239_hda_read(void *opaque, hwaddr addr, unsigned size)
{
    T239HdaState *s = opaque;
    uint32_t v;

    if (addr == HDA_CFG_BAR0 && hda_get(s, addr, 4) == 0xffffffff) {
        v = 0xffffc000;                         /* 16 KiB memory BAR */
    } else if (addr == HDA_CFG && size >= 2) {
        v = 0x10de | (hda_get(s, addr + 2, size - 2) << 16);
    } else {
        v = hda_get(s, addr, size);
    }
    if (s->trace) {
        qemu_log("t239-hda: read  0x%04" HWADDR_PRIx " = 0x%08x\n", addr, v);
    }
    return v;
}

static void t239_hda_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    T239HdaState *s = opaque;

    if (s->trace) {
        qemu_log("t239-hda: write 0x%04" HWADDR_PRIx " = 0x%08" PRIx64 "\n", addr, val);
    }
    if (addr == HDA_CTRL + HDA_GCTL) {
        if (!(val & HDA_GCTL_CRST)) {
            t239_hda_reset_ctrl(s);             /* entering reset clears the controller */
        }
        hda_put(s, addr, val, size);
        return;
    }
    if (addr == HDA_CTRL + HDA_STATESTS) {
        hda_put(s, addr, hda_get(s, addr, 2) & ~val, 2);   /* write 1 to clear */
        return;
    }
    if (addr == HDA_CTRL + HDA_GCAP || addr == HDA_CTRL + HDA_VMIN ||
        addr == HDA_CTRL + HDA_VMAJ) {
        return;                                 /* read-only */
    }
    hda_put(s, addr, val, size);
}

static const MemoryRegionOps t239_hda_ops = {
    .read = t239_hda_read,
    .write = t239_hda_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static void t239_hda_reset(DeviceState *dev)
{
    T239HdaState *s = T239_HDA(dev);

    memset(s->regs, 0, sizeof(s->regs));
    t239_hda_reset_ctrl(s);
}

static const VMStateDescription vmstate_t239_hda = {
    .name = "t239-hda",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(regs, T239HdaState, HDA_SIZE),
        VMSTATE_END_OF_LIST()
    }
};

static void t239_hda_init(Object *obj)
{
    T239HdaState *s = T239_HDA(obj);

    s->trace = getenv("T239_TRACE_HDA") != NULL;
    memory_region_init_io(&s->iomem, obj, &t239_hda_ops, s, TYPE_T239_HDA, HDA_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static void t239_hda_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->reset = t239_hda_reset;
    dc->vmsd = &vmstate_t239_hda;
}

static const TypeInfo t239_hda_info = {
    .name          = TYPE_T239_HDA,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(T239HdaState),
    .instance_init = t239_hda_init,
    .class_init    = t239_hda_class_init,
};

static void t239_hda_register_types(void)
{
    type_register_static(&t239_hda_info);
}

type_init(t239_hda_register_types)
