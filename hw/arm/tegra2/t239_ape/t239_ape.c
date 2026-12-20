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
#include "qapi/error.h"
#include "hw/qdev-properties.h"
#include "hw/irq.h"
#include "exec/address-spaces.h"
#include "target/arm/arm-powerctl.h"
#include "t239_ape.h"
#include "../t239_smmu/t239_smmu.h"

#define ADSP_RESET_DEVICE   0x40001402u
#define ADSP_CLUSTER_ID     1
#define ADSP_MPIDR_BASE     0xf00u           /* Aff1 0xf: apart from the host cores */
#define AGIC_NUM_IRQ        256

#define RESET_PORT_DEVICE   0x0
#define RESET_PORT_OP       0x4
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
    if (s->rebuilds < 64) {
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

static void t239_ape_start(T239ApeState *s)
{
    uint32_t vector = 0;

    if (s->running) {
        t239_ape_stop(s);
    }
    address_space_read(&address_space_memory, T239_APE_EVP_BASE + 0x720,
                       MEMTXATTRS_UNSPECIFIED, &vector, sizeof(vector));
    qemu_log("t239-ape: ADSP released from reset, reset vector -> 0x%08x\n",
             le32_to_cpu(vector));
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

    return offset == RESET_PORT_DEVICE ? s->reset_device : 0;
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
    return memory_region_dispatch_read(opaque, offset, data,
                                       size_memop(size) | MO_LE,
                                       agic_control_attrs(attrs));
}

static MemTxResult agic_control_write(void *opaque, hwaddr offset, uint64_t data,
                                      unsigned size, MemTxAttrs attrs)
{
    return memory_region_dispatch_write(opaque, offset, data,
                                        size_memop(size) | MO_LE,
                                        agic_control_attrs(attrs));
}

static const MemoryRegionOps agic_control_ops = {
    .read_with_attrs = agic_control_read,
    .write_with_attrs = agic_control_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void t239_ape_realize(DeviceState *dev, Error **errp)
{
    T239ApeState *s = T239_APE(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    DeviceState *gicdev;
    SysBusDevice *gicbus;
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

    /* AGIC CPU interface 0 belongs to the host. ADSP software runs
     * in both Secure and Non-secure states on interfaces 1 through 4. */
    gicdev = DEVICE(&s->agic);
    qdev_prop_set_uint32(gicdev, "num-cpu", 1 + s->num_cores);
    qdev_prop_set_uint32(gicdev, "num-irq", AGIC_NUM_IRQ);
    qdev_prop_set_uint32(gicdev, "revision", 2);
    qdev_prop_set_bit(gicdev, "has-security-extensions", true);
    qdev_prop_set_int32(gicdev, "cpu-remap-default", 0);
    /* The A9 timers below are wired to the AGIC's local CPU banks. */
    qdev_prop_set_bit(gicdev, "remap-ppi-inputs", false);
    for (i = 0; i < s->num_cores; i++) {
        char name[24];

        snprintf(name, sizeof(name), "cpu-remap%u", i + 1);
        qdev_prop_set_int32(gicdev, name, first_cpu_index + i);
    }
    if (!sysbus_realize(SYS_BUS_DEVICE(gicdev), errp)) {
        return;
    }
    gicbus = SYS_BUS_DEVICE(gicdev);
    /* AGIC CPU interface 0's interrupt goes to the host (our sysbus IRQ 0). */
    sysbus_init_irq(sbd, &s->host_irq);
    sysbus_connect_irq(gicbus, 0, qdev_get_gpio_in_named(dev, "agic-host", 0));
    for (i = 0; i < s->num_cores; i++) {
        DeviceState *cpudev = DEVICE(&s->cpu[i]);
        unsigned n = 1 + s->num_cores;

        sysbus_connect_irq(gicbus, 1 + i, qdev_get_gpio_in(cpudev, ARM_CPU_IRQ));
        sysbus_connect_irq(gicbus, n + 1 + i, qdev_get_gpio_in(cpudev, ARM_CPU_FIQ));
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

    memory_region_init(&s->private, OBJECT(s), "t239-adsp-private", 0x3000);
    memory_region_add_subregion(&s->private, 0x0000,
                                sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->scu), 0));
    memory_region_add_subregion(&s->private, 0x0100, sysbus_mmio_get_region(gicbus, 1));
    memory_region_add_subregion(&s->private, 0x0200,
                                sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->gtimer), 0));
    memory_region_add_subregion(&s->private, 0x0600,
                                sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->mptimer), 0));
    memory_region_add_subregion(&s->private, 0x0620,
                                sysbus_mmio_get_region(SYS_BUS_DEVICE(&s->wdt), 0));
    memory_region_add_subregion(&s->private, 0x1000, sysbus_mmio_get_region(gicbus, 0));
    memory_region_add_subregion(&s->private, 0x2000,
                                sysbus_mmio_get_region(SYS_BUS_DEVICE(s->l2c), 0));
    memory_region_add_subregion_overlap(&s->bus, s->cbar, &s->private, 3);

    for (i = 0; i < s->num_cores; i++) {
        int ppibase = (AGIC_NUM_IRQ - 32) + (1 + i) * 32;

        sysbus_connect_irq(SYS_BUS_DEVICE(&s->gtimer), i, qdev_get_gpio_in(gicdev, ppibase + 27));
        sysbus_connect_irq(SYS_BUS_DEVICE(&s->mptimer), i, qdev_get_gpio_in(gicdev, ppibase + 29));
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
}

static void t239_ape_agic_host_irq(void *opaque, int n, int level)
{
    T239ApeState *s = opaque;

    qemu_set_irq(s->host_irq, level);
}

static void t239_ape_init(Object *obj)
{
    T239ApeState *s = T239_APE(obj);

    object_initialize_child(obj, "cluster", &s->cluster, TYPE_CPU_CLUSTER);
    object_initialize_child(obj, "agic", &s->agic, TYPE_ARM_GIC);
    object_initialize_child(obj, "scu", &s->scu, TYPE_A9_SCU);
    object_initialize_child(obj, "gtimer", &s->gtimer, TYPE_A9_GTIMER);
    object_initialize_child(obj, "mptimer", &s->mptimer, TYPE_ARM_MPTIMER);
    object_initialize_child(obj, "wdt", &s->wdt, TYPE_ARM_MPTIMER);
    qdev_init_gpio_in_named(DEVICE(obj), t239_ape_agic_host_irq, "agic-host", 1);
}

static void t239_ape_reset(DeviceState *dev)
{
    T239ApeState *s = T239_APE(dev);

    s->reset_device = 0;
    s->running = false;
}

static Property t239_ape_properties[] = {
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
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = t239_ape_realize;
    dc->reset = t239_ape_reset;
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
