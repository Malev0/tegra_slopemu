/*
 * T239 host1x syncpoints
 *
 * Host1x syncpoints are 32-bit counters that engines and the CPU increment
 * to signal progress; waiters set a threshold and take an interrupt when
 * the counter reaches it. On T239 the syncpoints are reached through VM
 * apertures at 0x13e40000 + n * 0x10000, mapped by:
 *
 *   n  base        client        first interrupt (GIC)
 *   0  0x13e40000  nvservices    352 (SPI 320)
 *   1  0x13e50000  gsv1          360 (SPI 328)
 *   2  0x13e60000  -             368 (SPI 336)
 *   3  0x13e70000  gsv3          376 (SPI 344)
 *   4  0x13e80000  gsv4          384 (SPI 352)
 *   5  0x13e90000  vi2.autogen   392 (SPI 360)
 *
 * All apertures see the same counters. Thresholds, interrupt enables,
 * status and routing are kept per VM. Each syncpoint interrupt is
 * routed to one of eight lines in that VM. The layout follows Linux's host1x08 (T234) VM registers, moved
 * where the T239 firmware's accesses show it (thresholds at 0x9088 instead
 * of 0xa088, enable/disable at 0x6e8c/0x6ed0 instead of 0x770c/0x7790):
 *
 *   0x6400 + 4i  CPU_INCR: each set bit increments syncpoint 32 * i + bit
 *   0x6600 + 4i  THRESH_CPU0_INT_STATUS: pending bits, write 1 to clear
 *   0x6644 + 4x  SYNCPT_INTR_DEST: interrupt line (0-7) for syncpoint x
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
#include "qapi/visitor.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "migration/vmstate.h"
#include "hw/core/cpu.h"
#include "target/arm/cpu.h"
#include "hw/qdev-properties.h"
#include "qemu/timer.h"
#include "qemu/main-loop.h"
#include "qemu/rcu.h"
#include "sysemu/runstate.h"
#include "t239_host1x.h"
#include "t239_host1x_channel.h"
#include "../t239_smmu/t239_smmu.h"

#define NUM_SYNCPTS           T239_HOST1X_NUM_SYNCPTS
#define NUM_WORDS             (NUM_SYNCPTS / 32)
#define APERTURE_SIZE         T239_HOST1X_SYNC_STRIDE

#define SYNC_CPU_INCR         0x6400
#define SYNC_INT_STATUS       0x6600
#define SYNC_INTR_DEST        0x6644
#define SYNC_INT_ENABLE       0x6e8c
#define SYNC_INT_DISABLE      0x6ed0
#define SYNC_SYNCPT           0x8080
#define SYNC_INT_THRESH       0x9088

/* Channel n's registers are at n * 0x100, see t239_host1x_channel.c. */
#define NUM_CHANNELS          64
#define CH_DMASTART           0x00
#define CH_DMAPUT             0x08
#define CH_DMAGET             0x10
#define CH_DMACTRL            0x20
#define CH_DMACTRL_STOP       (1u << 0)
#define CH_DMACTRL_GET_RST    (1u << 1)
#define CH_DMACTRL_INIT_GET   (1u << 2)

/*
 * Each VM owns four consecutive-by-eight SMMU streams (host1x and engine
 * contexts), all attached to the client's one address space. VM0 only
 * attaches the second.
 */
#define VM_SMMU_DEVICE(vm)    ((vm) ? 27 + (vm) : 35)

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
    AddressSpace dma_as;
    T239Host1xChannel *ch;    /* This VM's part of the state's channels */
    qemu_irq irq[T239_HOST1X_IRQS_PER_VM];
} T239Host1xSyncVm;

struct T239Host1xSyncState {
    SysBusDevice parent_obj;

    MemoryRegion shim;        /* syncpoint shim: T239_HOST1X_SHIM_STRIDE per syncpoint */
    unsigned shim_logs;
    DeviceState *smmu;
    QemuThread thread;        /* Runs the channels, with the BQL held between long jobs */
    QemuCond work, idle;
    bool busy;                /* A channel runs */
    QEMUTimer *resume;        /* Continues restored channels once the VM runs */

    uint32_t syncpt[NUM_SYNCPTS];
    uint32_t legacy_thresh[NUM_SYNCPTS]; /* Shared thresholds in version 1. */
    T239Host1xSyncVm vm[T239_HOST1X_NUM_VMS];
    T239Host1xChannel ch[T239_HOST1X_NUM_VMS * NUM_CHANNELS];
};

static NotifierList syncpt_notifiers = NOTIFIER_LIST_INITIALIZER(syncpt_notifiers);

void t239_host1x_add_syncpt_notifier(Notifier *notifier)
{
    notifier_list_add(&syncpt_notifiers, notifier);
}

static bool syncpt_reached(T239Host1xSyncVm *vm, unsigned id)
{
    return (int32_t)(vm->s->syncpt[id] - vm->regs[SYNC_INT_THRESH / 4 + id]) >= 0;
}

/* The accessing CPU's link register, to place a guest access in its code. */
static uint64_t host1x_caller_lr(void)
{
    if (!current_cpu) {
        return 0;
    }
    return ARM_CPU(current_cpu)->env.xregs[30];
}

static bool host1x_trace(void)
{
    static int on = -1;

    if (on < 0) {
        on = getenv("T239_TRACE_HOST1X") != NULL;
    }
    return on;
}

static uint64_t channel_reg64(T239Host1xSyncVm *vm, unsigned ch, unsigned reg)
{
    const uint32_t *regs = &vm->regs[(ch * 0x100 + reg) / 4];

    return (uint64_t)regs[1] << 32 | regs[0];
}

static void channel_kick(T239Host1xSyncVm *vm, unsigned n)
{
    T239Host1xChannel *ch = &vm->ch[n];

    if (vm->s->smmu && !(vm->regs[(n * 0x100 + CH_DMACTRL) / 4] & CH_DMACTRL_STOP)) {
        ch->kicked = true;
        qemu_cond_signal(&vm->s->work);
    }
}

static void *channel_thread(void *opaque)
{
    T239Host1xSyncState *s = opaque;

    rcu_register_thread();
    bql_lock();
    for (;;) {
        bool any = false;

        for (unsigned n = 0; n < T239_HOST1X_NUM_VMS * NUM_CHANNELS; n++) {
            T239Host1xChannel *ch = &s->ch[n];

            if (ch->kicked) {
                ch->kicked = false;
                s->busy = any = true;
                t239_host1x_channel_run(ch, channel_reg64(ch->opaque, ch->index, CH_DMAPUT));
            }
        }
        if (!any) {
            s->busy = false;
            qemu_cond_broadcast(&s->idle);
            qemu_cond_wait_bql(&s->work);
        }
    }
    return NULL;
}

/* Wait, with the BQL held, until the channels have run as far as they can. */
static void channels_drain(T239Host1xSyncState *s)
{
    for (;;) {
        bool any = s->busy;

        for (unsigned n = 0; n < T239_HOST1X_NUM_VMS * NUM_CHANNELS && !any; n++) {
            any = s->ch[n].kicked;
        }
        if (!any) {
            return;
        }
        qemu_cond_wait_bql(&s->idle);
    }
}

static void channels_vm_state_changed(void *opaque, bool running, RunState state)
{
    if (!running) {
        channels_drain(opaque);
    }
}

static int t239_host1x_sync_pre_save(void *opaque)
{
    channels_drain(opaque);
    return 0;
}

/* Latches pending syncpoints into each VM's status and updates the lines. */
static void host1x_update(T239Host1xSyncState *s)
{
    for (unsigned n = 0; n < T239_HOST1X_NUM_VMS; n++) {
        T239Host1xSyncVm *vm = &s->vm[n];
        unsigned levels = 0;

        for (unsigned w = 0; w < NUM_WORDS; w++) {
            uint32_t en = vm->int_enable[w];

            while (en) {
                unsigned bit = ctz32(en);
                unsigned id = w * 32 + bit;

                en &= en - 1;
                if (syncpt_reached(vm, id)) {
                    vm->int_status[w] |= 1u << bit;
                }
                if (vm->int_status[w] & (1u << bit)) {
                    unsigned dest = vm->regs[SYNC_INTR_DEST / 4 + id];

                    levels |= 1u << (dest & (T239_HOST1X_IRQS_PER_VM - 1));
                }
            }
        }
        for (unsigned line = 0; line < T239_HOST1X_IRQS_PER_VM; line++) {
            qemu_set_irq(vm->irq[line], (levels >> line) & 1);
        }
        for (unsigned c = 0; c < NUM_CHANNELS; c++) {
            if (vm->ch[c].waiting) {
                channel_kick(vm, c);
            }
        }
    }
}

static uint32_t channel_syncpt_read(void *opaque, unsigned id)
{
    T239Host1xSyncVm *vm = opaque;

    return id < NUM_SYNCPTS ? vm->s->syncpt[id] : 0;
}

static void channel_syncpt_incr(void *opaque, unsigned id)
{
    T239Host1xSyncVm *vm = opaque;

    if (id >= NUM_SYNCPTS) {
        return;
    }
    vm->s->syncpt[id]++;
    if (vm->s->shim_logs < MAX_WRITE_LOGS) {
        vm->s->shim_logs++;
        qemu_log_mask(LOG_UNIMP, "t239-host1x-vm%u: channel incr syncpt %u -> %u\n",
                      vm->index, id, vm->s->syncpt[id]);
    }
    host1x_update(vm->s);
}

static const T239Host1xChannelOps channel_ops = {
    .syncpt_read = channel_syncpt_read,
    .syncpt_incr = channel_syncpt_incr,
};

static uint64_t host1x_vm_read(void *opaque, hwaddr off, unsigned size)
{
    T239Host1xSyncVm *vm = opaque;
    T239Host1xSyncState *s = vm->s;

    if (off >= SYNC_SYNCPT && off < SYNC_SYNCPT + 4 * NUM_SYNCPTS) {
        return s->syncpt[(off - SYNC_SYNCPT) / 4];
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
    if (off < NUM_CHANNELS * 0x100 && (off & 0xf8) == CH_DMAGET) {
        return vm->ch[off / 0x100].get >> ((off & 4) * 8);
    }
    return vm->regs[off / 4];
}

static void host1x_vm_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    T239Host1xSyncVm *vm = opaque;
    T239Host1xSyncState *s = vm->s;
    unsigned i;

    if (off >= SYNC_SYNCPT && off < SYNC_SYNCPT + 4 * NUM_SYNCPTS) {
        i = (off - SYNC_SYNCPT) / 4;
        s->syncpt[i] = v;
        notifier_list_notify(&syncpt_notifiers, &i);
        if (host1x_trace()) {
            qemu_log("t239-host1x-vm%u: set syncpt %u = %u lr 0x%" PRIx64 "\n", vm->index,
                     (unsigned)((off - SYNC_SYNCPT) / 4), (uint32_t)v, host1x_caller_lr());
        }
    } else if (off >= SYNC_INT_THRESH && off < SYNC_INT_THRESH + 4 * NUM_SYNCPTS) {
        vm->regs[off / 4] = v;
        if (host1x_trace()) {
            unsigned id = (off - SYNC_INT_THRESH) / 4;
            qemu_log("t239-host1x-vm%u: thresh syncpt %u = %u (value %u) lr 0x%" PRIx64 "\n",
                     vm->index, id, (uint32_t)v, s->syncpt[id], host1x_caller_lr());
        }
    } else if (off >= SYNC_INT_STATUS && off < SYNC_INT_STATUS + 4 * NUM_WORDS) {
        vm->int_status[(off - SYNC_INT_STATUS) / 4] &= ~(uint32_t)v;
    } else if (off >= SYNC_INTR_DEST && off < SYNC_INTR_DEST + 4 * NUM_SYNCPTS) {
        vm->regs[off / 4] = v;
        if (host1x_trace()) {
            qemu_log("t239-host1x-vm%u: route syncpt %u to line %u\n",
                     vm->index, (unsigned)((off - SYNC_INTR_DEST) / 4),
                     (unsigned)v & (T239_HOST1X_IRQS_PER_VM - 1));
        }
    } else if (off >= SYNC_INT_ENABLE && off < SYNC_INT_ENABLE + 4 * NUM_WORDS) {
        vm->int_enable[(off - SYNC_INT_ENABLE) / 4] |= v;
        if (host1x_trace()) {
            qemu_log("t239-host1x-vm%u: int enable word %u |= 0x%08x\n",
                     vm->index, (unsigned)((off - SYNC_INT_ENABLE) / 4), (uint32_t)v);
        }
    } else if (off >= SYNC_INT_DISABLE && off < SYNC_INT_DISABLE + 4 * NUM_WORDS) {
        vm->int_enable[(off - SYNC_INT_DISABLE) / 4] &= ~(uint32_t)v;
    } else if (off >= SYNC_CPU_INCR && off < SYNC_CPU_INCR + 4 * NUM_WORDS) {
        i = (off - SYNC_CPU_INCR) / 4;
        for (uint32_t m = v; m; m &= m - 1) {
            s->syncpt[i * 32 + ctz32(m)]++;
            if (host1x_trace()) {
                qemu_log("t239-host1x-vm%u: cpu incr syncpt %u -> %u\n", vm->index,
                         i * 32 + ctz32(m), s->syncpt[i * 32 + ctz32(m)]);
            }
        }
    } else {
        vm->regs[off / 4] = v;
        if (vm->write_logs < MAX_WRITE_LOGS) {
            vm->write_logs++;
            qemu_log_mask(LOG_UNIMP, "t239-host1x-vm%u: write 0x%04" HWADDR_PRIx " = 0x%08x\n",
                          vm->index, off, (uint32_t)v);
        }
        if (off < NUM_CHANNELS * 0x100) {
            unsigned c = off / 0x100;

            if ((off & 0xff) == CH_DMACTRL && (v & CH_DMACTRL_GET_RST)) {
                channels_drain(s);
                memset(&vm->ch[c].get, 0, sizeof(vm->ch[c]) - offsetof(T239Host1xChannel, get));
                vm->ch[c].get = channel_reg64(vm, c, (v & CH_DMACTRL_INIT_GET) ? CH_DMAPUT
                                                                             : CH_DMASTART);
            } else if ((off & 0xff) == CH_DMACTRL || (off & 0xff) == CH_DMAPUT) {
                channel_kick(vm, c);
            }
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

/*
 * Syncpoint shim: the GPU (and CPU mappings) see syncpoint n at
 * T239_HOST1X_SHIM_BASE + n * T239_HOST1X_SHIM_STRIDE. A read returns the
 * value; a write (a GPU semaphore release) increments it by one.
 */
static uint64_t host1x_shim_read(void *opaque, hwaddr off, unsigned size)
{
    T239Host1xSyncState *s = opaque;
    unsigned id = off / T239_HOST1X_SHIM_STRIDE;

    if ((off % T239_HOST1X_SHIM_STRIDE) != 0 || id >= NUM_SYNCPTS) {
        return 0;
    }
    return s->syncpt[id];
}

static void host1x_shim_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    T239Host1xSyncState *s = opaque;
    unsigned id = off / T239_HOST1X_SHIM_STRIDE;

    if (id >= NUM_SYNCPTS) {
        return;
    }
    if ((off % T239_HOST1X_SHIM_STRIDE) != 0) {
        if (s->shim_logs < 32) {
            s->shim_logs++;
            qemu_log_mask(LOG_UNIMP, "t239-host1x: shim write 0x%" HWADDR_PRIx " = 0x%" PRIx64
                          " ignored\n", off, v);
        }
        return;
    }
    s->syncpt[id]++;
    if (host1x_trace() && id > 4 && id != 176 && id != 193) {
        qemu_log_mask(LOG_UNIMP, "t239-host1x: shim incr syncpt %u -> %u (traced)\n",
                      id, s->syncpt[id]);
    } else if (s->shim_logs < 32) {
        s->shim_logs++;
        qemu_log_mask(LOG_UNIMP, "t239-host1x: shim incr syncpt %u -> %u\n", id, s->syncpt[id]);
    }
    host1x_update(s);
}

static const MemoryRegionOps host1x_shim_ops = {
    .read = host1x_shim_read,
    .write = host1x_shim_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 8,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static void t239_host1x_sync_reset(DeviceState *dev)
{
    T239Host1xSyncState *s = T239_HOST1X_SYNC(dev);

    channels_drain(s);
    memset(s->syncpt, 0, sizeof(s->syncpt));
    for (unsigned n = 0; n < T239_HOST1X_NUM_VMS; n++) {
        memset(s->vm[n].regs, 0, APERTURE_SIZE);
        memset(s->vm[n].int_enable, 0, sizeof(s->vm[n].int_enable));
        memset(s->vm[n].int_status, 0, sizeof(s->vm[n].int_status));
        for (unsigned c = 0; c < NUM_CHANNELS; c++) {
            T239Host1xChannel *ch = &s->vm[n].ch[c];

            memset(&ch->get, 0, sizeof(*ch) - offsetof(T239Host1xChannel, get));
        }
    }
    host1x_update(s);
}

static bool t239_host1x_has_legacy_thresholds(void *opaque, int version_id)
{
    return version_id == 1;
}

static int t239_host1x_sync_post_load(void *opaque, int version_id)
{
    T239Host1xSyncState *s = opaque;

    if (t239_host1x_has_legacy_thresholds(s, version_id)) {
        for (unsigned n = 0; n < T239_HOST1X_NUM_VMS; n++) {
            memcpy(s->vm[n].regs + SYNC_INT_THRESH / 4, s->legacy_thresh,
                   sizeof(s->legacy_thresh));
        }
    }
    if (version_id < 3) {
        /* Channels were not run: take any queued commands from the page PUT is in. */
        for (unsigned n = 0; n < T239_HOST1X_NUM_VMS; n++) {
            for (unsigned c = 0; c < NUM_CHANNELS; c++) {
                s->vm[n].ch[c].get = channel_reg64(&s->vm[n], c, CH_DMAPUT) & ~0xfffull;
            }
        }
        timer_mod(s->resume, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
    host1x_update(s);
    return 0;
}

static void t239_host1x_resume(void *opaque)
{
    T239Host1xSyncState *s = opaque;

    for (unsigned n = 0; n < T239_HOST1X_NUM_VMS; n++) {
        for (unsigned c = 0; c < NUM_CHANNELS; c++) {
            channel_kick(&s->vm[n], c);
        }
    }
}

static const VMStateDescription vmstate_t239_host1x_vm = {
    .name = "t239-host1x-vm",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BUFFER_POINTER_UNSAFE(regs, T239Host1xSyncVm, 0, APERTURE_SIZE),
        VMSTATE_UINT32_ARRAY(int_enable, T239Host1xSyncVm, NUM_WORDS),
        VMSTATE_UINT32_ARRAY(int_status, T239Host1xSyncVm, NUM_WORDS),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_t239_host1x_sync = {
    .name = "t239-host1x-sync",
    .version_id = 3,
    .minimum_version_id = 1,
    .pre_save = t239_host1x_sync_pre_save,
    .post_load = t239_host1x_sync_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(syncpt, T239Host1xSyncState, NUM_SYNCPTS),
        {
            .name = "thresh",
            .field_exists = t239_host1x_has_legacy_thresholds,
            .num = NUM_SYNCPTS,
            .info = &vmstate_info_uint32,
            .size = sizeof(uint32_t),
            .flags = VMS_ARRAY,
            .offset = vmstate_offset_array(T239Host1xSyncState, legacy_thresh,
                                           uint32_t, NUM_SYNCPTS),
        },
        VMSTATE_STRUCT_ARRAY(vm, T239Host1xSyncState, T239_HOST1X_NUM_VMS, 1,
                             vmstate_t239_host1x_vm, T239Host1xSyncVm),
        VMSTATE_STRUCT_ARRAY(ch, T239Host1xSyncState, T239_HOST1X_NUM_VMS * NUM_CHANNELS, 3,
                             vmstate_t239_host1x_channel, T239Host1xChannel),
        VMSTATE_END_OF_LIST()
    },
};

static void t239_host1x_sync_realize(DeviceState *dev, Error **errp)
{
    T239Host1xSyncState *s = T239_HOST1X_SYNC(dev);

    for (unsigned n = 0; n < T239_HOST1X_NUM_VMS; n++) {
        T239Host1xSyncVm *vm = &s->vm[n];
        char name[32];

        vm->s = s;
        vm->index = n;
        vm->regs = g_malloc0(APERTURE_SIZE);
        if (s->smmu) {
            address_space_init(&vm->dma_as, t239_smmu_dma_region(s->smmu, VM_SMMU_DEVICE(n)),
                               "t239-host1x-dma");
        }
        vm->ch = &s->ch[n * NUM_CHANNELS];
        for (unsigned c = 0; c < NUM_CHANNELS; c++) {
            vm->ch[c].ops = &channel_ops;
            vm->ch[c].opaque = vm;
            vm->ch[c].as = &vm->dma_as;
            vm->ch[c].vm = n;
            vm->ch[c].index = c;
        }
        snprintf(name, sizeof(name), "t239-host1x-vm%u", n);
        memory_region_init_io(&vm->iomem, OBJECT(dev), &host1x_vm_ops, vm, name, APERTURE_SIZE);
        /* An access may wait for the GPU without the BQL: other CPUs then get in. */
        vm->iomem.disable_reentrancy_guard = true;
        sysbus_init_mmio(SYS_BUS_DEVICE(dev), &vm->iomem);
        for (unsigned line = 0; line < T239_HOST1X_IRQS_PER_VM; line++) {
            sysbus_init_irq(SYS_BUS_DEVICE(dev), &vm->irq[line]);
        }
    }
    memory_region_init_io(&s->shim, OBJECT(dev), &host1x_shim_ops, s, "t239-syncpt-shim",
                          T239_HOST1X_SHIM_SIZE);
    s->shim.disable_reentrancy_guard = true;
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->shim);
    qemu_cond_init(&s->work);
    qemu_cond_init(&s->idle);
    qemu_thread_create(&s->thread, "host1x", channel_thread, s, QEMU_THREAD_DETACHED);
    /* Stop after the GPU, whose last jobs can let a channel go on. */
    qemu_add_vm_change_state_handler_prio(channels_vm_state_changed, s, -1);
    s->resume = timer_new_ns(QEMU_CLOCK_VIRTUAL, t239_host1x_resume, s);
}

/*
 * Diagnostic: "qom-set /machine/host1x-sync debug-incr <id>" increments
 * syncpoint <id> once, as a CPU increment would.
 */
static void host1x_set_debug_incr(Object *obj, Visitor *v, const char *name,
                                  void *opaque, Error **errp)
{
    T239Host1xSyncState *s = T239_HOST1X_SYNC(obj);
    uint32_t id;

    if (!visit_type_uint32(v, name, &id, errp)) {
        return;
    }
    if (id >= NUM_SYNCPTS) {
        error_setg(errp, "syncpoint %u out of range", id);
        return;
    }
    s->syncpt[id]++;
    qemu_log_mask(LOG_UNIMP, "t239-host1x: debug incr syncpt %u -> %u\n", id, s->syncpt[id]);
    host1x_update(s);
}

/* Diagnostic: "qom-set /machine/host1x-sync debug-dump 0" logs armed waits. */
static void host1x_set_debug_dump(Object *obj, Visitor *v, const char *name,
                                  void *opaque, Error **errp)
{
    T239Host1xSyncState *s = T239_HOST1X_SYNC(obj);
    uint32_t unused;

    if (!visit_type_uint32(v, name, &unused, errp)) {
        return;
    }
    for (unsigned n = 0; n < T239_HOST1X_NUM_VMS; n++) {
        for (unsigned id = 0; id < NUM_SYNCPTS; id++) {
            uint32_t bit = 1u << (id % 32);
            if (s->vm[n].int_enable[id / 32] & bit) {
                qemu_log("t239-host1x: vm%u waits syncpt %u: value %u thresh %u%s\n",
                         n, id, s->syncpt[id], s->vm[n].regs[SYNC_INT_THRESH / 4 + id],
                         (s->vm[n].int_status[id / 32] & bit) ? " (pending)" : "");
            }
        }
    }
}

static Property t239_host1x_sync_props[] = {
    DEFINE_PROP_LINK("smmu", T239Host1xSyncState, smmu, TYPE_DEVICE, DeviceState *),
    DEFINE_PROP_END_OF_LIST(),
};

static void t239_host1x_sync_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    object_class_property_add(klass, "debug-dump", "uint32", NULL,
                              host1x_set_debug_dump, NULL, NULL);

    object_class_property_add(klass, "debug-incr", "uint32", NULL,
                              host1x_set_debug_incr, NULL, NULL);

    device_class_set_props(dc, t239_host1x_sync_props);
    dc->realize = t239_host1x_sync_realize;
    dc->reset = t239_host1x_sync_reset;
    dc->desc = "T239 host1x syncpoints (per-VM apertures)";
    dc->vmsd = &vmstate_t239_host1x_sync;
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
