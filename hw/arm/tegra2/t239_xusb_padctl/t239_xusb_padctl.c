/*
 * NVIDIA T239 (Switch 2) XUSB pad controller (XUSB_PADCTL, 0x03520000).
 *
 * The registers are kept as plain storage so read-modify-write sequences
 * work. The behaviour the Switch 2 usb.gen2 driver waits for, as in Linux's
 * Tegra186+ XUSB pad driver:
 *   0x288 USB2_BIAS_PAD_CTL1: clearing PD_TRK (bit 26) starts USB2 bias pad
 *         tracking, which the hardware reports done in TRK_COMPLETED
 *         (bit 31, write 1 to clear). The model completes it at once.
 *
 * Accesses to registers the model gives no behaviour are logged with
 * -d unimp the first time, to show what the driver touches.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/bitmap.h"
#include "hw/sysbus.h"
#include "migration/vmstate.h"
#include "qom/object.h"
#include "t239_xusb_padctl.h"

OBJECT_DECLARE_SIMPLE_TYPE(T239XusbPadctlState, T239_XUSB_PADCTL)

#define PADCTL_SIZE              0x10000
#define PADCTL_REGS              (PADCTL_SIZE / 4)

#define USB2_BIAS_PAD_CTL1       0x288
#define  USB2_PD_TRK             (1u << 26)
#define  USB2_TRK_COMPLETED      (1u << 31)

struct T239XusbPadctlState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;

    uint32_t regs[PADCTL_REGS];
    unsigned long logged[BITS_TO_LONGS(PADCTL_REGS)];
};

static void t239_xusb_padctl_log_once(T239XusbPadctlState *s, hwaddr offset, const char *what, uint64_t value)
{
    if (!test_and_set_bit(offset / 4, s->logged)) {
        qemu_log_mask(LOG_UNIMP, "t239-xusb-padctl: %s 0x%04" HWADDR_PRIx " (0x%08" PRIx64 ")\n",
                      what, offset, value);
    }
}

static uint64_t t239_xusb_padctl_read(void *opaque, hwaddr offset, unsigned size)
{
    T239XusbPadctlState *s = opaque;
    uint32_t value = s->regs[offset / 4];

    if (offset != USB2_BIAS_PAD_CTL1) {
        t239_xusb_padctl_log_once(s, offset, "read", value);
    }
    return value;
}

static void t239_xusb_padctl_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    T239XusbPadctlState *s = opaque;
    uint32_t old = s->regs[offset / 4];

    switch (offset) {
    case USB2_BIAS_PAD_CTL1:
        /* TRK_COMPLETED is write 1 to clear; the rest is storage. */
        value = (value & ~USB2_TRK_COMPLETED) | (old & USB2_TRK_COMPLETED & ~value);
        if ((old & USB2_PD_TRK) && !(value & USB2_PD_TRK)) {
            /* Tracking powered up: done at once. */
            value |= USB2_TRK_COMPLETED;
        }
        break;
    default:
        t239_xusb_padctl_log_once(s, offset, "write", value);
        break;
    }
    s->regs[offset / 4] = value;
}

static const MemoryRegionOps t239_xusb_padctl_ops = {
    .read = t239_xusb_padctl_read,
    .write = t239_xusb_padctl_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void t239_xusb_padctl_reset(DeviceState *dev)
{
    T239XusbPadctlState *s = T239_XUSB_PADCTL(dev);

    memset(s->regs, 0, sizeof(s->regs));
    /* Bias pad tracking starts powered down. */
    s->regs[USB2_BIAS_PAD_CTL1 / 4] = USB2_PD_TRK;
}

static void t239_xusb_padctl_realize(DeviceState *dev, Error **errp)
{
    T239XusbPadctlState *s = T239_XUSB_PADCTL(dev);

    memory_region_init_io(&s->iomem, OBJECT(dev), &t239_xusb_padctl_ops, s, "t239-xusb-padctl", PADCTL_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
}

static const VMStateDescription vmstate_t239_xusb_padctl = {
    .name = TYPE_T239_XUSB_PADCTL,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, T239XusbPadctlState, PADCTL_REGS),
        VMSTATE_END_OF_LIST()
    }
};

static void t239_xusb_padctl_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = t239_xusb_padctl_realize;
    dc->reset = t239_xusb_padctl_reset;
    dc->vmsd = &vmstate_t239_xusb_padctl;
}

static const TypeInfo t239_xusb_padctl_info = {
    .name          = TYPE_T239_XUSB_PADCTL,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(T239XusbPadctlState),
    .class_init    = t239_xusb_padctl_class_init,
};

static void t239_xusb_padctl_register_types(void)
{
    type_register_static(&t239_xusb_padctl_info);
}

type_init(t239_xusb_padctl_register_types)
