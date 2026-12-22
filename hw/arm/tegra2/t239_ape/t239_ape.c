/*
 * T239 research emulator: audio processing engine (APE) with its ADSP
 *
 * The audio sysmodule carries the ADSP firmware (an ARMv7 OS built for a
 * Cortex-A9) in its read-only data. It copies the image into memory it maps
 * through the ADSP's SMMU stream, writes the reset vectors to the exception
 * vector page (EVP, 0x0a740700), programs the ADSP's interrupt controller
 * (AGIC, 0x0abb0000) and releases the ADSP from reset through clkrst. This
 * model runs that firmware on emulated Cortex-A9 cores:
 *
 *  - The ADSP's bus: DRAM through the SMMU stream (device name 1, the one
 *    audio attaches), mirrored as RAM aliases of the stream's mappings and
 *    rebuilt when the kernel invalidates them (QEMU's CPU path through an
 *    IOMMU region misbehaves here, and RAM aliases are faster); unmapped
 *    device addresses read as zero and are logged. The ADSP's local RAM
 *    (0x70000000, 96 KiB: the firmware's memory table lists it beside DRAM,
 *    and its boot stub and page tables live there). Then the audio block's registers (0x0a000000-0x0ad40000)
 *    shared with the host, its exception vectors at 0, and the A9 private
 *    peripherals at CBAR (SCU +0x0, GIC CPU interface +0x100, global timer
 *    +0x200, private timer +0x600, watchdog +0x620, GIC distributor +0x1000,
 *    PL310 L2 cache +0x2000; the firmware finds them by reading CBAR).
 *  - The AGIC is the A9's GIC. Its CPU interface 0 belongs to the host: audio
 *    enables it at 0x0abb2000 and takes its output as host interrupt 177
 *    (SPI 145). Interfaces 1.. are the ADSP cores. Switch 1's ADSP is wired
 *    the same way (tegrax1.c), and the firmware carries the same layout.
 *  - The A9 watchdog's interrupt is not connected: under emulation the
 *    firmware cannot always kick it in time (as on Switch 1).
 *  - Resets reach the model through a paravirtual port that bpmpmr's clkrst
 *    writes, as the BPMP drives the clock and reset controller on hardware.
 *    Releasing reset 0x40001402 (the one audio releases after writing the
 *    vectors) starts core 0 at its reset vector; asserting it stops the cores.
 *
 * The ADSP is a four-core cluster: the firmware has per-core interrupt names
 * for cores 1-3 ("Core3-AdspStandbyWfe") and core 0 waits for each core to
 * report in during boot.
 *
 * The T239 firmware maps the A9 private peripherals at 0x2000-0x4fff.
 * The reset device code is provisional.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/qdev-properties.h"
#include "hw/irq.h"
#include "migration/vmstate.h"
#include "exec/address-spaces.h"
#include "target/arm/arm-powerctl.h"
#include "target/arm/cpu.h"
#include "target/arm/internals.h"
#include "t239_ape.h"
#include "../t239_smmu/t239_smmu.h"

#define ADSP_RESET_DEVICE   0x40001402u
#define ADSP_CLUSTER_ID     1
#define ADSP_MPIDR_BASE     0xf00u           /* Aff1 0xf: apart from the host cores */
#define AGIC_NUM_IRQ        256
#define LGIC_NUM_IRQ        256              /* the A9 MPCore GIC: 224 SPIs */

#define RESET_PORT_DEVICE   0x0
#define RESET_PORT_OP       0x4
#define RESET_PORT_DRAM_MHZ 0x8   /* read by bpmpmr: the DRAM's maximum clock */
enum {
    RESET_OP_ASSERT = 1,
    RESET_OP_DEASSERT = 2,
    RESET_OP_CLOCK_ENABLE = 3,
    RESET_OP_CLOCK_DISABLE = 4,
    RESET_OP_POWER_ENABLE = 5,
    RESET_OP_POWER_DISABLE = 6,
};

/* DRAM window: RAM aliases of the ADSP stream's mappings. */
static void t239_ape_add_mapping(void *opaque, uint64_t iova, uint64_t pa, uint64_t size)
{
    T239ApeState *s = opaque;
    MemoryRegion *mr;

    if (iova >= (1ULL << 32)) {
        return;
    }
    if (s->rebuilds < 1) {
        qemu_log_mask(LOG_GUEST_ERROR, "t239-ape:   ADSP 0x%08" PRIx64 "-0x%08" PRIx64 " -> 0x%" PRIx64 "\n",
                      iova, iova + size - 1, pa);
    }
    mr = g_new0(MemoryRegion, 1);
    memory_region_init_alias(mr, OBJECT(s), "t239-adsp-map", s->sysmem, pa,
                             MIN(size, (1ULL << 32) - iova));
    memory_region_add_subregion(&s->dram, iova, mr);
    g_ptr_array_add(s->mappings, mr);
}

static void t239_ape_rebuild_dram(T239ApeState *s)
{
    unsigned before = s->mappings->len;

    memory_region_transaction_begin();
    for (unsigned i = 0; i < s->mappings->len; i++) {
        MemoryRegion *mr = g_ptr_array_index(s->mappings, i);

        memory_region_del_subregion(&s->dram, mr);
        object_unparent(OBJECT(mr));
    }
    g_ptr_array_set_size(s->mappings, 0);
    t239_smmu_walk(s->smmu, s->device_name, t239_ape_add_mapping, s);
    memory_region_transaction_commit();
    if (s->mappings->len != before && s->rebuilds++ < 64) {
        qemu_log_mask(LOG_GUEST_ERROR, "t239-ape: ADSP DRAM window rebuilt: %u ranges\n",
                      s->mappings->len);
    }
}

static void t239_ape_smmu_notify(IOMMUNotifier *n, IOMMUTLBEntry *entry)
{
    T239ApeState *s = container_of(n, T239ApeState, smmu_notifier);

    t239_ape_rebuild_dram(s);
}

static uint64_t t239_ape_unmapped_read(void *opaque, hwaddr offset, unsigned size)
{
    T239ApeState *s = opaque;

    if (s->unmapped_logs++ < 32) {
        qemu_log_mask(LOG_GUEST_ERROR, "t239-ape: ADSP read of unmapped 0x%08" HWADDR_PRIx "\n",
                      offset);
    }
    return 0;
}

static void t239_ape_unmapped_write(void *opaque, hwaddr offset, uint64_t value,
                                    unsigned size)
{
    T239ApeState *s = opaque;

    if (s->unmapped_logs++ < 32) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "t239-ape: ADSP write of unmapped 0x%08" HWADDR_PRIx " = 0x%" PRIx64 "\n",
                      offset, value);
    }
}

static const MemoryRegionOps t239_ape_unmapped_ops = {
    .read = t239_ape_unmapped_read,
    .write = t239_ape_unmapped_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

static void t239_ape_stop(T239ApeState *s)
{
    for (unsigned i = 0; i < s->num_cores; i++) {
        if (s->cpu[i].power_state != PSCI_OFF) {
            arm_set_cpu_off(ADSP_MPIDR_BASE + i);
        }
    }
    s->running = false;
}

/* Snapshot of the cores and the AGIC, logged when audio resets the ADSP. */
static void t239_ape_dump_gic(GICState *g, const char *name)
{
    for (int irq = 32; irq < (int)g->num_irq; irq++) {
        gic_irq_state *st = &g->irq_state[irq];
        if (st->enabled || st->pending || st->active) {
            qemu_log("  %s spi %d: en=%02x pend=%02x act=%02x lvl=%02x grp=%02x target=%02x "
                     "prio=%02x %s\n", name, irq, st->enabled, st->pending, st->active, st->level,
                     st->group, g->irq_target[irq], g->priority2[irq - 32],
                     st->edge_trigger ? "edge" : "level");
        }
    }
}

/*
 * Optional boot profiler (T239_APE_SAMPLE=1): logs every ADSP core's PC each
 * 2 ms of host time for the first 300 ms after each release.
 */
static QEMUTimer *ape_sample_timer;
static int64_t ape_sample_start;

static void t239_ape_sample(void *opaque)
{
    T239ApeState *s = opaque;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    GString *line = g_string_new(NULL);

    g_string_append_printf(line, "t239-sample: +%3" PRId64 " ms", now - ape_sample_start);
    for (unsigned i = 0; i < s->num_cores; i++) {
        g_string_append_printf(line, " c%u=%08x/%02x", i, s->cpu[i].env.regs[15],
                               s->cpu[i].env.uncached_cpsr & 0x1f);
    }
    qemu_log("%s\n", line->str);
    g_string_free(line, true);
    if (now - ape_sample_start < 300) {
        timer_mod(ape_sample_timer, now + 2);
    }
}

static void t239_ape_sample_begin(T239ApeState *s)
{
    if (!getenv("T239_APE_SAMPLE")) {
        return;
    }
    if (!ape_sample_timer) {
        ape_sample_timer = timer_new_ms(QEMU_CLOCK_REALTIME, t239_ape_sample, s);
    }
    ape_sample_start = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    timer_mod(ape_sample_timer, ape_sample_start + 2);
}

static void t239_ape_dump(T239ApeState *s)
{
    GICState *a = &s->agic, *g = &s->lgic;

    qemu_log("t239-ape: at %" PRId64 " ms\n", g_get_monotonic_time() / 1000);
    qemu_log("t239-ape: state at reset: AGIC GICD_CTLR=0x%x, A9 GICD_CTLR=0x%x\n",
             a->ctlr, g->ctlr);
    qemu_log("  AGIC host interface 0: GICC_CTLR=0x%x PMR=0x%x RPR=0x%x HSP sm6=0x%08x "
             "sm7=0x%08x\n", a->cpu_ctlr[0], a->priority_mask[0], a->running_priority[0],
             s->hsp_sm[6], s->hsp_sm[7]);
    for (unsigned i = 0; i < s->num_cores; i++) {
        CPUARMState *env = &s->cpu[i].env;
        unsigned c = i;
        uint32_t grp = 0, en = 0, pend = 0, act = 0, lvl = 0;

        for (int irq = 0; irq < 32; irq++) {
            grp |= (uint32_t)!!(g->irq_state[irq].group & (1 << c)) << irq;
            en |= (uint32_t)!!(g->irq_state[irq].enabled & (1 << c)) << irq;
            pend |= (uint32_t)!!(g->irq_state[irq].pending & (1 << c)) << irq;
            act |= (uint32_t)!!(g->irq_state[irq].active & (1 << c)) << irq;
            lvl |= (uint32_t)!!(g->irq_state[irq].level & (1 << c)) << irq;
        }
        qemu_log("  core %u: %s pc=0x%08x cpsr=0x%08x scr=0x%x vbar_s=0x%x vbar_ns=0x%x "
                 "GICC_CTLR=0x%x PMR=0x%x RPR=0x%x | ppi grp=%08x en=%08x pend=%08x act=%08x "
                 "lvl=%08x | AGIC if%u CTLR=0x%x PMR=0x%x RPR=0x%x pend=%d\n",
                 i, s->cpu[i].power_state == PSCI_OFF ? "off" : "on ",
                 env->regs[15], cpsr_read(env), (unsigned)env->cp15.scr_el3,
                 (unsigned)env->cp15.vbar_s, (unsigned)env->cp15.vbar_ns,
                 g->cpu_ctlr[c], g->priority_mask[c], g->running_priority[c],
                 grp, en, pend, act, lvl, i + 1, a->cpu_ctlr[i + 1], a->priority_mask[i + 1],
                 a->running_priority[i + 1], a->current_pending[i + 1]);
        for (int sgi = 0; sgi < GIC_NR_SGIS; sgi++) {
            uint8_t src = g->sgi_pending[sgi][c];
            if (src) {
                qemu_log("    SGI %d pending from sources 0x%02x\n", sgi, src);
            }
        }
    }
    t239_ape_dump_gic(a, "AGIC");
    t239_ape_dump_gic(g, "A9GIC");
}

static void t239_ape_start(T239ApeState *s)
{
    uint32_t vector = 0;

    if (s->running) {
        t239_ape_stop(s);
    }
    address_space_read(&address_space_memory, T239_APE_EVP_BASE + 0x720,
                       MEMTXATTRS_UNSPECIFIED, &vector, sizeof(vector));
    qemu_log("t239-ape: ADSP released from reset, reset vector -> 0x%08x at %" PRId64 " ms\n",
             le32_to_cpu(vector), g_get_monotonic_time() / 1000);
    t239_ape_sample_begin(s);
    /*
     * All cores leave reset together, as in an A9 MPCore: the boot stub
     * parks each secondary core until core 0 publishes its boot record, and
     * core 0 waits for every core to report in.
     */
    for (unsigned i = 0; i < s->num_cores; i++) {
        if (arm_set_cpu_on_and_reset(ADSP_MPIDR_BASE + i) != QEMU_ARM_POWERCTL_RET_SUCCESS) {
            qemu_log("t239-ape: could not start ADSP core %u\n", i);
        }
    }
    s->running = true;
}

static uint64_t t239_ape_reset_port_read(void *opaque, hwaddr offset, unsigned size)
{
    T239ApeState *s = opaque;

    switch (offset) {
    case RESET_PORT_DEVICE:
        return s->reset_device;
    case RESET_PORT_DRAM_MHZ:
        return s->dram_max_mhz;
    default:
        return 0;
    }
}

static void t239_ape_reset_port_write(void *opaque, hwaddr offset, uint64_t value,
                                      unsigned size)
{
    T239ApeState *s = opaque;

    switch (offset) {
    case RESET_PORT_DEVICE:
        s->reset_device = value;
        break;
    case RESET_PORT_OP:
        if (s->reset_device != ADSP_RESET_DEVICE) {
            break;
        }
        if (value == RESET_OP_DEASSERT) {
            t239_ape_start(s);
        } else if (value == RESET_OP_ASSERT) {
            if (s->running) {
                t239_ape_dump(s);
                qemu_log("t239-ape: ADSP reset asserted, cores stopped\n");
            }
            t239_ape_stop(s);
        }
        break;
    default:
        break;
    }
}

static const MemoryRegionOps t239_ape_reset_port_ops = {
    .read = t239_ape_reset_port_read,
    .write = t239_ape_reset_port_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/*
 * The application CPU configures the AGIC through the APE control port:
 * its accesses use the GIC distributor and CPU interface's Secure layout.
 * Accesses from the ADSP retain the attributes of its Cortex-A9 bus.
 */
static MemoryRegion *agic_dist_region;
static T239ApeState *ape_instance;
static bool agic_trace_enabled(void);
static void t239_ape_host_line_update(T239ApeState *s);

static MemTxAttrs agic_control_attrs(MemTxAttrs attrs)
{
    if (current_cpu && current_cpu->cluster_index != ADSP_CLUSTER_ID) {
        attrs.secure = true;
    }
    return attrs;
}

static MemTxResult agic_control_read(void *opaque, hwaddr offset, uint64_t *data,
                                     unsigned size, MemTxAttrs attrs)
{
    MemTxResult r = memory_region_dispatch_read(opaque, offset, data,
                                                size_memop(size) | MO_LE,
                                                agic_control_attrs(attrs));
    static unsigned logs;

    if (agic_trace_enabled() && logs < 400 && !(offset == 0xc && *data == 0x3ff && logs > 20)) {
        logs++;
        qemu_log("t239-agic: host %s read 0x%03" HWADDR_PRIx " = 0x%08" PRIx64 "\n",
                 opaque == agic_dist_region ? "dist" : "cpu", offset, *data);
        if (offset == 0xc && opaque != agic_dist_region && ape_instance) {
            GICState *g = &ape_instance->agic;
            gic_irq_state *st = &g->irq_state[70];

            qemu_log("  irq70 en=%x pend=%x act=%x lvl=%x grp=%x edge=%d tgt=%x prio=%x | "
                     "dctlr=%x cctlr0=%x pmr0=%x rpr0=%x curpend0=%d attrs.secure=%d\n",
                     st->enabled, st->pending, st->active, st->level, st->group,
                     st->edge_trigger, g->irq_target[70], g->priority2[70 - 32], g->ctlr,
                     g->cpu_ctlr[0], g->priority_mask[0], g->running_priority[0],
                     g->current_pending[0], attrs.secure);
        }
    }
    return r;
}

/*
 * T239_APE_TRACE_AGIC=1 logs writes to the distributor's enable, pending,
 * target and SGI registers, from the host and from the ADSP.
 */
static bool agic_trace_enabled(void)
{
    static int on = -1;

    if (on < 0) {
        on = getenv("T239_APE_TRACE_AGIC") != NULL;
    }
    return on;
}

static void agic_trace_dist_write(const char *who, hwaddr offset, uint64_t data)
{
    static unsigned count;

    if (!agic_trace_enabled() || count >= 20000) {
        return;
    }
    if ((offset >= 0x100 && offset < 0x200) || (offset >= 0x200 && offset < 0x280) ||
        (offset >= 0x400 && offset < 0xc00) || offset == 0xf00 || offset == 0x000 ||
        (offset >= 0x080 && offset < 0x100)) {
        count++;
        qemu_log("t239-agic: %s dist write 0x%03" HWADDR_PRIx " = 0x%08" PRIx64 " (cpu %d)\n",
                 who, offset, data, current_cpu ? current_cpu->cpu_index : -1);
    }
}

static MemTxResult agic_control_write(void *opaque, hwaddr offset, uint64_t data,
                                      unsigned size, MemTxAttrs attrs)
{
    MemTxResult r;

    bool from_adsp = current_cpu && current_cpu->cluster_index == ADSP_CLUSTER_ID;

    if (opaque == agic_dist_region) {
        agic_trace_dist_write(from_adsp ? "agic(adsp)" : "agic(host)", offset, data);
    } else if (agic_trace_enabled()) {
        qemu_log("t239-agic: %s cpu write 0x%03" HWADDR_PRIx " = 0x%08" PRIx64 "\n",
                 from_adsp ? "agic(adsp)" : "agic(host)", offset, data);
    }
    r = memory_region_dispatch_write(opaque, offset, data,
                                     size_memop(size) | MO_LE,
                                     agic_control_attrs(attrs));
    if (opaque == agic_dist_region && ape_instance) {
        t239_ape_host_line_update(ape_instance);
    }
    return r;
}

/* The ADSP's own view of the distributor, traced the same way. */
static MemTxResult agic_local_read(void *opaque, hwaddr offset, uint64_t *data,
                                   unsigned size, MemTxAttrs attrs)
{
    return memory_region_dispatch_read(opaque, offset, data, size_memop(size) | MO_LE, attrs);
}

static MemTxResult agic_local_write(void *opaque, hwaddr offset, uint64_t data,
                                    unsigned size, MemTxAttrs attrs)
{
    agic_trace_dist_write("a9gic", offset, data);
    return memory_region_dispatch_write(opaque, offset, data, size_memop(size) | MO_LE, attrs);
}

static const MemoryRegionOps agic_local_ops = {
    .read_with_attrs = agic_local_read,
    .write_with_attrs = agic_local_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static const MemoryRegionOps agic_control_ops = {
    .read_with_attrs = agic_control_read,
    .write_with_attrs = agic_control_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static const MemoryRegionOps t239_ape_hsp_ops;
static const MemoryRegionOps t239_ape_amisc_ops;

static void t239_ape_realize(DeviceState *dev, Error **errp)
{
    T239ApeState *s = T239_APE(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    DeviceState *gicdev, *lgicdev;
    SysBusDevice *gicbus, *lgicbus;
    unsigned i;
    int first_cpu_index;

    if (!s->smmu || !s->sysmem) {
        error_setg(errp, "t239-ape: the smmu and sysmem links must be set");
        return;
    }
    if (s->num_cores < 1 || s->num_cores > T239_APE_MAX_CORES) {
        error_setg(errp, "t239-ape: num-cores must be 1..%d", T239_APE_MAX_CORES);
        return;
    }

    /* The ADSP's bus. */
    memory_region_init(&s->bus, OBJECT(s), "t239-adsp-bus", UINT64_MAX);
    memory_region_init_io(&s->unmapped, OBJECT(s), &t239_ape_unmapped_ops, s,
                          "t239-adsp-unmapped", 1ULL << 32);
    memory_region_add_subregion_overlap(&s->bus, 0, &s->unmapped, -1);
    memory_region_init(&s->dram, OBJECT(s), "t239-adsp-dram", 1ULL << 32);
    memory_region_add_subregion_overlap(&s->bus, 0, &s->dram, 0);
    s->mappings = g_ptr_array_new();
    iommu_notifier_init(&s->smmu_notifier, t239_ape_smmu_notify, IOMMU_NOTIFIER_UNMAP,
                        0, HWADDR_MAX, 0);
    if (memory_region_register_iommu_notifier(t239_smmu_dma_region(s->smmu, s->device_name),
                                              &s->smmu_notifier, errp)) {
        return;
    }
    memory_region_init_alias(&s->ape_alias, OBJECT(s), "t239-adsp-ape", s->sysmem,
                             0x0a000000, 0x00d40000);
    memory_region_add_subregion_overlap(&s->bus, 0x0a000000, &s->ape_alias, 1);
    /* The ADSP firmware also drives the HDA controller (HDMI/DP audio). */
    memory_region_init_alias(&s->hda_alias, OBJECT(s), "t239-adsp-hda", s->sysmem,
                             0x03510000, 0x10000);
    memory_region_add_subregion_overlap(&s->bus, 0x03510000, &s->hda_alias, 1);

    /* Local RAM. */
    if (!memory_region_init_ram(&s->aram, OBJECT(s), "t239-adsp-aram", T239_APE_ARAM_SIZE, errp)) {
        return;
    }
    memory_region_add_subregion_overlap(&s->bus, T239_APE_ARAM_BASE, &s->aram, 1);

    /* Exception vector page: RAM, so the ADSP can execute its vectors. */
    if (!memory_region_init_ram(&s->evp, OBJECT(s), "t239-adsp-evp", 0x1000, errp)) {
        return;
    }
    sysbus_init_mmio(sbd, &s->evp);                                   /* 0 */
    memory_region_init_alias(&s->evp_alias, OBJECT(s), "t239-adsp-vectors", &s->evp,
                             0x700, 0x40);
    memory_region_add_subregion_overlap(&s->bus, 0, &s->evp_alias, 2);

    /* The ADSP cores, in their own cluster. */
    qdev_prop_set_uint32(DEVICE(&s->cluster), "cluster-id", ADSP_CLUSTER_ID);
    for (i = 0; i < s->num_cores; i++) {
        Object *cpu = OBJECT(&s->cpu[i]);

        object_initialize_child(OBJECT(&s->cluster), "adsp[*]", &s->cpu[i],
                                ARM_CPU_TYPE_NAME("cortex-a9"));
        object_property_set_int(cpu, "mp-affinity", ADSP_MPIDR_BASE + i, &error_abort);
        object_property_set_int(cpu, "reset-cbar", s->cbar, &error_abort);
        object_property_set_bool(cpu, "has_el3", true, &error_abort);
        object_property_set_bool(cpu, "reset-hivecs", false, &error_abort);
        object_property_set_bool(cpu, "start-powered-off", true, &error_abort);
        object_property_set_link(cpu, "memory", OBJECT(&s->bus), &error_abort);
        object_property_set_link(cpu, "secure-memory", OBJECT(&s->bus), &error_abort);
        if (!qdev_realize(DEVICE(cpu), NULL, errp)) {
            return;
        }
    }
    if (!qdev_realize(DEVICE(&s->cluster), NULL, errp)) {
        return;
    }
    first_cpu_index = CPU(&s->cpu[0])->cpu_index;

    /*
     * Two interrupt controllers. The APE's GIC-400 (AGIC, 0x0abb0000) is
     * shared with the host: CPU interface 0 is the host's (IRQ 177) and
     * interfaces 1-4 are the ADSP cores'. Each of those drives its core's
     * legacy nIRQ/nFIQ input, which the Cortex-A9 MPCore's own GIC (in the
     * private region at cbar) presents as PPI 31/28. The DSP kernel resets
     * and runs its own GIC and waits on PPI 31; audio and the DSP's mailbox
     * code program the AGIC.
     */
    gicdev = DEVICE(&s->agic);
    qdev_prop_set_uint32(gicdev, "num-cpu", 1 + s->num_cores);
    qdev_prop_set_uint32(gicdev, "num-irq", AGIC_NUM_IRQ);
    qdev_prop_set_uint32(gicdev, "revision", 2);
    qdev_prop_set_bit(gicdev, "has-security-extensions", true);
    qdev_prop_set_int32(gicdev, "cpu-remap-default", 0);
    for (i = 0; i < s->num_cores; i++) {
        char name[24];

        snprintf(name, sizeof(name), "cpu-remap%u", i + 1);
        qdev_prop_set_int32(gicdev, name, first_cpu_index + i);
    }
    if (!sysbus_realize(SYS_BUS_DEVICE(gicdev), errp)) {
        return;
    }
    gicbus = SYS_BUS_DEVICE(gicdev);

    lgicdev = DEVICE(&s->lgic);
    qdev_prop_set_uint32(lgicdev, "num-cpu", s->num_cores);
    qdev_prop_set_uint32(lgicdev, "num-irq", LGIC_NUM_IRQ);
    qdev_prop_set_uint32(lgicdev, "revision", 1);
    qdev_prop_set_bit(lgicdev, "has-security-extensions", true);
    /* Local CPU banks: PPIs below are wired per core, not per caller. */
    qdev_prop_set_bit(lgicdev, "remap-ppi-inputs", false);
    for (i = 0; i < s->num_cores; i++) {
        char name[24];

        snprintf(name, sizeof(name), "cpu-remap%u", i);
        qdev_prop_set_int32(lgicdev, name, first_cpu_index + i);
    }
    if (!sysbus_realize(SYS_BUS_DEVICE(lgicdev), errp)) {
        return;
    }
    lgicbus = SYS_BUS_DEVICE(lgicdev);

    /* AGIC CPU interface 0's interrupt goes to the host (our sysbus IRQ 0). */
    sysbus_init_irq(sbd, &s->host_irq);
    sysbus_connect_irq(gicbus, 0, qdev_get_gpio_in_named(dev, "agic-host", 0));
    for (i = 0; i < s->num_cores; i++) {
        DeviceState *cpudev = DEVICE(&s->cpu[i]);
        unsigned n = 1 + s->num_cores;
        int ppibase = (LGIC_NUM_IRQ - 32) + i * 32;

        /* AGIC interface 1 + i -> core i's legacy nIRQ (PPI 31) / nFIQ (PPI 28). */
        sysbus_connect_irq(gicbus, 1 + i, qdev_get_gpio_in(lgicdev, ppibase + 31));
        sysbus_connect_irq(gicbus, n + 1 + i, qdev_get_gpio_in(lgicdev, ppibase + 28));
        /* The A9 GIC drives the core. */
        sysbus_connect_irq(lgicbus, i, qdev_get_gpio_in(cpudev, ARM_CPU_IRQ));
        sysbus_connect_irq(lgicbus, s->num_cores + i, qdev_get_gpio_in(cpudev, ARM_CPU_FIQ));
    }

    /* A9 private peripherals. */
    qdev_prop_set_uint32(DEVICE(&s->scu), "num-cpu", s->num_cores);
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->scu), errp)) {
        return;
    }
    qdev_prop_set_uint32(DEVICE(&s->gtimer), "num-cpu", s->num_cores);
    qdev_prop_set_uint32(DEVICE(&s->gtimer), "first-cpu-index", first_cpu_index);
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->gtimer), errp)) {
        return;
    }
    qdev_prop_set_uint32(DEVICE(&s->mptimer), "num-cpu", s->num_cores);
    qdev_prop_set_uint32(DEVICE(&s->mptimer), "first-cpu-index", first_cpu_index);
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->mptimer), errp)) {
        return;
    }
    qdev_prop_set_uint32(DEVICE(&s->wdt), "num-cpu", s->num_cores);
    qdev_prop_set_uint32(DEVICE(&s->wdt), "first-cpu-index", first_cpu_index);
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->wdt), errp)) {
        return;
    }
    s->l2c = qdev_new("l2x0");
    if (!sysbus_realize_and_unref(SYS_BUS_DEVICE(s->l2c), errp)) {
        return;
    }
    /*
     * The DSP kernel cleans its L2 by physical address one 32-byte line at a
     * time (an ATS1CPR then a write to the PL310's 0x7b0, tens of thousands
     * per boot). The PL310 model only stores plain registers, so let those
     * writes skip the global lock that eight vCPUs would otherwise contend for.
     */
    sysbus_mmio_get_region(SYS_BUS_DEVICE(s->l2c), 0)->lockless_mmio = true;

    memory_region_init(&s->private, OBJECT(s), "t239-adsp-private", 0x3000);
    memory_region_add_subregion(&s->private, 0x0000,
                                sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->scu), 0));
    memory_region_add_subregion(&s->private, 0x0100, sysbus_mmio_get_region(lgicbus, 1));
    memory_region_add_subregion(&s->private, 0x0200,
                                sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->gtimer), 0));
    memory_region_add_subregion(&s->private, 0x0600,
                                sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->mptimer), 0));
    memory_region_add_subregion(&s->private, 0x0620,
                                sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->wdt), 0));
    agic_dist_region = sysbus_mmio_get_region(gicbus, 0);
    memory_region_init_io(&s->lgic_dist, OBJECT(s), &agic_local_ops,
                          sysbus_mmio_get_region(lgicbus, 0), "t239-a9gic-dist", 0x1000);
    memory_region_add_subregion(&s->private, 0x1000, &s->lgic_dist);
    memory_region_add_subregion(&s->private, 0x2000,
                                sysbus_mmio_get_region(SYS_BUS_DEVICE(s->l2c), 0));
    memory_region_add_subregion_overlap(&s->bus, s->cbar, &s->private, 3);

    for (i = 0; i < s->num_cores; i++) {
        int ppibase = (LGIC_NUM_IRQ - 32) + i * 32;

        sysbus_connect_irq(SYS_BUS_DEVICE(&s->gtimer), i, qdev_get_gpio_in(lgicdev, ppibase + 27));
        sysbus_connect_irq(SYS_BUS_DEVICE(&s->mptimer), i, qdev_get_gpio_in(lgicdev, ppibase + 29));
    }

    /* The host's view of the AGIC. */
    memory_region_init_io(&s->agic_dist_host, OBJECT(s), &agic_control_ops,
                          sysbus_mmio_get_region(gicbus, 0), "t239-agic-dist", 0x1000);
    sysbus_init_mmio(sbd, &s->agic_dist_host);                       /* 1 */
    memory_region_init_io(&s->agic_cpu_host, OBJECT(s), &agic_control_ops,
                          sysbus_mmio_get_region(gicbus, 1), "t239-agic-cpu", 0x100);
    sysbus_init_mmio(sbd, &s->agic_cpu_host);                        /* 2 */

    memory_region_init_io(&s->reset_port, OBJECT(s), &t239_ape_reset_port_ops, s,
                          "t239-ape-reset", 0x1000);
    sysbus_init_mmio(sbd, &s->reset_port);                            /* 3 */

    memory_region_init_io(&s->hsp, OBJECT(s), &t239_ape_hsp_ops, s, "t239-ape-hsp",
                          T239_APE_HSP_SIZE);
    sysbus_init_mmio(sbd, &s->hsp);                                   /* 4 */

    memory_region_init_io(&s->amisc, OBJECT(s), &t239_ape_amisc_ops, s, "t239-ape-amisc", 0x10000);
    sysbus_init_mmio(sbd, &s->amisc);                                 /* 5 */

    /* The audio DMA reads and writes memory through the ADSP's SMMU stream. */
    object_property_set_link(OBJECT(&s->audio), "dma", OBJECT(&s->bus), &error_abort);
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->audio), errp)) {
        return;
    }
    for (i = 0; i < T239_ADMA_NUM_CH; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(&s->audio), i,
                           qdev_get_gpio_in(gicdev, T239_APE_AGIC_ADMA - 32 + i));
    }
    ape_instance = s;
}

/*
 * APE HSP shared mailboxes. Bit 31 of a mailbox is its full flag; the sender
 * writes data | 0x80000000 and the receiver reads it and writes 0. Each
 * mailbox has a full and an empty interrupt line into the AGIC, gated by the
 * per-mailbox enables at +0x4 and +0x8. Audio never programs them and the
 * DSP enables full on the mailbox it receives on and empty on the one it
 * sends on. Both reset enabled: audio's receive path depends on full, and its
 * send path on empty. When a mailbox is still full audio leaves the message
 * queued and only looks at it again on the empty interrupt; without that the
 * message waits for the next 5 s heartbeat.
 */
#define HSP_SM_REGION   0x10000
#define HSP_SM_STRIDE   0x8000
#define HSP_AGIC_FULL   64
#define HSP_AGIC_EMPTY  72

/* T239_APE_TRACE_HSP=<file>: mailbox accesses and the host's interrupt line */
static FILE *t239_ape_trace_hsp(void)
{
    static bool opened;
    static FILE *file;

    if (!opened) {
        const char *path = getenv("T239_APE_TRACE_HSP");

        opened = true;
        file = path && *path ? fopen(path, "w") : NULL;
    }
    return file;
}

/* The host's AGIC line (IRQ 177): AGIC CPU interface 0's output. */
static void t239_ape_host_line_update(T239ApeState *s)
{
    int level = s->agic_host_out;

    if (level != s->host_level) {
        FILE *trace = t239_ape_trace_hsp();

        s->host_level = level;
        if (trace) {
            fprintf(trace, "t239-ape: host mailbox interrupt %d at %" PRId64 " ms\n", level,
                     g_get_monotonic_time() / 1000);
        }
        qemu_set_irq(s->host_irq, level);
    }
}

static void t239_ape_hsp_update(T239ApeState *s, unsigned n)
{
    DeviceState *gicdev = DEVICE(&s->agic);
    bool full = s->hsp_sm[n] & 0x80000000u;

    qemu_set_irq(qdev_get_gpio_in(gicdev, HSP_AGIC_FULL + n - 32),
                 full && (s->hsp_full_ie[n] & 1));
    qemu_set_irq(qdev_get_gpio_in(gicdev, HSP_AGIC_EMPTY + n - 32),
                 !full && (s->hsp_empty_ie[n] & 1));
    t239_ape_host_line_update(s);
}

static void t239_ape_hsp_log(T239ApeState *s, const char *op, hwaddr addr, uint64_t val)
{
    FILE *trace = t239_ape_trace_hsp();

    if (trace) {
        fprintf(trace, "t239-hsp: %s +0x%05" HWADDR_PRIx " = 0x%08" PRIx64 " (%s cpu %d) at %"
                PRId64 " ms\n", op, addr, val,
                current_cpu && current_cpu->cluster_index == 1 ? "adsp" : "host",
                current_cpu ? current_cpu->cpu_index : -1, g_get_monotonic_time() / 1000);
    }
}

static uint64_t t239_ape_hsp_read(void *opaque, hwaddr addr, unsigned size)
{
    T239ApeState *s = opaque;
    uint64_t val = 0;

    if (addr >= HSP_SM_REGION) {
        unsigned n = (addr - HSP_SM_REGION) / HSP_SM_STRIDE;
        hwaddr reg = (addr - HSP_SM_REGION) % HSP_SM_STRIDE;

        if (n < T239_APE_HSP_NUM_SM) {
            switch (reg) {
            case 0x0:
                val = s->hsp_sm[n];
                break;
            case 0x4:
                val = s->hsp_full_ie[n];
                break;
            case 0x8:
                val = s->hsp_empty_ie[n];
                break;
            }
        }
    } else if (addr == 0x380) {
        /* HSP_INT_DIMENSIONING: 8 shared mailboxes, 8 shared interrupts. */
        val = T239_APE_HSP_NUM_SM | (8 << 16);
    } else if (addr < sizeof(s->hsp_common)) {
        val = s->hsp_common[addr / 4];
    }
    /* Mailbox data reads are polled; log those that see a message. */
    if (addr < HSP_SM_REGION || (addr - HSP_SM_REGION) % HSP_SM_STRIDE ||
        (val & 0x80000000u)) {
        t239_ape_hsp_log(s, "read ", addr, val);
    }
    return val;
}

static void t239_ape_hsp_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    T239ApeState *s = opaque;

    t239_ape_hsp_log(s, "write", addr, val);
    if (addr >= HSP_SM_REGION) {
        unsigned n = (addr - HSP_SM_REGION) / HSP_SM_STRIDE;
        hwaddr reg = (addr - HSP_SM_REGION) % HSP_SM_STRIDE;

        if (n >= T239_APE_HSP_NUM_SM) {
            return;
        }
        switch (reg) {
        case 0x0:
            s->hsp_sm[n] = val;
            break;
        case 0x4:
            s->hsp_full_ie[n] = val;
            break;
        case 0x8:
            s->hsp_empty_ie[n] = val;
            break;
        default:
            return;
        }
        t239_ape_hsp_update(s, n);
    } else if (addr < sizeof(s->hsp_common)) {
        s->hsp_common[addr / 4] = val;
    }
}

static const MemoryRegionOps t239_ape_hsp_ops = {
    .read = t239_ape_hsp_read,
    .write = t239_ape_hsp_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/*
 * AMISC. Before audio cuts the ADSP's power for sleep it tells the ADSP to
 * suspend, then polls ADSP_STATUS every 10 ms until the L2 cache is idle
 * with its clock stopped, four times in a row; after 99 tries it aborts.
 * The ADSP kernel ends its suspend by flushing the caches and parking every
 * core in a WFI loop, which is when the hardware stops the L2. Six words
 * from 0x60 (not identified, one of audio's "still busy" conditions when set,
 * cleared through 0x78-0x80) stay zero.
 */
#define AMISC_ADSP_STATUS       0x14
#define ADSP_STATUS_L2_IDLE     (1u << 31)
#define ADSP_STATUS_L2_CLKSTOP  (1u << 30)
/* The system counter, as the ADSP reads it for time stamps. */
#define AMISC_TSC_LO            0x4c
#define AMISC_TSC_HI            0x50
#define AMISC_TSC_PERIOD_NS     32              /* 31.25 MHz */

static bool t239_ape_cores_asleep(T239ApeState *s)
{
    for (unsigned i = 0; i < s->num_cores; i++) {
        CPUARMState *env = &s->cpu[i].env;

        /*
         * A parked core has also turned its data cache off, which tells it
         * from a running one if a pending interrupt keeps ending its WFI.
         */
        if (s->cpu[i].power_state != PSCI_OFF && !qatomic_read(&CPU(&s->cpu[i])->halted) &&
            (A32_BANKED_CURRENT_REG_GET(env, sctlr) & SCTLR_C)) {
            return false;
        }
    }
    return true;
}

static uint64_t t239_ape_amisc_read(void *opaque, hwaddr addr, unsigned size)
{
    T239ApeState *s = opaque;
    uint64_t ticks = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / AMISC_TSC_PERIOD_NS;

    switch (addr) {
    case AMISC_ADSP_STATUS:
        return t239_ape_cores_asleep(s) ? ADSP_STATUS_L2_IDLE | ADSP_STATUS_L2_CLKSTOP : 0;
    case AMISC_TSC_LO:
        return extract64(ticks, 0, 32);
    case AMISC_TSC_HI:
        return extract64(ticks, 32, 32);
    case 0x60 ... 0x74:
        return 0;
    default:
        qemu_log_mask(LOG_UNIMP, "t239-ape: AMISC read 0x%03" HWADDR_PRIx "\n", addr);
        return 0;
    }
}

static void t239_ape_amisc_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    if (addr < 0x78 || addr > 0x80) {
        qemu_log_mask(LOG_UNIMP, "t239-ape: AMISC write 0x%03" HWADDR_PRIx " = 0x%08" PRIx64 "\n",
                      addr, val);
    }
}

static const MemoryRegionOps t239_ape_amisc_ops = {
    .read = t239_ape_amisc_read,
    .write = t239_ape_amisc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void t239_ape_agic_host_irq(void *opaque, int n, int level)
{
    T239ApeState *s = opaque;

    s->agic_host_out = level;
    t239_ape_host_line_update(s);
}

/* For debugging a hang: qom-set <ape> dump-state true logs the ADSP's state. */
static bool t239_ape_get_dump(Object *obj, Error **errp)
{
    return false;
}

static void t239_ape_set_dump(Object *obj, bool value, Error **errp)
{
    T239ApeState *s = T239_APE(obj);

    for (unsigned n = 0; n < T239_APE_HSP_NUM_SM; n++) {
        qemu_log("t239-hsp: sm%u 0x%08x full ie %u empty ie %u\n", n, s->hsp_sm[n],
                 s->hsp_full_ie[n], s->hsp_empty_ie[n]);
    }
    t239_ape_dump(s);
}

static void t239_ape_init(Object *obj)
{
    T239ApeState *s = T239_APE(obj);

    object_initialize_child(obj, "cluster", &s->cluster, TYPE_CPU_CLUSTER);
    object_initialize_child(obj, "agic", &s->agic, TYPE_ARM_GIC);
    object_initialize_child(obj, "a9gic", &s->lgic, TYPE_ARM_GIC);
    object_initialize_child(obj, "scu", &s->scu, TYPE_A9_SCU);
    object_initialize_child(obj, "gtimer", &s->gtimer, TYPE_A9_GTIMER);
    object_initialize_child(obj, "mptimer", &s->mptimer, TYPE_ARM_MPTIMER);
    object_initialize_child(obj, "wdt", &s->wdt, TYPE_ARM_MPTIMER);
    object_initialize_child(obj, "audio", &s->audio, TYPE_T239_APE_AUDIO);
    qdev_init_gpio_in_named(DEVICE(obj), t239_ape_agic_host_irq, "agic-host", 1);
}

static void t239_ape_reset(DeviceState *dev)
{
    T239ApeState *s = T239_APE(dev);

    s->reset_device = 0;
    s->running = false;
    s->agic_host_out = 0;
    s->host_level = 0;
    memset(s->hsp_common, 0, sizeof(s->hsp_common));
    for (unsigned n = 0; n < T239_APE_HSP_NUM_SM; n++) {
        s->hsp_sm[n] = 0;
        s->hsp_full_ie[n] = 1;
        s->hsp_empty_ie[n] = 1;
    }
}

static int t239_ape_post_load(void *opaque, int version_id)
{
    T239ApeState *s = opaque;

    /*
     * The CPUs (power state, halted) and the GICs, timers, SCU and L2 are
     * restored by their own vmstate. Rebuild the DRAM aliases from the
     * ADSP stream's tables, which the SMMU and RAM have loaded by now.
     */
    t239_ape_rebuild_dram(s);

    /* Older snapshots have the empty interrupts of audio's mailboxes off. */
    for (unsigned n = 0; n < T239_APE_HSP_NUM_SM; n++) {
        if (!s->hsp_empty_ie[n]) {
            s->hsp_empty_ie[n] = 1;
            t239_ape_hsp_update(s, n);
        }
    }
    return 0;
}

static const VMStateDescription vmstate_t239_ape = {
    .name = "t239-ape",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = t239_ape_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(hsp_sm, T239ApeState, T239_APE_HSP_NUM_SM),
        VMSTATE_UINT32_ARRAY(hsp_full_ie, T239ApeState, T239_APE_HSP_NUM_SM),
        VMSTATE_UINT32_ARRAY(hsp_empty_ie, T239ApeState, T239_APE_HSP_NUM_SM),
        VMSTATE_UINT32_ARRAY(hsp_common, T239ApeState, 0x400 / 4),
        VMSTATE_INT32(agic_host_out, T239ApeState),
        VMSTATE_INT32(host_level, T239ApeState),
        VMSTATE_UINT32(reset_device, T239ApeState),
        VMSTATE_BOOL(running, T239ApeState),
        VMSTATE_END_OF_LIST()
    },
};

static Property t239_ape_properties[] = {
    DEFINE_PROP_UINT32("dram-max-mhz", T239ApeState, dram_max_mhz, 0),
    DEFINE_PROP_LINK("smmu", T239ApeState, smmu, TYPE_DEVICE, DeviceState *),
    DEFINE_PROP_UINT32("device-name", T239ApeState, device_name, 1),
    DEFINE_PROP_LINK("sysmem", T239ApeState, sysmem, TYPE_MEMORY_REGION, MemoryRegion *),
    /* Four: the firmware names per-core interrupts for cores 1-3 and waits for each. */
    DEFINE_PROP_UINT32("num-cores", T239ApeState, num_cores, 4),
    DEFINE_PROP_UINT64("cbar", T239ApeState, cbar, 0x00002000),
    DEFINE_PROP_END_OF_LIST(),
};

static void t239_ape_class_init(ObjectClass *klass, void *data)
{
    object_class_property_add_bool(klass, "dump-state", t239_ape_get_dump, t239_ape_set_dump);
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = t239_ape_realize;
    dc->reset = t239_ape_reset;
    dc->vmsd = &vmstate_t239_ape;
    device_class_set_props(dc, t239_ape_properties);
}

static const TypeInfo t239_ape_info = {
    .name = TYPE_T239_APE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(T239ApeState),
    .instance_init = t239_ape_init,
    .class_init = t239_ape_class_init,
};

static void t239_ape_register_types(void)
{
    type_register_static(&t239_ape_info);
}

type_init(t239_ape_register_types)
