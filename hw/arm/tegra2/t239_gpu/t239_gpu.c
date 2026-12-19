/*
 * T239 GPU (ga10f) register aperture, BAR0 at 0x17000000.
 *
 * Only what nvservices' nvgpu needs to bring the GPU up is modelled:
 * registers hold their values, and the few that hardware updates on its
 * own are answered as finished. Nothing is executed on the GPU yet.
 *
 *   0x000000  PMC_BOOT_0: nvgpu accepts the chip when
 *             BOOT_0 & 0x1ff00000 == 0x17e00000 (architecture 0x17 Ampere,
 *             implementation 0xe); the revision byte (A1) is provisional.
 *   0x12004c  trigger: nvgpu writes 4, then waits for 0 and requires
 *   0x120050  bit 0 (success). Completes at once.
 *   0x100c80  fb_mmu_ctrl: the MMU request FIFO always reads empty
 *             (bit 15) with space for 16 requests (23:16), so TLB
 *             invalidates complete at once.
 *   0x10b388  PMU RISC-V cpuctl: starting the core does not run the boot
 *             ROM or NVIDIA's signed PMU firmware; the boot ROM result
 *             (br_retcode, 0x10b65c) reads PASS at once.
 *   0x409xxx  FECS (graphics context-switch falcon): its microcode is not
 *             run. Starting the CPU (cpuctl 0x409100 or its alias 0x409130,
 *             STARTCPU bit 1) posts "init complete" (1) in mailbox 0, and
 *             each method pushed through 0x409504 is answered the way
 *             nvgpu's FECS op table waits for it; see fecs_method().
 *   0x070000  flush: fb_flush, l2_system_invalidate (0x04),
 *             l2_clean_comptags (0x0c), l2_flush_dirty (0x10). nvgpu writes
 *             pending and waits for pending/outstanding to clear; there is
 *             no cache to flush, so they clear at once.
 *
 * Topology (provisional, Ampere register layout as nvgpu reads it):
 * 1 GPC with 6 TPCs (12 SMs) in 3 PES of 2 TPCs, 4 ZCULL banks, 2 ROPs,
 * 1 FBP, 2 LTCs with 2 slices each.
 *   0x022430/34/38  TOP num_gpcs / tpc_per_gpc / num_fbps
 *   0x022454        TOP num_ltcs
 *   0x022460/80     TOP num_pes_per_gpc / num_rop_per_gpc
 *   0x502608        GPC0 fs_gpc: available TPCs (4:0), zculls (20:16)
 *   0x500c30+4*pes  GPC0 PD pes_tpc_id_mask
 *   0x12006c/74/78  PRI ringmaster enum_ltc / enum_fbp / enum_gpc
 *   0x004c7c        FB hshub_prg_config: num_hshubs (2:1) = 1
 *   0x17e280        LTCS CBC_PARAM: bytes per compression tag line per slice
 *   0x17e3f4        LTCS CBC_PARAM2: slices per LTC, cache line size,
 *                   and GOBs per compression tag line per slice
 * The fuse block (0x820000) reads 0 (nothing floorswept) except the PMU
 * fuses: nvgpu requires the PMU's RISC-V core (fuse_pmu_dcs, 0x820af8)
 * and its boot ROM (fuse_pmu_nvriscv_bre_en, 0x820b00).
 *
 * GR broadcast: a write to the all-GPCs window (0x418000-0x41ffff) also
 * lands in each GPC's own registers (0x500000 + gpc * 0x8000), and one to
 * the all-TPCs window inside it (0x419800-0x419fff) in each TPC's
 * (GPC base + 0x4000 + tpc * 0x800), the layout nvgpu's ga10b litter
 * values describe.
 *
 * Device info (TOP 0x0224fc cfg, rows from 0x022800, 3 rows a device as
 * nvgpu's ga10b parser reads them) lists three engines, all provisional:
 *   GR    type 0,  runlist 0x3400 rleng 0, engine 0, PRI 0x400000
 *   LCE0  type 19, runlist 0x3400 rleng 1, engine 1 (GR copy engine)
 *   LCE1  type 19, runlist 0x3800 rleng 0, engine 2 (async copy engine)
 * Each runlist has its channel RAM offset, ESCHED thread and one PBDMA
 * in its config registers, and per-engine status/debug registers.
 *
 * Unknown registers are logged on first read and first writes, and a
 * register read many times in a row (a poll nobody answers) is reported.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/sysbus.h"
#include "t239_gpu.h"

OBJECT_DECLARE_SIMPLE_TYPE(T239GpuState, T239_GPU)

#define GPU_SIZE              0x1000000

#define NUM_GPCS              1
#define NUM_TPC_PER_GPC       6
#define NUM_ZCULL_BANKS       4
#define NUM_LTCS              2
#define NUM_SLICES_PER_LTC    2

/* Each compression tag line describes a 64 KiB page spread across all
 * slices. A 512-byte GOB has two bytes of compression status. */
#define GOBS_PER_CTAG_LINE_PER_SLICE ((64 * 1024) / (512 * NUM_LTCS * NUM_SLICES_PER_LTC))
#define CTAG_LINE_BYTES_PER_SLICE (2 * GOBS_PER_CTAG_LINE_PER_SLICE)

#define PMC_BOOT_0            0x000000
#define PMC_BOOT_0_GA10F_A1   0x17e000a1

#define TRIGGER_12004C        0x12004c
#define STATUS_120050         0x120050
#define PMU_RISCV_BASE        0x10b000
#define PRISCV_CPUCTL         0x388
#define PRISCV_CPUCTL_START   0x1
#define PRISCV_BR_RETCODE     0x65c
#define PRISCV_BR_PASS        0x3
#define FECS_CPUCTL           0x409100
#define FECS_CPUCTL_ALIAS     0x409130
#define FECS_CPUCTL_START     (1u << 1)
#define FECS_METHOD_DATA      0x409500
#define FECS_METHOD_PUSH      0x409504
#define FECS_MAILBOX(i)       (0x409800 + (i) * 4)
#define FECS_MAILBOX_PASS     1u
#define FECS_INIT_COMPLETE    1u

/* Context image sizes FECS reports (bytes), provisional. */
#define FECS_GOLDEN_IMAGE_SIZE   0x40000u
#define FECS_ZCULL_IMAGE_SIZE    0x1000u
#define FECS_PM_IMAGE_SIZE       0x10000u
#define FECS_REGLIST_IMAGE_SIZE  0x1000u
#define FECS_PREEMPT_IMAGE_SIZE  0x40000u

#define FUSE_PDI_LO           0x820344
#define FUSE_PDI_HI           0x820348
#define FUSE_PDI_STATUS       0x823000
#define FUSE_PDI_LOADED       (1u << 1)

#define FB_MMU_CTRL           0x100c80
#define FB_MMU_CTRL_IDLE      0x00108000u   /* pri_fifo_space 16, pri_fifo_empty */

static const struct {
    uint32_t off;
    uint32_t val;
} t239_gpu_init[] = {
    { 0x022430, NUM_GPCS },     /* TOP num_gpcs */
    { 0x022434, NUM_TPC_PER_GPC }, /* TOP tpc_per_gpc */
    { 0x022438, 1 },            /* TOP num_fbps */
    { 0x022454, NUM_LTCS },     /* TOP num_ltcs */
    { 0x022460, 3 },            /* TOP num_pes_per_gpc */
    { 0x022480, 2 },            /* TOP num_rop_per_gpc */
    /* GA10B's full ZCULL bank count. The driver rejects a partial count below
     * the number of TPCs. Use the same provisional geometry for GA10F. */
    { 0x502608, (NUM_ZCULL_BANKS << 16) | NUM_TPC_PER_GPC }, /* GPC0 fs_gpc */
    { 0x500c30, 0x03 },         /* GPC0 PES0: TPC 0-1 */
    { 0x500c34, 0x0c },         /* GPC0 PES1: TPC 2-3 */
    { 0x500c38, 0x30 },         /* GPC0 PES2: TPC 4-5 */
    { 0x12006c, NUM_LTCS },     /* PRI ringmaster enum_ltc */
    { 0x120074, 1 },            /* PRI ringmaster enum_fbp */
    { 0x120078, NUM_GPCS },     /* PRI ringmaster enum_gpc */
    { 0x17e280, CTAG_LINE_BYTES_PER_SLICE },
    { 0x17e3f4, (NUM_SLICES_PER_LTC << 28) | GOBS_PER_CTAG_LINE_PER_SLICE },
    { 0x004c7c, 1 << 1 },       /* FB hshub_prg_config: 1 HSHUB */
    { 0x820af8, 1 },            /* fuse_pmu_dcs: RISC-V core selected */
    { 0x820b00, 1 },            /* fuse_pmu_nvriscv_bre_en */
};

#define GPCS_BCAST_BASE       0x418000
#define GPCS_BCAST_END        0x420000
#define TPCS_BCAST_BASE       0x419800
#define TPCS_BCAST_END        0x41a000
#define GPC_BASE              0x500000
#define GPC_STRIDE            0x8000
#define TPC_IN_GPC_BASE       0x4000
#define TPC_IN_GPC_STRIDE     0x800

#define TOP_DEVICE_INFO_CFG   0x0224fc
#define TOP_DEVICE_INFO2      0x022800

#define DEVINFO_ROW0(type, inst, fault) \
    (0x80000000u | ((type) << 24) | ((inst) << 16) | (fault))
#define DEVINFO_ROW1(pri_base, reset) \
    (0x80000000u | 0x40000000u | ((pri_base) & 0x03ffff00u) | (reset))
#define DEVINFO_ROW2(rl_base, rleng) (((rl_base) & 0x03fffc00u) | (rleng))

static const uint32_t t239_gpu_devinfo[] = {
    DEVINFO_ROW0(0, 0, 0x40),  DEVINFO_ROW1(0x400000, 0x00), DEVINFO_ROW2(0x3400, 0),
    DEVINFO_ROW0(19, 0, 0x0f), DEVINFO_ROW1(0x104000, 0x06), DEVINFO_ROW2(0x3400, 1),
    DEVINFO_ROW0(19, 1, 0x10), DEVINFO_ROW1(0x105000, 0x07), DEVINFO_ROW2(0x3800, 0),
};

/* Runlist registers, relative to the runlist base. */
#define RL_CHANNEL_CONFIG     0x004
#define RL_FB_CONFIG          0x00c
#define RL_PBDMA_CONFIG0      0x010
#define RL_ENGINE_STATUS1(i)  (0x204 + (i) * 64)
#define RL_ENGINE_DEBUG(i)    (0x228 + (i) * 64)

static const struct {
    uint32_t base;
    uint32_t chram;
    uint32_t fb_thread;
    uint32_t pbdma_id;
    uint32_t pbdma_base;
    uint32_t engine_id[2];
    uint32_t intr_id[2];
    unsigned engines;
} t239_gpu_runlists[] = {
    { 0x3400, 0xa10000, 0, 0, 0x040000, { 0, 1 }, { 0, 1 }, 2 },
    { 0x3800, 0xa12000, 1, 1, 0x042000, { 2, 0 }, { 2, 0 }, 1 },
};

#define MAX_WRITE_LOGS        512
#define POLL_REPORT           50
#define MAX_POLL_LOGS         64

struct T239GpuState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    uint32_t *regs;
    unsigned long *read_seen;
    unsigned write_logs;
    hwaddr poll_off;
    uint32_t poll_count;
    unsigned poll_logs;
};

/*
 * Answer a method pushed to FECS. nvgpu (gm20b/ga10b gr_falcon) clears
 * mailbox 0, writes the method data and the method address, then waits on a
 * mailbox: a non-zero value for the DISCOVER methods (the size is returned
 * in mailbox 0), 1 in mailbox 0 for the reglist methods, bit 4 for
 * BIND_POINTER, bit 0 for WFI_GOLDEN_SAVE and PASS in mailbox 1 for
 * STOP/START_CTXSW and HALT_PIPELINE.
 */
static void fecs_method(T239GpuState *s, uint32_t method, uint32_t data)
{
    uint32_t *mb0 = &s->regs[FECS_MAILBOX(0) / 4];
    uint32_t *mb1 = &s->regs[FECS_MAILBOX(1) / 4];
    const char *name;

    switch (method) {
    case 0x03: name = "bind_pointer";       *mb0 |= 0x10; break;
    case 0x04: name = "halt_pipeline";      *mb1 = FECS_MAILBOX_PASS; break;
    case 0x09: name = "wfi_golden_save";    *mb0 |= 0x1; break;
    case 0x10: name = "discover_image_size"; *mb0 = FECS_GOLDEN_IMAGE_SIZE; break;
    case 0x16: name = "discover_zcull_image_size"; *mb0 = FECS_ZCULL_IMAGE_SIZE; break;
    case 0x1a: name = "discover_preemption_image_size"; *mb0 = FECS_PREEMPT_IMAGE_SIZE; break;
    case 0x21: name = "set_watchdog_timeout"; break;
    case 0x25: name = "discover_pm_image_size"; *mb0 = FECS_PM_IMAGE_SIZE; break;
    case 0x30: name = "discover_reglist_image_size"; *mb0 = FECS_REGLIST_IMAGE_SIZE; break;
    case 0x31: name = "set_reglist_bind_instance"; *mb0 = 1; break;
    case 0x32: name = "set_reglist_virtual_address"; *mb0 = 1; break;
    case 0x38: name = "stop_ctxsw";         *mb1 = FECS_MAILBOX_PASS; break;
    case 0x39: name = "start_ctxsw";        *mb1 = FECS_MAILBOX_PASS; break;
    default:
        name = "unknown";
        *mb0 = 1;
        break;
    }
    qemu_log_mask(LOG_UNIMP, "t239-gpu: FECS method 0x%03x (%s) data 0x%08x\n",
                  method, name, data);
}

static uint64_t t239_gpu_read(void *opaque, hwaddr off, unsigned size)
{
    T239GpuState *s = opaque;
    uint32_t v = s->regs[off / 4];

    /* The virtual GPU has no fused device identifier. Its zero-valued
     * identifier is available at reset, so no shadow-load wait is needed. */
    if (off == FUSE_PDI_STATUS) {
        v = FUSE_PDI_LOADED;
    } else if (off == FUSE_PDI_LO || off == FUSE_PDI_HI) {
        v = 0;
    } else if (off == FB_MMU_CTRL) {
        v |= FB_MMU_CTRL_IDLE;
    }

    if (!test_and_set_bit(off / 4, s->read_seen)) {
        qemu_log_mask(LOG_UNIMP, "t239-gpu: first read of 0x%06" HWADDR_PRIx " = 0x%08x\n", off, v);
    }
    if (off == s->poll_off) {
        if (++s->poll_count == POLL_REPORT && s->poll_logs < MAX_POLL_LOGS) {
            s->poll_logs++;
            qemu_log_mask(LOG_UNIMP, "t239-gpu: 0x%06" HWADDR_PRIx " read %u times in a row, still 0x%08x\n",
                          off, POLL_REPORT, v);
        }
    } else {
        s->poll_off = off;
        s->poll_count = 1;
    }
    return v;
}

static void t239_gpu_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    T239GpuState *s = opaque;

    if (s->regs[off / 4] != v && s->write_logs < MAX_WRITE_LOGS) {
        s->write_logs++;
        qemu_log_mask(LOG_UNIMP, "t239-gpu: write 0x%06" HWADDR_PRIx " = 0x%08x\n", off, (uint32_t)v);
    }

    if (off >= GPCS_BCAST_BASE && off < GPCS_BCAST_END) {
        for (unsigned gpc = 0; gpc < NUM_GPCS; gpc++) {
            hwaddr gpc_base = GPC_BASE + gpc * GPC_STRIDE;

            if (off >= TPCS_BCAST_BASE && off < TPCS_BCAST_END) {
                for (unsigned tpc = 0; tpc < NUM_TPC_PER_GPC; tpc++) {
                    s->regs[(gpc_base + TPC_IN_GPC_BASE + tpc * TPC_IN_GPC_STRIDE +
                             (off - TPCS_BCAST_BASE)) / 4] = v;
                }
            } else {
                s->regs[(gpc_base + (off - GPCS_BCAST_BASE)) / 4] = v;
            }
        }
    }

    switch (off) {
    case PMC_BOOT_0:
        return; /* read-only */
    case 0x070000:
    case 0x070004:
    case 0x07000c:
    case 0x070010:
        s->regs[off / 4] = 0;
        return;
    case FECS_CPUCTL:
    case FECS_CPUCTL_ALIAS:
        s->regs[off / 4] = v & ~FECS_CPUCTL_START;
        if (v & FECS_CPUCTL_START) {
            qemu_log_mask(LOG_UNIMP, "t239-gpu: FECS started (microcode not run)\n");
            s->regs[FECS_MAILBOX(0) / 4] = FECS_INIT_COMPLETE;
        }
        return;
    case FECS_METHOD_PUSH:
        s->regs[off / 4] = v;
        fecs_method(s, v & 0xfff, s->regs[FECS_METHOD_DATA / 4]);
        return;
    case PMU_RISCV_BASE + PRISCV_CPUCTL:
        s->regs[off / 4] = v;
        if (v & PRISCV_CPUCTL_START) {
            qemu_log_mask(LOG_UNIMP, "t239-gpu: PMU RISC-V started (firmware not run)\n");
            s->regs[(PMU_RISCV_BASE + PRISCV_BR_RETCODE) / 4] = PRISCV_BR_PASS;
        }
        return;
    case TRIGGER_12004C:
        /* The operation finishes at once and reports success. */
        s->regs[STATUS_120050 / 4] |= 1;
        s->regs[off / 4] = 0;
        return;
    default:
        s->regs[off / 4] = v;
        return;
    }
}

static const MemoryRegionOps t239_gpu_ops = {
    .read = t239_gpu_read,
    .write = t239_gpu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void t239_gpu_reset(DeviceState *dev)
{
    T239GpuState *s = T239_GPU(dev);

    memset(s->regs, 0, GPU_SIZE);
    s->regs[PMC_BOOT_0 / 4] = PMC_BOOT_0_GA10F_A1;
    for (size_t i = 0; i < ARRAY_SIZE(t239_gpu_init); i++) {
        s->regs[t239_gpu_init[i].off / 4] = t239_gpu_init[i].val;
    }
    /* Device info: version 2, number of rows in 31:20. */
    s->regs[TOP_DEVICE_INFO_CFG / 4] = (ARRAY_SIZE(t239_gpu_devinfo) << 20) | 2;
    for (size_t i = 0; i < ARRAY_SIZE(t239_gpu_devinfo); i++) {
        s->regs[TOP_DEVICE_INFO2 / 4 + i] = t239_gpu_devinfo[i];
    }
    for (size_t i = 0; i < ARRAY_SIZE(t239_gpu_runlists); i++) {
        uint32_t b = t239_gpu_runlists[i].base;

        s->regs[(b + RL_CHANNEL_CONFIG) / 4] = t239_gpu_runlists[i].chram;
        s->regs[(b + RL_FB_CONFIG) / 4] = t239_gpu_runlists[i].fb_thread;
        s->regs[(b + RL_PBDMA_CONFIG0) / 4] = 0x80000000u |
            (t239_gpu_runlists[i].pbdma_base & 0x03fffc00u) | t239_gpu_runlists[i].pbdma_id;
        for (unsigned e = 0; e < t239_gpu_runlists[i].engines; e++) {
            s->regs[(b + RL_ENGINE_STATUS1(e)) / 4] = t239_gpu_runlists[i].intr_id[e] << 16;
            s->regs[(b + RL_ENGINE_DEBUG(e)) / 4] = t239_gpu_runlists[i].engine_id[e] << 24;
        }
    }
    s->poll_off = (hwaddr)-1;
    s->poll_count = 0;
}

static void t239_gpu_realize(DeviceState *dev, Error **errp)
{
    T239GpuState *s = T239_GPU(dev);

    s->regs = g_new0(uint32_t, GPU_SIZE / 4);
    s->read_seen = bitmap_new(GPU_SIZE / 4);
    memory_region_init_io(&s->iomem, OBJECT(dev), &t239_gpu_ops, s, "t239-gpu", GPU_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
}

static void t239_gpu_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = t239_gpu_realize;
    dc->reset = t239_gpu_reset;
    dc->desc = "T239 GPU (ga10f) registers";
}

static const TypeInfo t239_gpu_info = {
    .name = TYPE_T239_GPU,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(T239GpuState),
    .class_init = t239_gpu_class_init,
};

static void t239_gpu_register_types(void)
{
    type_register_static(&t239_gpu_info);
}

type_init(t239_gpu_register_types)
