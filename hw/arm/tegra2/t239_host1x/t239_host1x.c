/*
 * T239 host1x syncpoints
 *
 * Host1x syncpoints are 32-bit counters that engines and the CPU increment
 * to signal progress; waiters set a threshold and take an interrupt when
 * the counter reaches it. On T239 the syncpoints are reached through VM
 * apertures at 0x13e40000 + n * 0x10000, mapped by:
 *
 *   n  base        client        interrupt (GIC)
 *   0  0x13e40000  nvservices    352 (SPI 320)
 *   1  0x13e50000  gsv1          360 (SPI 328)
 *   2  0x13e60000  -             368 (SPI 336)
 *   3  0x13e70000  gsv3          376 (SPI 344)
 *   4  0x13e80000  gsv4          384 (SPI 352)
 *   5  0x13e90000  vi2.autogen   392 (SPI 360)
 *
 * All apertures see the same counters and thresholds. Interrupt enables and
 * status are kept per VM, so each client takes only the interrupts it
 * enabled. The layout follows Linux's host1x08 (T234) VM registers, moved
 * where the T239 firmware's accesses show it (thresholds at 0x9088 instead
 * of 0xa088, enable/disable at 0x6e8c/0x6ed0 instead of 0x770c/0x7790):
 *
 *   0x6400 + 4i  CPU_INCR: each set bit increments syncpoint 32 * i + bit
 *   0x6600 + 4i  THRESH_CPU0_INT_STATUS: pending bits, write 1 to clear
 *   0x6e8c + 4i  THRESH_INT_ENABLE_CPU0: write 1 to enable
 *   0x6ed0 + 4i  THRESH_INT_DISABLE: write 1 to disable
 *   0x8080 + 4x  SYNCPT: counter value
 *   0x9088 + 4x  SYNCPT_INT_THRESH: threshold
 *
 * A syncpoint is pending once (int32_t)(value - threshold) >= 0, the
 * comparison host1x drivers rely on. Other registers keep what is written.
 * The syncpoint count (512) covers the 416 the firmware touches.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "t239_host1x.h"

#define NUM_SYNCPTS           512
#define NUM_WORDS             (NUM_SYNCPTS / 32)
#define APERTURE_SIZE         T239_HOST1X_SYNC_STRIDE

#define SYNC_CPU_INCR         0x6400
#define SYNC_INT_STATUS       0x6600
#define SYNC_INT_ENABLE       0x6e8c
#define SYNC_INT_DISABLE      0x6ed0
#define SYNC_SYNCPT           0x8080
#define SYNC_INT_THRESH       0x9088

#define MAX_WRITE_LOGS        256

OBJECT_DECLARE_SIMPLE_TYPE(T239Host1xSyncState, T239_HOST1X_SYNC)

typedef struct T239Host1xSyncVm {
    struct T239Host1xSyncState *s;
    unsigned index;
    MemoryRegion iomem;
    uint32_t *regs;
    uint32_t int_enable[NUM_WORDS];
    uint32_t int_status[NUM_WORDS];
    unsigned write_logs;
    qemu_irq irq;
} T239Host1xSyncVm;

struct T239Host1xSyncState {
    SysBusDevice parent_obj;

    uint32_t syncpt[NUM_SYNCPTS];
    uint32_t thresh[NUM_SYNCPTS];
    T239Host1xSyncVm vm[T239_HOST1X_NUM_VMS];
};

static bool syncpt_reached(T239Host1xSyncState *s, unsigned id)
{
    return (int32_t)(s->syncpt[id] - s->thresh[id]) >= 0;
}

/* Latches pending syncpoints into each VM's status and updates the lines. */
static void host1x_update(T239Host1xSyncState *s)
{
    for (unsigned n = 0; n < T239_HOST1X_NUM_VMS; n++) {
        T239Host1xSyncVm *vm = &s->vm[n];
        bool level = false;

        for (unsigned w = 0; w < NUM_WORDS; w++) {
            uint32_t en = vm->int_enable[w];

            while (en) {
                unsigned bit = ctz32(en);

                en &= en - 1;
                if (syncpt_reached(s, w * 32 + bit)) {
                    vm->int_status[w] |= 1u << bit;
                }
            }
            if (vm->int_status[w] & vm->int_enable[w]) {
                level = true;
            }
        }
        qemu_set_irq(vm->irq, level);
    }
}

static uint64_t host1x_vm_read(void *opaque, hwaddr off, unsigned size)
{
    T239Host1xSyncVm *vm = opaque;
    T239Host1xSyncState *s = vm->s;

    if (off >= SYNC_SYNCPT && off < SYNC_SYNCPT + 4 * NUM_SYNCPTS) {
        return s->syncpt[(off - SYNC_SYNCPT) / 4];
    }
    if (off >= SYNC_INT_THRESH && off < SYNC_INT_THRESH + 4 * NUM_SYNCPTS) {
        return s->thresh[(off - SYNC_INT_THRESH) / 4];
    }
    if (off >= SYNC_INT_STATUS && off < SYNC_INT_STATUS + 4 * NUM_WORDS) {
        return vm->int_status[(off - SYNC_INT_STATUS) / 4];
    }
    if (off >= SYNC_INT_ENABLE && off < SYNC_INT_ENABLE + 4 * NUM_WORDS) {
        return vm->int_enable[(off - SYNC_INT_ENABLE) / 4];
    }
    if (off >= SYNC_CPU_INCR && off < SYNC_CPU_INCR + 4 * NUM_WORDS) {
        return 0;
    }
    return vm->regs[off / 4];
}

static void host1x_vm_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    T239Host1xSyncVm *vm = opaque;
    T239Host1xSyncState *s = vm->s;
    unsigned i;

    if (off >= SYNC_SYNCPT && off < SYNC_SYNCPT + 4 * NUM_SYNCPTS) {
        s->syncpt[(off - SYNC_SYNCPT) / 4] = v;
    } else if (off >= SYNC_INT_THRESH && off < SYNC_INT_THRESH + 4 * NUM_SYNCPTS) {
        s->thresh[(off - SYNC_INT_THRESH) / 4] = v;
    } else if (off >= SYNC_INT_STATUS && off < SYNC_INT_STATUS + 4 * NUM_WORDS) {
        vm->int_status[(off - SYNC_INT_STATUS) / 4] &= ~(uint32_t)v;
    } else if (off >= SYNC_INT_ENABLE && off < SYNC_INT_ENABLE + 4 * NUM_WORDS) {
        vm->int_enable[(off - SYNC_INT_ENABLE) / 4] |= v;
    } else if (off >= SYNC_INT_DISABLE && off < SYNC_INT_DISABLE + 4 * NUM_WORDS) {
        vm->int_enable[(off - SYNC_INT_DISABLE) / 4] &= ~(uint32_t)v;
    } else if (off >= SYNC_CPU_INCR && off < SYNC_CPU_INCR + 4 * NUM_WORDS) {
        i = (off - SYNC_CPU_INCR) / 4;
        for (uint32_t m = v; m; m &= m - 1) {
            s->syncpt[i * 32 + ctz32(m)]++;
        }
    } else {
        vm->regs[off / 4] = v;
        if (vm->write_logs < MAX_WRITE_LOGS) {
            vm->write_logs++;
            qemu_log_mask(LOG_UNIMP, "t239-host1x-vm%u: write 0x%04" HWADDR_PRIx " = 0x%08x\n",
                          vm->index, off, (uint32_t)v);
        }
        return;
    }
    host1x_update(s);
}

static const MemoryRegionOps host1x_vm_ops = {
    .read = host1x_vm_read,
    .write = host1x_vm_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void t239_host1x_sync_reset(DeviceState *dev)
{
    T239Host1xSyncState *s = T239_HOST1X_SYNC(dev);

    memset(s->syncpt, 0, sizeof(s->syncpt));
    memset(s->thresh, 0, sizeof(s->thresh));
    for (unsigned n = 0; n < T239_HOST1X_NUM_VMS; n++) {
        memset(s->vm[n].regs, 0, APERTURE_SIZE);
        memset(s->vm[n].int_enable, 0, sizeof(s->vm[n].int_enable));
        memset(s->vm[n].int_status, 0, sizeof(s->vm[n].int_status));
    }
}

static void t239_host1x_sync_realize(DeviceState *dev, Error **errp)
{
    T239Host1xSyncState *s = T239_HOST1X_SYNC(dev);

    for (unsigned n = 0; n < T239_HOST1X_NUM_VMS; n++) {
        T239Host1xSyncVm *vm = &s->vm[n];
        char name[32];

        vm->s = s;
        vm->index = n;
        vm->regs = g_malloc0(APERTURE_SIZE);
        snprintf(name, sizeof(name), "t239-host1x-vm%u", n);
        memory_region_init_io(&vm->iomem, OBJECT(dev), &host1x_vm_ops, vm, name, APERTURE_SIZE);
        sysbus_init_mmio(SYS_BUS_DEVICE(dev), &vm->iomem);
        sysbus_init_irq(SYS_BUS_DEVICE(dev), &vm->irq);
    }
}

static void t239_host1x_sync_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = t239_host1x_sync_realize;
    dc->reset = t239_host1x_sync_reset;
    dc->desc = "T239 host1x syncpoints (per-VM apertures)";
}

static const TypeInfo t239_host1x_sync_info = {
    .name = TYPE_T239_HOST1X_SYNC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(T239Host1xSyncState),
    .class_init = t239_host1x_sync_class_init,
};

static void t239_host1x_sync_register_types(void)
{
    type_register_static(&t239_host1x_sync_info);
}

type_init(t239_host1x_sync_register_types)
