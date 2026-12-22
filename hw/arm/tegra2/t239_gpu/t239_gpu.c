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
 *   0x404170  gr_fe_pwr_mode: power-mode requests complete at once
 *   0x10b388  PMU and GSP RISC-V cpuctl (GSP at 0x111388): starting a
 *             core does not run its boot ROM or NVIDIA's signed firmware;
 *             the boot ROM result (br_retcode, +0x65c) reads PASS at once.
 *             Stand-ins speak the firmware's message protocols instead.
 *             The GSP runs the ACR first, then the runlist scheduler.
 *   0x409xxx  FECS (graphics context-switch falcon): its microcode is not
 *             run. Starting the CPU (cpuctl 0x409100 or its alias 0x409130,
 *             STARTCPU bit 1) posts "init complete" (1) in mailbox 0, and
 *             each method pushed through 0x409504 is answered the way
 *             nvgpu's FECS op table waits for it; see fecs_method().
 *   falcon ports: the IMEM (0x180 + 16 * port) and DMEM (0x1c0 + 8 * port)
 *             control/data pairs of the PMU, GSP, FECS and GPCCS falcons
 *             auto-increment on data access (aincw bit 24, aincr bit 25),
 *             as nvgpu checks after each copy. DMEM is kept (64 KiB per
 *             falcon) so later reads see what was written; IMEM data is
 *             dropped because no falcon code runs.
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
 *   0x504330        GPC0 TPC0 sm_arch: SM 8.8, SPA 8.6, 96 warps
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
 * Runlist IDs are 0 (GR, LCE0) and 1 (LCE1), in each runlist's doorbell
 * config. Each runlist has its channel RAM offset, ESCHED thread and one PBDMA
 * in its config registers, and per-engine status/debug registers.
 *
 * Unknown registers are logged on first read and first writes, and a
 * register read many times in a row (a poll nobody answers) is reported.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "migration/misc.h"
#include "migration/vmstate.h"
#include "exec/address-spaces.h"
#include "qemu/main-loop.h"
#include "qemu/rcu.h"
#include "qemu/thread.h"
#include "qemu/queue.h"
#include "qemu/timer.h"
#include "write_tracker.h"
#include "sysemu/runstate.h"
#include "t239_perf.h"
#include "../ahb/gpu/core/gpu_core.h"
#include "t239_gpu.h"
#include "../t239_host1x/t239_host1x.h"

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
#define GSP_RISCV_BASE        0x111000
#define GSP_FALCON_CPUCTL     0x110100

/*
 * GSP scheduler (high-level). nvservices loads NVIDIA's signed GSP
 * scheduler firmware, which is not run. The model answers its message
 * protocol, which follows nvgpu's open GSP scheduler (common/gsp_scheduler):
 * queues live in EMEM, reached through four EMEMC/EMEMD ports at DMEM
 * address 1 << (tag width + 8). Messages and commands start with a 4-byte
 * header {unit_id, size, ctrl_flags, seq_id}.
 */
#define GSP_DMEM_TAG_WIDTH    8
#define GSP_EMEM_START        (1u << (GSP_DMEM_TAG_WIDTH + 8))
#define GSP_EMEM_SIZE         0x2000
#define GSP_CMDQ_OFF          0x0000
#define GSP_CMDQ_SIZE         0x1000
#define GSP_MSGQ_OFF          0x1000
#define GSP_MSGQ_SIZE         0x1000
#define GSP_MAILBOX0          0x110040
#define GSP_IRQSSET           0x110000
#define GSP_IRQSCLR           0x110004
#define GSP_IRQSTAT           0x110008
#define GSP_IRQ_SWGEN0        0x40
#define GSP_IRQ_SWGEN1        0x80
#define GSP_EMEMC0            0x110ac0
#define GSP_EMEM_PORTS        4
#define GSP_EMEM_ADDR_MASK    0xfffcu
#define GSP_QUEUE_HEAD0       0x110c00
#define GSP_QUEUE_TAIL0       0x110c04
#define GSP_MSGQ_HEAD         0x110c80
#define GSP_MSGQ_TAIL         0x110c84
#define GSP_RISCV_IRQMSET     0x111520
#define GSP_RISCV_IRQMCLR     0x111524
#define GSP_RISCV_IRQMASK     0x111528
#define GSP_RISCV_IRQDEST     0x11152c

/*
 * Ampere CPU interrupt tree (func, BAR0 + 0xb80000). Units raise a vector;
 * vector v sets bit v % 32 of leaf v / 32. Leaves 2n and 2n+1 form subtree
 * n, which is bit n of top 0. Subtree 0 carries non-stalling interrupts and
 * drives the nonstall line; subtrees 1-3 drive stall0-2. Leaves are
 * write-1-to-clear; a unit that still asserts its vector re-sets the bit.
 */
#define FUNC_INTR_LEAF        0xb81000
#define FUNC_INTR_LEAF_EN_SET 0xb81200
#define FUNC_INTR_LEAF_EN_CLR 0xb81400
#define FUNC_INTR_TOP         0xb81600
#define FUNC_INTR_TOP_EN_SET  0xb81608
#define FUNC_INTR_TOP_EN_CLR  0xb81610
#define FUNC_INTR_LEAVES      8
#define FUNC_INTR_SUBTREES    4
#define GSP_INTR_VECTOR       0x9b
#define PMU_INTR_VECTOR       0x98

/*
 * PMU (high-level). nvservices starts NVIDIA's signed PMU RTOS on the RISC-V
 * core; a stand-in answers its message protocol, nvgpu's "FB queue" flavour.
 * The mailboxes hold the physical address of an "NVRM" argument block (low
 * word in mailbox 0), which names the super surface by GPU address and the
 * PMU's instance block in the format of pwr_pmu_new_instblk. The surface has
 * two command queues of 16 0x800-byte elements and a message queue of 16
 * 0x40-byte ones; heads and tails are element indices in PMU registers.
 */
#define PMU_IRQSSET           0x10a000
#define PMU_IRQSCLR           0x10a004
#define PMU_IRQSTAT           0x10a008
#define PMU_IRQ_SWGEN0        0x40
#define PMU_IRQ_SWGEN1        0x80
#define PMU_MAILBOX0          0x10a040
#define PMU_MSGQ_HEAD         0x10a4c8
#define PMU_MSGQ_TAIL         0x10a4cc
#define PMU_QUEUE_HEAD(i)     (0x10a800 + (i) * 4)
#define PMU_QUEUE_TAIL(i)     (0x10a820 + (i) * 4)
#define PMU_RISCV_IRQMASK     0x10b528
#define PMU_RISCV_IRQDEST     0x10b52c
#define PMU_ARGS_MAGIC        0x4e56524d    /* "NVRM" */
#define PMU_ARGS_SURFACE_VA   0xa4
#define PMU_ARGS_INSTBLK      0xb4
#define PMU_CMD_QUEUES        2
#define PMU_QUEUE_ELEMENTS    16
#define PMU_CMDQ_OFF(i)       (0x200 + (i) * 0x8000)
#define PMU_CMDQ_ELEMENT      0x800
#define PMU_MSGQ_OFF          0x10200
#define PMU_MSGQ_ELEMENT      0x40
#define PMU_UNIT_INIT         0x01
#define PMU_UNIT_PG           0x03        /* power gating */
#define PMU_PG_RPC_DISALLOW   0x05
#define PMU_FLAGS_RPC_EVENT   0x08
#define PMU_DMEM_SW_OFF       0x4000      /* provisional */
#define PMU_DMEM_SW_SIZE      0x4000      /* provisional */

#define GSP_UNIT_REWIND       0x00
#define GSP_UNIT_INIT         0x02
#define GSP_UNIT_QUERY_NO_OF_DOMAINS 0x0b
#define GSP_UNIT_QUERY_ACTIVE_DOMAIN 0x0c
#define GSP_UNIT_SET_SYNCPOINTS 0x10
#define GPU_BAR2_BLOCK         0x001714
#define GSP_FLAGS_STATUS      0x01
#define PRISCV_CPUCTL         0x388
#define PRISCV_CPUCTL_START   0x1
#define PRISCV_CPUCTL_HALTED  0x10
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
/* The retail FECS firmware returns 0x200 + 0x1100 per GPC; one GPC here. */
#define FECS_REGLIST_IMAGE_SIZE  0x1300u
#define FECS_PREEMPT_IMAGE_SIZE  0x40000u

#define FUSE_PDI_LO           0x820344
#define FUSE_PDI_HI           0x820348
#define FUSE_PDI_STATUS       0x823000
#define FUSE_PDI_LOADED       (1u << 1)

static const uint32_t t239_gpu_falcons[] = {
    0x10a000,   /* PMU */
    0x110000,   /* GSP */
    0x409000,   /* FECS */
    0x41a000,   /* GPCCS, all GPCs */
    0x502000,   /* GPC0 GPCCS */
};
#define NUM_FALCONS           ARRAY_SIZE(t239_gpu_falcons)
#define FALCON_DMEM_SIZE      0x10000
#define FALCON_PORT_ADDR_MASK 0x00fffffcu
#define FALCON_PORT_AINCW     (1u << 24)
#define FALCON_PORT_AINCR     (1u << 25)

#define FB_MMU_CTRL           0x100c80
#define FB_MMU_INVALIDATE     0x100cbc
#define FB_MMU_INVALIDATE_TRIGGER (1u << 31)
#define GR_FE_PWR_MODE        0x404170
#define GR_FE_PWR_MODE_REQ    (1u << 4)
#define FB_MMU_CTRL_IDLE      0x00108000u   /* pri_fifo_space 16, pri_fifo_empty */

static const struct {
    uint32_t off;
    uint32_t val;
} t239_gpu_init[] = {
    { 0x022430, NUM_GPCS },     /* TOP num_gpcs */
    { 0x022434, NUM_TPC_PER_GPC }, /* TOP tpc_per_gpc */
    { 0x022438, 1 },            /* TOP num_fbps */
    { 0x022444, 2 },            /* TOP num_ces (LCE0, LCE1) */
    { 0x022454, NUM_LTCS },     /* TOP num_ltcs */
    { 0x022460, 3 },            /* TOP num_pes_per_gpc */
    { 0x022480, 2 },            /* TOP num_rop_per_gpc */
    /* GA10B's full ZCULL bank count. The driver rejects a partial count below
     * the number of TPCs. Use the same provisional geometry for GA10F. */
    { 0x502608, (NUM_ZCULL_BANKS << 16) | NUM_TPC_PER_GPC }, /* GPC0 fs_gpc */
    { 0x500c30, 0x03 },         /* GPC0 PES0: TPC 0-1 */
    { 0x500c34, 0x0c },         /* GPC0 PES1: TPC 2-3 */
    { 0x500c38, 0x30 },         /* GPC0 PES2: TPC 4-5 */
    /* GPC0 TPC0 SM_ARCH: SM version 31:20, SPA version 19:8, warp count 7:0.
     * nvgpu copies it into the GPU characteristics; NVN only has built-in
     * microcode for SM 8.8 (0x808) and fails device initialization on 0.
     * SPA 8.6 and 96 warps are the values retail consoles report [STOCK]. */
    { 0x504330, (0x808u << 20) | (0x806u << 8) | 96 },
    { 0x12006c, NUM_LTCS },     /* PRI ringmaster enum_ltc */
    { 0x120074, 1 },            /* PRI ringmaster enum_fbp */
    { 0x120078, NUM_GPCS },     /* PRI ringmaster enum_gpc */
    { 0x17e280, CTAG_LINE_BYTES_PER_SLICE },
    { 0x17e3f4, (NUM_SLICES_PER_LTC << 28) | GOBS_PER_CTAG_LINE_PER_SLICE },
    { 0x004c7c, 1 << 1 },       /* FB hshub_prg_config: 1 HSHUB */
    /* GSP falcon hwcfg: IMEM 8:0 and DMEM 17:9 in 256-byte blocks, 64 KiB
     * each (provisional). nvgpu refuses the scheduler image without IMEM. */
    { 0x110108, 0x100 | (0x100 << 9) },
    /* GSP falcon hwcfg1: one IMEM port (11:8), one DMEM port (15:12) and
     * the DMEM tag width (25:21), which places EMEM at 1 << (width + 8). */
    { 0x11012c, (1 << 8) | (1 << 12) | (GSP_DMEM_TAG_WIDTH << 21) },
    /* GSP hwcfg: EMEM size in 256-byte blocks. */
    { 0x110abc, GSP_EMEM_SIZE / 256 },
    /* fb_mmu_wpr1_addr_lo/hi (address >> 8): the protected range the
     * loader copies the falcon firmware to (provisional address). */
    { 0x1fa81c, 0xfe000000 >> 8 },
    { 0x1fa820, 0xfe200000 >> 8 },
    /* Retail fuses: privileged security on. nvgpu then has the ACR load the
     * falcon firmware. Its other path never releases the PMU image buffer, so
     * the GPU could not power on again after sleep. */
    { 0x820410, 1 },            /* fuse_opt_wpr_enabled */
    { 0x8205ec, 1 },            /* GCPLEX config: WPR enabled */
    { 0x820434, 1 },            /* fuse_opt_priv_sec_en */
    { 0x820af8, 1 },            /* fuse_pmu_dcs: RISC-V core selected */
    { 0x820b00, 1 },            /* fuse_pmu_nvriscv_bre_en */
    { 0x820afc, 1 },            /* fuse_gsp_dcs */
    { 0x820b14, 1 },            /* fuse_gsp_nvriscv_bre_en */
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
#define RL_DOORBELL_CONFIG    0x008   /* bits 31:16: runlist ID */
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

#define MAX_WRITE_LOGS        64
#define POLL_REPORT           50
#define MAX_POLL_LOGS         64

/* Doorbell: func usermode NOTIFY_CHANNEL_PENDING. */
#define USERMODE_DOORBELL     0xbb0090

#define GSP_UNIT_RUNLIST_UPDATE 0x11
#define GSP_RL_DOMAINS        8
#define GSP_RL_IDS            4
#define MAX_RUNLIST_ENTRIES   4096
#define MAX_SUBMIT_LOGS       64
#define MAX_MISS_LOGS         32
#define NUM_CHIDS             4096

/* A GPFIFO range to run on the worker thread. */
typedef struct T239GpuSubmit {
    TegraGpuChannelDesc desc;
    uint32_t get, put;
    uint64_t userd;
    QSIMPLEQ_ENTRY(T239GpuSubmit) next;
} T239GpuSubmit;

typedef struct T239Runlist {
    bool valid;
    uint64_t base;
    uint32_t entries;
    uint64_t seq;               /* update order, higher is newer */
} T239Runlist;

struct T239GpuState {
    SysBusDevice parent_obj;

    TegraGpuCore *core;
    QemuMutex queue_lock;
    QemuCond queue_cond;
    QemuCond idle_cond;         /* the queue is empty and the worker idle */
    /*
     * One submission runs at a time, on any of the workers. A worker whose
     * channel waits on a semaphore gives up its turn; another one, started
     * on demand, then runs the other channels. All under queue_lock.
     */
    bool worker_busy;           /* a submission is running */
    NotifierWithReturn migration_notifier;
    bool drain;                 /* waits return at once, to empty the queue */
    unsigned idle_workers;
    unsigned waiting_channels;
    unsigned wait_logs;
    DECLARE_BITMAP(ch_active, NUM_CHIDS); /* taken by a worker: running or waiting */
    QSIMPLEQ_HEAD(, T239GpuSubmit) queue;
    T239Runlist runlists[GSP_RL_DOMAINS][GSP_RL_IDS];
    uint64_t runlist_seq;
    /* Per channel: GPFIFOs queued but not yet run, and the GP_PUT queued. */
    uint32_t ch_pending[NUM_CHIDS];
    uint32_t ch_put[NUM_CHIDS];
    unsigned submit_logs;
    unsigned miss_logs;

    MemoryRegion iomem;
    uint32_t *regs;
    unsigned long *read_seen;
    unsigned write_logs;
    hwaddr poll_off;
    uint32_t poll_count;
    unsigned poll_logs;
    uint8_t *falcon_dmem[5];
    bool trace_regs;            /* log every access; qom-set trace-regs */
    uint8_t *gsp_emem;
    QEMUTimer *gsp_sync_timer;
    QEMUBH *gsp_sync_bh;
    Notifier gsp_sync_notifier;
    uint64_t gsp_sync_request;
    uint64_t gsp_sync_completion;
    uint64_t pmu_pdb;           /* PMU address space; 0: the PMU is not running */
    uint64_t pmu_surface;       /* its super surface, a GPU address there */
    uint32_t intr_leaf[FUNC_INTR_LEAVES];
    uint32_t intr_leaf_en[FUNC_INTR_LEAVES];
    uint32_t intr_top_en;
    qemu_irq irq[FUNC_INTR_SUBTREES];

    /* Migration buffers, only allocated between pre_save and post_save/load. */
    uint32_t regs_blob_len;
    uint8_t *regs_blob;
    uint32_t aux_blob_len;
    uint8_t *aux_blob;
    uint32_t core_blob_len;
    uint8_t *core_blob;
};

/*
 * Answer a method pushed to FECS. nvgpu (gm20b/ga10b gr_falcon) clears
 * mailbox 0, writes the method data and the method address, then waits on a
 * mailbox: a non-zero value for the DISCOVER methods (the size is returned
 * in mailbox 0), 1 in mailbox 0 for the reglist methods, bit 4 for
 * BIND_POINTER, bit 0 for WFI_GOLDEN_SAVE and PASS in mailbox 1 for
 * STOP/START_CTXSW, HALT_PIPELINE and the SMPC global mode.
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
    case 0x69: name = "start_smpc_global_mode"; *mb1 = FECS_MAILBOX_PASS; break;
    case 0x6a: name = "stop_smpc_global_mode"; *mb1 = FECS_MAILBOX_PASS; break;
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

/*
 * Falcon IMEM/DMEM data ports. Returns true when off is a data register of
 * a modelled falcon; *val is read or written and the matching control
 * register's address advances by 4 when auto-increment is set.
 */
static bool falcon_port_access(T239GpuState *s, hwaddr off, uint32_t *val, bool write)
{
    for (unsigned f = 0; f < NUM_FALCONS; f++) {
        hwaddr base = t239_gpu_falcons[f];
        hwaddr rel = off - base;
        hwaddr ctrl;
        bool dmem;

        if (off < base || rel >= 0x1000) {
            continue;
        }
        if (rel >= 0x184 && rel < 0x1c0 && ((rel - 0x184) % 16) == 0) {
            dmem = false;
        } else if (rel >= 0x1c4 && rel < 0x200 && ((rel - 0x1c4) % 8) == 0) {
            dmem = true;
        } else {
            return false;
        }
        ctrl = off - 4;

        uint32_t c = s->regs[ctrl / 4];
        uint32_t addr = c & FALCON_PORT_ADDR_MASK;

        if (dmem && addr + 4 <= FALCON_DMEM_SIZE) {
            if (write) {
                stl_le_p(s->falcon_dmem[f] + addr, *val);
            } else {
                *val = ldl_le_p(s->falcon_dmem[f] + addr);
            }
        } else if (!write) {
            *val = 0;
        }
        if (c & (write ? FALCON_PORT_AINCW : FALCON_PORT_AINCR)) {
            s->regs[ctrl / 4] = (c & ~FALCON_PORT_ADDR_MASK) |
                                ((addr + 4) & FALCON_PORT_ADDR_MASK);
        }
        return true;
    }
    return false;
}

/* Live unit sources: each returns whether the unit asserts its vector. */
static bool gsp_intr_asserted(T239GpuState *s)
{
    return (s->regs[0x110008 / 4] & s->regs[0x111528 / 4] & s->regs[0x11152c / 4]) != 0;
}

static bool pmu_intr_asserted(T239GpuState *s)
{
    return (s->regs[PMU_IRQSTAT / 4] & s->regs[PMU_RISCV_IRQMASK / 4] &
            s->regs[PMU_RISCV_IRQDEST / 4]) != 0;
}

static void intr_sample_sources(T239GpuState *s)
{
    if (pmu_intr_asserted(s)) {
        s->intr_leaf[PMU_INTR_VECTOR / 32] |= 1u << (PMU_INTR_VECTOR % 32);
    }
    if (gsp_intr_asserted(s)) {
        s->intr_leaf[GSP_INTR_VECTOR / 32] |= 1u << (GSP_INTR_VECTOR % 32);
    }
}

static uint32_t intr_top(T239GpuState *s)
{
    uint32_t top = 0;

    for (unsigned t = 0; t < FUNC_INTR_SUBTREES; t++) {
        if ((s->intr_leaf[2 * t] & s->intr_leaf_en[2 * t]) ||
            (s->intr_leaf[2 * t + 1] & s->intr_leaf_en[2 * t + 1])) {
            top |= 1u << t;
        }
    }
    return top;
}

static void intr_update(T239GpuState *s)
{
    uint32_t top;

    intr_sample_sources(s);
    top = intr_top(s) & s->intr_top_en;
    for (unsigned t = 0; t < FUNC_INTR_SUBTREES; t++) {
        qemu_set_irq(s->irq[t], (top >> t) & 1);
    }
}

/* Interrupt tree registers. Returns true when off is one of them. */
static bool intr_access(T239GpuState *s, hwaddr off, uint32_t *val, bool write)
{
    unsigned i;

    if (off >= FUNC_INTR_LEAF && off < FUNC_INTR_LEAF + 4 * FUNC_INTR_LEAVES) {
        i = (off - FUNC_INTR_LEAF) / 4;
        if (write) {
            s->intr_leaf[i] &= ~*val;
        } else {
            intr_sample_sources(s);
            *val = s->intr_leaf[i];
        }
    } else if (off >= FUNC_INTR_LEAF_EN_SET && off < FUNC_INTR_LEAF_EN_SET + 4 * FUNC_INTR_LEAVES) {
        i = (off - FUNC_INTR_LEAF_EN_SET) / 4;
        if (write) {
            s->intr_leaf_en[i] |= *val;
        } else {
            *val = s->intr_leaf_en[i];
        }
    } else if (off >= FUNC_INTR_LEAF_EN_CLR && off < FUNC_INTR_LEAF_EN_CLR + 4 * FUNC_INTR_LEAVES) {
        i = (off - FUNC_INTR_LEAF_EN_CLR) / 4;
        if (write) {
            s->intr_leaf_en[i] &= ~*val;
        } else {
            *val = s->intr_leaf_en[i];
        }
    } else if (off == FUNC_INTR_TOP) {
        if (!write) {
            intr_sample_sources(s);
            *val = intr_top(s);
        }
    } else if (off == FUNC_INTR_TOP_EN_SET) {
        if (write) {
            s->intr_top_en |= *val;
        } else {
            *val = s->intr_top_en;
        }
    } else if (off == FUNC_INTR_TOP_EN_CLR) {
        if (write) {
            s->intr_top_en &= ~*val;
        } else {
            *val = s->intr_top_en;
        }
    } else {
        return false;
    }
    if (write) {
        intr_update(s);
    }
    return true;
}

/* GSP EMEM through EMEMC/EMEMD (port i at 0x110ac0 + 8 * i). */
static bool gsp_emem_port_access(T239GpuState *s, hwaddr off, uint32_t *val, bool write)
{
    hwaddr rel = off - (GSP_EMEMC0 + 4);
    hwaddr ctrl;
    uint32_t c, addr;

    if (off < GSP_EMEMC0 + 4 || rel >= GSP_EMEM_PORTS * 8 || (rel % 8) != 0) {
        return false;
    }
    ctrl = off - 4;
    c = s->regs[ctrl / 4];
    addr = c & GSP_EMEM_ADDR_MASK;
    if (addr + 4 <= GSP_EMEM_SIZE) {
        if (write) {
            stl_le_p(s->gsp_emem + addr, *val);
        } else {
            *val = ldl_le_p(s->gsp_emem + addr);
        }
    } else if (!write) {
        *val = 0;
    }
    if (c & (write ? FALCON_PORT_AINCW : FALCON_PORT_AINCR)) {
        s->regs[ctrl / 4] = (c & ~GSP_EMEM_ADDR_MASK) | ((addr + 4) & GSP_EMEM_ADDR_MASK);
    }
    return true;
}

static void gsp_raise(T239GpuState *s, uint32_t bits)
{
    s->regs[GSP_IRQSTAT / 4] |= bits;
}

/* Appends a message to the message queue, rewinding when it would not fit. */
static void gsp_post_msg(T239GpuState *s, const uint8_t *msg, uint32_t size)
{
    uint32_t head = s->regs[GSP_MSGQ_HEAD / 4] - GSP_EMEM_START;
    uint32_t aligned = ROUND_UP(size, 4);

    if (head < GSP_MSGQ_OFF || head > GSP_MSGQ_OFF + GSP_MSGQ_SIZE) {
        head = GSP_MSGQ_OFF;
    }
    if (head + aligned + 4 > GSP_MSGQ_OFF + GSP_MSGQ_SIZE) {
        uint8_t rewind[4] = { GSP_UNIT_REWIND, 4, 0, 0 };

        memcpy(s->gsp_emem + head, rewind, sizeof(rewind));
        head = GSP_MSGQ_OFF;
    }
    memcpy(s->gsp_emem + head, msg, size);
    head += aligned;
    s->regs[GSP_MSGQ_HEAD / 4] = GSP_EMEM_START + head;
    gsp_raise(s, GSP_IRQ_SWGEN0);
}

/* What the scheduler firmware does once started: announce its queues. */
static void gsp_sched_start(T239GpuState *s)
{
    uint8_t msg[24] = { 0 };

    memset(s->gsp_emem, 0, GSP_EMEM_SIZE);
    s->regs[GSP_QUEUE_HEAD0 / 4] = GSP_EMEM_START + GSP_CMDQ_OFF;
    s->regs[GSP_QUEUE_TAIL0 / 4] = GSP_EMEM_START + GSP_CMDQ_OFF;
    s->regs[GSP_MSGQ_HEAD / 4] = GSP_EMEM_START + GSP_MSGQ_OFF;
    s->regs[GSP_MSGQ_TAIL / 4] = GSP_EMEM_START + GSP_MSGQ_OFF;
    /* The firmware routes its software interrupts to the host. */
    s->regs[GSP_RISCV_IRQMASK / 4] = GSP_IRQ_SWGEN0 | GSP_IRQ_SWGEN1;
    s->regs[GSP_RISCV_IRQDEST / 4] = GSP_IRQ_SWGEN0 | GSP_IRQ_SWGEN1;

    msg[0] = GSP_UNIT_INIT;
    msg[1] = sizeof(msg);
    msg[4] = 0;                 /* msg_type: GSP_INIT */
    msg[5] = 2;                 /* num_queues */
    /* q_info[0]: command queue, physical 0, logical 0 */
    stl_le_p(msg + 8, GSP_EMEM_START + GSP_CMDQ_OFF);
    stw_le_p(msg + 12, GSP_CMDQ_SIZE);
    msg[14] = 0;
    msg[15] = 0;
    /* q_info[1]: message queue, logical 1 */
    stl_le_p(msg + 16, GSP_EMEM_START + GSP_MSGQ_OFF);
    stw_le_p(msg + 20, GSP_MSGQ_SIZE);
    msg[22] = 0;
    msg[23] = 1;
    gsp_post_msg(s, msg, sizeof(msg));
    qemu_log_mask(LOG_UNIMP, "t239-gpu: GSP scheduler init message posted\n");
}

static void gsp_record_runlist(T239GpuState *s, const uint8_t *cmd);
static void gsp_set_syncpoints(T239GpuState *s, const uint8_t *cmd);

/* Commands written up to the new head of command queue 0 are acknowledged. */
static void gsp_sched_doorbell(T239GpuState *s)
{
    uint32_t head = s->regs[GSP_QUEUE_HEAD0 / 4] - GSP_EMEM_START;
    uint32_t tail = s->regs[GSP_QUEUE_TAIL0 / 4] - GSP_EMEM_START;
    unsigned guard = 0;

    while (tail != head && guard++ < 256) {
        uint8_t hdr[4];
        uint8_t reply[12] = { 0 };
        uint32_t reply_size = 4;

        if (tail + 4 > GSP_EMEM_SIZE) {
            break;
        }
        memcpy(hdr, s->gsp_emem + tail, 4);
        if (hdr[0] == GSP_UNIT_REWIND) {
            tail = GSP_CMDQ_OFF;
            continue;
        }
        qemu_log_mask(LOG_UNIMP, "t239-gpu: GSP command unit 0x%02x size %u seq %u\n",
                      hdr[0], hdr[1], hdr[3]);
        if (getenv("T239_TRACE_GSP")) {
            for (uint32_t i = 4; i < hdr[1] && tail + i + 4 <= GSP_EMEM_SIZE; i += 16) {
                char line[80];
                int n = 0;

                for (uint32_t j = i; j < i + 16 && j < hdr[1]; j += 4) {
                    n += snprintf(line + n, sizeof(line) - n, " %08x",
                                  ldl_le_p(s->gsp_emem + tail + j));
                }
                qemu_log_mask(LOG_UNIMP, "t239-gpu:   +%03x%s\n", i, line);
            }
        }
        if (hdr[0] == GSP_UNIT_RUNLIST_UPDATE && hdr[1] >= 0x20 &&
            tail + hdr[1] <= GSP_EMEM_SIZE) {
            gsp_record_runlist(s, s->gsp_emem + tail);
        } else if (hdr[0] == GSP_UNIT_SET_SYNCPOINTS && hdr[1] == 0x24 &&
                   tail + hdr[1] <= GSP_EMEM_SIZE) {
            gsp_set_syncpoints(s, s->gsp_emem + tail);
        }
        reply[0] = hdr[0];
        reply[2] = GSP_FLAGS_STATUS;
        reply[3] = hdr[3];
        if (hdr[0] == GSP_UNIT_QUERY_NO_OF_DOMAINS) {
            stl_le_p(reply + 8, 1);
            reply_size = 12;
        } else if (hdr[0] == GSP_UNIT_QUERY_ACTIVE_DOMAIN) {
            stl_le_p(reply + 8, 0);
            reply_size = 12;
        }
        reply[1] = reply_size;
        gsp_post_msg(s, reply, reply_size);
        tail += ROUND_UP(MAX(hdr[1], 4), 4);
    }
    s->regs[GSP_QUEUE_TAIL0 / 4] = GSP_EMEM_START + tail;
}

/* GPU memory access: no SMMU, every address is a guest physical address. */
static bool t239_host_is_ram(uint64_t addr, uint64_t len, bool is_write)
{
    RCU_READ_LOCK_GUARD();
    while (len) {
        hwaddr xlat, plen = len;
        MemoryRegion *mr = address_space_translate(&address_space_memory, addr, &xlat,
                                                   &plen, is_write, MEMTXATTRS_UNSPECIFIED);

        if (!memory_region_is_ram(mr) || plen == 0) {
            return false;
        }
        addr += plen;
        len -= plen;
    }
    return true;
}

/* GPU access to the host1x syncpoint shim (MMIO): semaphore releases and acquires. */
static bool t239_host_is_shim(uint64_t addr, uint64_t len)
{
    return addr >= T239_HOST1X_SHIM_BASE &&
           addr + len <= T239_HOST1X_SHIM_BASE + T239_HOST1X_SHIM_SIZE;
}

static bool t239_host_mmio_access(uint64_t addr, void *buf, uint64_t len, bool is_write)
{
    bool locked = bql_locked();
    MemTxResult r;

    if (!locked) {
        bql_lock();
    }
    r = address_space_rw(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED, buf, len, is_write);
    if (!locked) {
        bql_unlock();
    }
    return r == MEMTX_OK;
}

static bool t239_host_phys_read(void *opaque, uint64_t addr, void *buf, uint64_t len)
{
    uint8_t *out = buf;

    if (t239_host_is_shim(addr, len)) {
        return t239_host_mmio_access(addr, buf, len, false);
    }

    RCU_READ_LOCK_GUARD();
    while (len) {
        hwaddr xlat, plen = len;
        MemoryRegion *mr = address_space_translate(&address_space_memory, addr, &xlat,
                                                   &plen, false, MEMTXATTRS_UNSPECIFIED);

        if (!memory_region_is_ram(mr) || plen == 0) {
            return false;
        }
        memcpy(out, (uint8_t *)memory_region_get_ram_ptr(mr) + xlat, plen);
        addr += plen;
        out += plen;
        len -= plen;
    }
    return true;
}

static bool t239_host_phys_write(void *opaque, uint64_t addr, const void *buf, uint64_t len)
{
    if (t239_host_is_shim(addr, len)) {
        return t239_host_mmio_access(addr, (void *)buf, len, true);
    }
    if (tegra_write_dram(&address_space_memory, addr, buf, len)) {
        return true;
    }
    /* Through the memory API, which marks the pages dirty and drops stale TBs. */
    return t239_host_is_ram(addr, len, true) &&
           address_space_write(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED,
                               buf, len) == MEMTX_OK;
}

static void *t239_host_phys_ram_ptr(void *opaque, uint64_t addr, uint64_t len, bool is_write)
{
    hwaddr xlat, plen = len;

    RCU_READ_LOCK_GUARD();
    MemoryRegion *mr = address_space_translate(&address_space_memory, addr, &xlat, &plen,
                                               is_write, MEMTXATTRS_UNSPECIFIED);
    if (!memory_region_is_ram(mr) || plen < len) {
        return NULL;
    }
    if (is_write) {
        memory_region_set_dirty(mr, xlat, len);
    }
    return (uint8_t *)memory_region_get_ram_ptr(mr) + xlat;
}

static uint64_t t239_host_write_seq(void *opaque, uint64_t addr, uint64_t len)
{
    return tegra_write_seq(&address_space_memory, addr, len);
}

/* Counts invalidates by the guest; the core's copies of translations go stale with each. */
static uint64_t tlb_invalidates;

static uint64_t t239_host_time_ns(void *opaque)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static uint64_t t239_host_tlb_invalidates(void *opaque)
{
    return qatomic_read(&tlb_invalidates);
}

static void t239_host_syncpt_incr(void *opaque, uint32_t id)
{
    qemu_log_mask(LOG_UNIMP, "t239-gpu: syncpoint %u increment (not modelled)\n", id);
}

static void t239_host_log(void *opaque, const char *msg)
{
    qemu_log("%s\n", msg);
}

static uint32_t t239_rd32(uint64_t addr)
{
    uint32_t v = 0;

    t239_host_phys_read(NULL, addr, &v, sizeof(v));
    return le32_to_cpu(v);
}

/*
 * The scheduling firmware consumes the request timeline and releases its
 * completion timeline after scheduling work for the new request. The
 * T239 driver registers these as read-only and writable BAR2 aliases of
 * host1x counters in its 36-byte GSP command.
 */
static bool gsp_syncpoint_address(T239GpuState *s, uint64_t pdb, uint64_t va,
                                 bool write, uint64_t *pa)
{
    return s->core && va && tegra_gpu_core_translate_ga10b(s->core, pdb, va, write, pa) &&
           *pa >= T239_HOST1X_SHIM_BASE &&
           *pa < T239_HOST1X_SHIM_BASE +
                 (uint64_t)T239_HOST1X_NUM_SYNCPTS * T239_HOST1X_SHIM_STRIDE &&
           (*pa - T239_HOST1X_SHIM_BASE) % T239_HOST1X_SHIM_STRIDE == 0;
}

/* The oldest submission of a channel that no worker holds. Under queue_lock. */
static T239GpuSubmit *gpu_next_submit(T239GpuState *s)
{
    T239GpuSubmit *submit;

    QSIMPLEQ_FOREACH(submit, &s->queue, next) {
        if (!test_bit(submit->desc.id, s->ch_active)) {
            return submit;
        }
    }
    return NULL;
}

static void gsp_syncpoint_tick(void *opaque)
{
    T239GpuState *s = opaque;
    uint32_t request, completion;

    if (!s->gsp_sync_request || !s->gsp_sync_completion) {
        return;
    }
    timer_mod(s->gsp_sync_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + SCALE_MS);

    request = t239_rd32(s->gsp_sync_request);
    completion = t239_rd32(s->gsp_sync_completion);
    int32_t pending = (int32_t)(request - completion);

    /* Each shim release advances the destination by one. Bound the work
     * per tick even if the guest advances its request by a large amount. */
    for (int32_t i = 0; i < MIN(pending, 64); i++) {
        uint32_t payload = cpu_to_le32(completion + i + 1);
        t239_host_phys_write(s, s->gsp_sync_completion, &payload, sizeof(payload));
    }
}

/* The guest waits for the answer in each frame, so do not wait for the timer. */
static void gsp_syncpoint_set(Notifier *notifier, void *data)
{
    T239GpuState *s = container_of(notifier, T239GpuState, gsp_sync_notifier);
    uint64_t pa = T239_HOST1X_SHIM_BASE +
                  (uint64_t)*(unsigned *)data * T239_HOST1X_SHIM_STRIDE;

    if (pa == s->gsp_sync_request) {
        qemu_bh_schedule(s->gsp_sync_bh);
    }
}

static void gsp_set_syncpoints(T239GpuState *s, const uint8_t *cmd)
{
    uint64_t inst = (uint64_t)(s->regs[GPU_BAR2_BLOCK / 4] & 0x0fffffff) << 12;
    uint64_t pdb = (t239_rd32(inst + 0x200) & 0xfffff000u) |
                   ((uint64_t)t239_rd32(inst + 0x204) << 32);
    uint64_t request_va = ldq_le_p(cmd + 0x0c);
    uint64_t completion_va = ldq_le_p(cmd + 0x1c);
    uint64_t request, completion;

    timer_del(s->gsp_sync_timer);
    s->gsp_sync_request = s->gsp_sync_completion = 0;
    if (!request_va || !completion_va) {
        return;
    }
    if (!pdb ||
        !gsp_syncpoint_address(s, pdb, request_va, false, &request) ||
        !gsp_syncpoint_address(s, pdb, completion_va, true, &completion) ||
        request == completion) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "t239-gpu: invalid GSP syncpoint mapping 0x%" PRIx64
                      " -> 0x%" PRIx64 "\n", request_va, completion_va);
        return;
    }

    s->gsp_sync_request = request;
    s->gsp_sync_completion = completion;
    qemu_log_mask(LOG_UNIMP,
                  "t239-gpu: GSP syncpoint pair 0x%" PRIx64 " -> 0x%" PRIx64 "\n",
                  request, completion);
    timer_mod(s->gsp_sync_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + SCALE_MS);
}

static bool pmu_surface_access(T239GpuState *s, uint32_t off, void *buf, uint32_t len, bool write)
{
    uint64_t pa;

    /* No queue element crosses a page. */
    return s->core && s->pmu_pdb &&
           tegra_gpu_core_translate_ga10b(s->core, s->pmu_pdb, s->pmu_surface + off, write, &pa) &&
           (write ? t239_host_phys_write(s, pa, buf, len) : t239_host_phys_read(s, pa, buf, len));
}

/* Appends a message, whose header gives its size, to the message queue. */
static bool pmu_post_msg(T239GpuState *s, const uint8_t *msg)
{
    uint32_t head = s->regs[PMU_MSGQ_HEAD / 4] % PMU_QUEUE_ELEMENTS;
    uint8_t element[PMU_MSGQ_ELEMENT] = { 0 };

    assert(msg[1] <= sizeof(element) - 4);
    memcpy(element + 4, msg, msg[1]);
    if (!pmu_surface_access(s, PMU_MSGQ_OFF + head * PMU_MSGQ_ELEMENT, element,
                            sizeof(element), true)) {
        qemu_log_mask(LOG_GUEST_ERROR, "t239-gpu: PMU message queue is not mapped\n");
        return false;
    }
    s->regs[PMU_MSGQ_HEAD / 4] = (head + 1) % PMU_QUEUE_ELEMENTS;
    s->regs[PMU_IRQSTAT / 4] |= PMU_IRQ_SWGEN0;
    return true;
}

/* What the PMU firmware does once started: announce its queues. */
static void pmu_start(T239GpuState *s)
{
    uint64_t args = s->regs[PMU_MAILBOX0 / 4];
    uint32_t instblk = t239_rd32(args + PMU_ARGS_INSTBLK);
    uint64_t inst = (uint64_t)(instblk & 0x0fffffff) << 12;
    uint8_t msg[36] = { 0 };

    s->pmu_pdb = 0;
    if (t239_rd32(args) != PMU_ARGS_MAGIC || !inst) {
        qemu_log_mask(LOG_GUEST_ERROR, "t239-gpu: no PMU arguments at 0x%" PRIx64 "\n", args);
        return;
    }
    s->pmu_surface = t239_rd32(args + PMU_ARGS_SURFACE_VA) |
                     ((uint64_t)t239_rd32(args + PMU_ARGS_SURFACE_VA + 4) << 32);
    s->pmu_pdb = (t239_rd32(inst + 0x200) & 0xfffff000u) |
                 ((uint64_t)t239_rd32(inst + 0x204) << 32);

    s->regs[PMU_MSGQ_HEAD / 4] = s->regs[PMU_MSGQ_TAIL / 4] = 0;
    for (unsigned i = 0; i < PMU_CMD_QUEUES; i++) {
        s->regs[PMU_QUEUE_HEAD(i) / 4] = s->regs[PMU_QUEUE_TAIL(i) / 4] = 0;
    }
    /* The firmware routes its software interrupts to the host. */
    s->regs[PMU_IRQSTAT / 4] = 0;
    s->regs[PMU_RISCV_IRQMASK / 4] = PMU_IRQ_SWGEN0 | PMU_IRQ_SWGEN1;
    s->regs[PMU_RISCV_IRQDEST / 4] = PMU_IRQ_SWGEN0 | PMU_IRQ_SWGEN1;

    msg[0] = PMU_UNIT_INIT;
    msg[1] = sizeof(msg);
    /* Queue registers of the high and low priority and the message queue. */
    msg[4 + 13] = 0;
    msg[4 + 14] = 1;
    msg[4 + 16] = 4;
    /* The DMEM area the driver allocates from; nothing here uses it. */
    stw_le_p(msg + 4 + 28, PMU_DMEM_SW_OFF);
    stw_le_p(msg + 4 + 30, PMU_DMEM_SW_SIZE);
    if (pmu_post_msg(s, msg)) {
        qemu_log_mask(LOG_UNIMP, "t239-gpu: PMU init message posted, super surface 0x%" PRIx64 "\n",
                      s->pmu_surface);
    }
}

/*
 * Acknowledges the commands between the tail and the head of each queue. They
 * are RPCs whose parameters, results included, sit in the queue element after
 * the command. The driver zeroes them, so untouched ones report success.
 */
static void pmu_run_queues(T239GpuState *s)
{
    if (!s->pmu_pdb) {
        return;
    }
    for (unsigned i = 0; i < PMU_CMD_QUEUES; i++) {
        uint32_t head = s->regs[PMU_QUEUE_HEAD(i) / 4] % PMU_QUEUE_ELEMENTS;
        uint32_t tail = s->regs[PMU_QUEUE_TAIL(i) / 4] % PMU_QUEUE_ELEMENTS;

        while (tail != head) {
            /* element header (8), command header {unit, size, flags, sequence}, command */
            /* and, for an RPC, its {unit, function, ...} header (12) and parameters */
            uint8_t element[64], reply[12] = { 0 };

            /* A command holds until the driver has made room for its two messages. */
            if ((s->regs[PMU_MSGQ_TAIL / 4] - s->regs[PMU_MSGQ_HEAD / 4] - 1) %
                    PMU_QUEUE_ELEMENTS < 2) {
                break;
            }
            if (!pmu_surface_access(s, PMU_CMDQ_OFF(i) + tail * PMU_CMDQ_ELEMENT, element,
                                    sizeof(element), false)) {
                break;
            }
            if (getenv("T239_TRACE_PMU")) {
                qemu_log_mask(LOG_UNIMP, "t239-gpu: PMU queue %u element %u:", i, tail);
                for (unsigned j = 0; j < sizeof(element); j += 4) {
                    qemu_log_mask(LOG_UNIMP, " %08x", (uint32_t)ldl_le_p(element + j));
                }
                qemu_log_mask(LOG_UNIMP, "\n");
            }
            memcpy(reply, element + 8, sizeof(reply));
            reply[1] = sizeof(reply);
            reply[2] = 0;
            if (!pmu_post_msg(s, reply)) {
                break;
            }
            if (element[20] == PMU_UNIT_PG && element[21] == PMU_PG_RPC_DISALLOW) {
                /* The engine is out of power gating: ASYNC_CMD_RESP, DISALLOW_ACK. */
                uint8_t event[20] = { PMU_UNIT_PG, sizeof(event), PMU_FLAGS_RPC_EVENT };

                event[16] = element[32];
                pmu_post_msg(s, event);
            }
            tail = (tail + 1) % PMU_QUEUE_ELEMENTS;
        }
        s->regs[PMU_QUEUE_TAIL(i) / 4] = tail;
    }
}

/* A paused VM is inspected (gdb, memory dumps): show what the GPU rendered. */
/* Finish the work in flight, for a snapshot. */
static void gpu_drain(T239GpuState *s)
{
    /* The VM is stopped, so no doorbell adds work: let the worker finish. */
    qemu_mutex_lock(&s->queue_lock);
    if (!QSIMPLEQ_EMPTY(&s->queue) || s->worker_busy || s->waiting_channels) {
        /* The worker may need the BQL (MMIO accesses). */
        bool had_bql = bql_locked();

        if (had_bql) {
            bql_unlock();
        }
        /* A stopped CPU releases nothing: waiting channels go on. */
        s->drain = true;
        while (!QSIMPLEQ_EMPTY(&s->queue) || s->worker_busy || s->waiting_channels) {
            qemu_cond_wait(&s->idle_cond, &s->queue_lock);
        }
        s->drain = false;
        qemu_mutex_unlock(&s->queue_lock);
        if (had_bql) {
            bql_lock();
        }
    } else {
        qemu_mutex_unlock(&s->queue_lock);
    }
}

static void t239_gpu_vm_state_changed(void *opaque, bool running, RunState state)
{
    if (!running) {
        if (state == RUN_STATE_FINISH_MIGRATE || state == RUN_STATE_SAVE_VM) {
            /* Before RAM is saved for the last time, which pre_save is not. */
            gpu_drain(opaque);
        }
        tegra_gpu_flush_all();
    }
}

/* The same for a VM that was already stopped. */
static int t239_gpu_migration_event(NotifierWithReturn *notifier, MigrationEvent *event,
                                    Error **errp)
{
    T239GpuState *s = container_of(notifier, T239GpuState, migration_notifier);

    if (event->type == MIG_EVENT_PRECOPY_SETUP && !runstate_is_running()) {
        gpu_drain(s);
        tegra_gpu_flush_all();
    }
    return 0;
}

static void *t239_gpu_worker(void *opaque);

static void gpu_start_worker(T239GpuState *s)
{
    QemuThread thread;

    s->idle_workers++;          /* until it takes its first submission */
    qemu_thread_create(&thread, "t239-gpu", t239_gpu_worker, s, QEMU_THREAD_DETACHED);
}

/* The core's wait callback, on the worker that runs channel @id. */
static bool t239_host_wait(void *opaque, uint32_t id, bool (*ready)(void *), void *arg)
{
    T239GpuState *s = opaque;
    /* Guest time, so that a paused VM does not expire waits. */
    int64_t deadline = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 2 * NANOSECONDS_PER_SECOND;
    bool ok = false;

    qemu_mutex_lock(&s->queue_lock);
    s->waiting_channels++;
    for (;;) {
        s->worker_busy = false;
        qemu_cond_broadcast(&s->idle_cond);
        if (gpu_next_submit(s)) {
            if (!s->idle_workers) {
                gpu_start_worker(s);
            }
            qemu_cond_broadcast(&s->queue_cond);
        }
        /* The guest's CPUs release semaphores too, which nothing signals. */
        do {
            qemu_cond_timedwait(&s->idle_cond, &s->queue_lock, 1);
        } while (s->worker_busy);
        s->worker_busy = true;
        qemu_mutex_unlock(&s->queue_lock);

        ok = ready(arg);
        qemu_mutex_lock(&s->queue_lock);
        if (ok || s->drain) {
            break;
        }
        if (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) > deadline) {
            if (s->wait_logs < MAX_MISS_LOGS) {
                s->wait_logs++;
                qemu_log_mask(LOG_UNIMP, "t239-gpu: ch%u waited 2 s for a semaphore\n", id);
            }
            break;
        }
    }
    s->waiting_channels--;
    qemu_mutex_unlock(&s->queue_lock);
    return ok;
}

static void *t239_gpu_worker(void *opaque)
{
    T239GpuState *s = opaque;

    rcu_register_thread();
    qemu_mutex_lock(&s->queue_lock);
    for (;;) {
        T239GpuSubmit *submit;
        uint32_t chid;
        uint32_t put_le;

        while (s->worker_busy || !(submit = gpu_next_submit(s))) {
            qemu_cond_wait(&s->queue_cond, &s->queue_lock);
        }
        QSIMPLEQ_REMOVE(&s->queue, submit, T239GpuSubmit, next);
        chid = submit->desc.id;
        set_bit(chid, s->ch_active);
        s->idle_workers--;
        s->worker_busy = true;
        qemu_mutex_unlock(&s->queue_lock);

        int64_t begin = t239_perf_begin();

        tegra_gpu_core_submit(s->core, &submit->desc, submit->get, submit->put);
        t239_perf_end(T239_PERF_SUBMIT, begin);
        /* USERD GP_GET is what nvgpu and NVN read back. */
        put_le = cpu_to_le32(submit->put);
        t239_host_phys_write(NULL, submit->userd + 0x88, &put_le, sizeof(put_le));
        qatomic_dec(&s->ch_pending[chid]);
        g_free(submit);

        qemu_mutex_lock(&s->queue_lock);
        s->worker_busy = false;
        s->idle_workers++;
        clear_bit(chid, s->ch_active);
        /* Waiting channels look again, and other workers may take over. */
        qemu_cond_broadcast(&s->idle_cond);
        qemu_cond_broadcast(&s->queue_cond);
    }
    return NULL;
}

/* Runlist update (GSP unit 0x11): remember the latest runlist per domain. */
static void gsp_record_runlist(T239GpuState *s, const uint8_t *cmd)
{
    uint32_t domain = ldl_le_p(cmd + 0x08);
    uint32_t rl_id = ldl_le_p(cmd + 0x0c);
    uint32_t num = ldl_le_p(cmd + 0x10);
    uint64_t base = (uint32_t)ldl_le_p(cmd + 0x18) | ((uint64_t)ldl_le_p(cmd + 0x1c) << 32);
    T239Runlist *rl;

    if (domain >= GSP_RL_DOMAINS || rl_id >= GSP_RL_IDS) {
        qemu_log_mask(LOG_UNIMP, "t239-gpu: runlist update domain %u id %u out of range\n",
                      domain, rl_id);
        return;
    }
    rl = &s->runlists[domain][rl_id];
    rl->valid = true;
    rl->base = base;
    rl->entries = num;
    rl->seq = ++s->runlist_seq;
    qemu_log_mask(LOG_UNIMP, "t239-gpu: runlist domain %u id %u: %u entries at 0x%" PRIx64 "\n",
                  domain, rl_id, num, base);
}

/*
 * Find channel @chid in the recorded runlists, newest update first. Returns
 * its USERD and instance block addresses.
 */
static bool t239_find_channel(T239GpuState *s, uint32_t chid, uint64_t *userd, uint64_t *inst)
{
    T239Runlist *order[GSP_RL_DOMAINS * GSP_RL_IDS];
    unsigned n = 0;

    for (unsigned d = 0; d < GSP_RL_DOMAINS; d++) {
        for (unsigned r = 0; r < GSP_RL_IDS; r++) {
            if (s->runlists[d][r].valid) {
                unsigned i = n++;

                while (i > 0 && order[i - 1]->seq < s->runlists[d][r].seq) {
                    order[i] = order[i - 1];
                    i--;
                }
                order[i] = &s->runlists[d][r];
            }
        }
    }
    for (unsigned k = 0; k < n; k++) {
        uint32_t entries = MIN(order[k]->entries, MAX_RUNLIST_ENTRIES);

        for (uint32_t e = 0; e < entries; e++) {
            uint64_t a = order[k]->base + (uint64_t)e * 16;
            uint32_t w[4];

            for (unsigned i = 0; i < 4; i++) {
                w[i] = t239_rd32(a + i * 4);
            }
            if ((w[0] & 1) || (w[2] & 0xfff) != chid) {
                continue;
            }
            *userd = (w[0] & ~0xffu) | ((uint64_t)w[1] << 32);
            *inst = (w[2] & 0xfffff000u) | ((uint64_t)w[3] << 32);
            return true;
        }
    }
    return false;
}

/* NOTIFY_CHANNEL_PENDING: run the GPFIFO entries the channel has queued. */
static void t239_channel_doorbell(T239GpuState *s, uint32_t value)
{
    uint32_t chid = value & 0xfff;
    uint64_t userd, inst;
    TegraGpuChannelDesc desc = { 0 };
    uint32_t get, put, entries_log2, w18, w19, pdb_lo, pdb_hi;
    T239GpuSubmit *submit;

    if (!s->core) {
        return;
    }
    if (!t239_find_channel(s, chid, &userd, &inst)) {
        if (s->miss_logs < MAX_MISS_LOGS) {
            s->miss_logs++;
            qemu_log_mask(LOG_UNIMP, "t239-gpu: doorbell 0x%08x: channel %u not in any runlist\n",
                          value, chid);
        }
        return;
    }
    w18 = t239_rd32(inst + 0x48);
    w19 = t239_rd32(inst + 0x4c);
    pdb_lo = t239_rd32(inst + 0x200);
    pdb_hi = t239_rd32(inst + 0x204);
    entries_log2 = (w19 >> 16) & 0x1f;

    desc.id = chid;
    desc.gpfifo_base = (w18 & ~7u) | ((uint64_t)(w19 & 0xff) << 32);
    desc.gpfifo_entries = 1u << entries_log2;
    desc.pdb = (pdb_lo & 0xfffff000u) | ((uint64_t)pdb_hi << 32);
    desc.big_page_64k = true;
    desc.arch = TEGRA_GPU_ARCH_GA10B;
    if (!(pdb_lo & (1u << 10))) {
        qemu_log_mask(LOG_UNIMP, "t239-gpu: ch%u PDB 0x%08x is not ver2 format\n", chid, pdb_lo);
    }

    put = t239_rd32(userd + 0x8c);
    if (qatomic_read(&s->ch_pending[chid])) {
        get = s->ch_put[chid];
    } else {
        get = t239_rd32(userd + 0x88);
    }
    if (get == put) {
        return;
    }
    if (s->submit_logs < MAX_SUBMIT_LOGS) {
        s->submit_logs++;
        qemu_log_mask(LOG_UNIMP,
                      "t239-gpu: submit ch%u gpfifo 0x%" PRIx64 " x%u get %u put %u pdb 0x%" PRIx64 "\n",
                      chid, desc.gpfifo_base, desc.gpfifo_entries, get, put, desc.pdb);
    }
    submit = g_new0(T239GpuSubmit, 1);
    submit->desc = desc;
    submit->get = get;
    submit->put = put;
    submit->userd = userd;
    s->ch_put[chid] = put;
    qatomic_inc(&s->ch_pending[chid]);
    qemu_mutex_lock(&s->queue_lock);
    QSIMPLEQ_INSERT_TAIL(&s->queue, submit, next);
    qemu_cond_signal(&s->queue_cond);
    qemu_mutex_unlock(&s->queue_lock);
}

static uint64_t gpu_reg_read(T239GpuState *s, hwaddr off)
{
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
    if (falcon_port_access(s, off, &v, false) ||
        gsp_emem_port_access(s, off, &v, false) ||
        intr_access(s, off, &v, false)) {
        return v;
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

static uint64_t t239_gpu_read(void *opaque, hwaddr off, unsigned size)
{
    T239GpuState *s = opaque;
    uint32_t v = gpu_reg_read(s, off);

    if (s->trace_regs) {
        qemu_log_mask(LOG_UNIMP, "t239-gpu: r %06" HWADDR_PRIx " %08x\n", off, v);
    }
    return v;
}

static void t239_gpu_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    T239GpuState *s = opaque;

    if (s->trace_regs) {
        qemu_log_mask(LOG_UNIMP, "t239-gpu: w %06" HWADDR_PRIx " %08x\n", off, (uint32_t)v);
    }

    {
        uint32_t data = v;

        /* Microcode and data copies through falcon ports are not logged. */
        if (falcon_port_access(s, off, &data, true) ||
            gsp_emem_port_access(s, off, &data, true)) {
            return;
        }
        if (intr_access(s, off, &data, true)) {
            if (s->write_logs < MAX_WRITE_LOGS) {
                s->write_logs++;
                qemu_log_mask(LOG_UNIMP, "t239-gpu: write 0x%06" HWADDR_PRIx " = 0x%08x\n",
                              off, data);
            }
            return;
        }
    }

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
    case GR_FE_PWR_MODE:
        /* nvgpu forces FE power on (mode 1:0) with REQ (bit 4) = SEND and
         * polls until REQ reads DONE (0); the FE has no power gating here,
         * so the request completes at once. */
        s->regs[off / 4] = v & ~GR_FE_PWR_MODE_REQ;
        return;
    case FB_MMU_INVALIDATE:
        s->regs[off / 4] = v & ~FB_MMU_INVALIDATE_TRIGGER;
        if (v & FB_MMU_INVALIDATE_TRIGGER) {
            qatomic_inc(&tlb_invalidates);
        }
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
    case GSP_FALCON_CPUCTL:
        /* nvgpu starts the GSP through its falcon cpuctl (STARTCPU, bit 1)
         * and then waits for the RISC-V boot ROM result. */
        s->regs[off / 4] = v & ~2u;
        if (v & 2u) {
            qemu_log_mask(LOG_UNIMP, "t239-gpu: GSP started (firmware not run)\n");
            s->regs[(GSP_RISCV_BASE + PRISCV_BR_RETCODE) / 4] = PRISCV_BR_PASS;
            gsp_sched_start(s);
            intr_update(s);
        }
        return;
    case PMU_QUEUE_HEAD(0):
    case PMU_QUEUE_HEAD(1):
    case PMU_MSGQ_TAIL:
        s->regs[off / 4] = v;
        pmu_run_queues(s);
        intr_update(s);
        return;
    case PMU_IRQSSET:
        s->regs[PMU_IRQSTAT / 4] |= v;
        intr_update(s);
        return;
    case PMU_IRQSCLR:
        s->regs[PMU_IRQSTAT / 4] &= ~v;
        intr_update(s);
        return;
    case GSP_IRQSSET:
        s->regs[GSP_IRQSTAT / 4] |= v;
        intr_update(s);
        return;
    case GSP_IRQSCLR:
        s->regs[GSP_IRQSTAT / 4] &= ~v;
        intr_update(s);
        return;
    case GSP_RISCV_IRQMSET:
        s->regs[GSP_RISCV_IRQMASK / 4] |= v;
        intr_update(s);
        return;
    case GSP_RISCV_IRQMCLR:
        s->regs[GSP_RISCV_IRQMASK / 4] &= ~v;
        intr_update(s);
        return;
    case USERMODE_DOORBELL:
        s->regs[off / 4] = v;
        t239_channel_doorbell(s, v);
        return;
    case GSP_QUEUE_HEAD0:
        s->regs[off / 4] = v;
        gsp_sched_doorbell(s);
        intr_update(s);
        return;
    case PMU_RISCV_BASE + PRISCV_CPUCTL:
    case GSP_RISCV_BASE + PRISCV_CPUCTL:
        s->regs[off / 4] = v;
        if (v & PRISCV_CPUCTL_START) {
            hwaddr base = off - PRISCV_CPUCTL;

            qemu_log_mask(LOG_UNIMP, "t239-gpu: %s RISC-V started (firmware not run)\n",
                          base == PMU_RISCV_BASE ? "PMU" : "GSP");
            s->regs[(base + PRISCV_BR_RETCODE) / 4] = PRISCV_BR_PASS;
            if (base == PMU_RISCV_BASE) {
                pmu_start(s);
                intr_update(s);
            } else if (s->regs[GSP_MAILBOX0 / 4]) {
                /* The ACR, which takes its descriptor's address in mailbox 0.
                 * It verifies the falcon firmware and copies it to the WPR;
                 * we run neither, so it reports success (0) and halts. */
                s->regs[GSP_MAILBOX0 / 4] = 0;
                s->regs[off / 4] = PRISCV_CPUCTL_HALTED;
            } else {
                gsp_sched_start(s);
                intr_update(s);
            }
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
    for (unsigned f = 0; f < NUM_FALCONS; f++) {
        memset(s->falcon_dmem[f], 0, FALCON_DMEM_SIZE);
    }
    memset(s->gsp_emem, 0, GSP_EMEM_SIZE);
    timer_del(s->gsp_sync_timer);
    s->gsp_sync_request = s->gsp_sync_completion = 0;
    s->pmu_pdb = s->pmu_surface = 0;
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
        /* Runlist ID = table index. nvgpu tells the GR copy engine from an
         * async one by whether it shares GR's runlist ID. */
        s->regs[(b + RL_DOORBELL_CONFIG) / 4] = (uint32_t)i << 16;
        s->regs[(b + RL_FB_CONFIG) / 4] = t239_gpu_runlists[i].fb_thread;
        s->regs[(b + RL_PBDMA_CONFIG0) / 4] = 0x80000000u |
            (t239_gpu_runlists[i].pbdma_base & 0x03fffc00u) | t239_gpu_runlists[i].pbdma_id;
        for (unsigned e = 0; e < t239_gpu_runlists[i].engines; e++) {
            s->regs[(b + RL_ENGINE_STATUS1(e)) / 4] = t239_gpu_runlists[i].intr_id[e] << 16;
            s->regs[(b + RL_ENGINE_DEBUG(e)) / 4] = t239_gpu_runlists[i].engine_id[e] << 24;
        }
    }
    memset(s->runlists, 0, sizeof(s->runlists));
    s->runlist_seq = 0;
    s->poll_off = (hwaddr)-1;
    s->poll_count = 0;
}

static bool t239_gpu_get_trace_regs(Object *obj, Error **errp)
{
    return T239_GPU(obj)->trace_regs;
}

static void t239_gpu_set_trace_regs(Object *obj, bool value, Error **errp)
{
    T239_GPU(obj)->trace_regs = value;
}

static void t239_gpu_realize(DeviceState *dev, Error **errp)
{
    T239GpuState *s = T239_GPU(dev);

    s->regs = g_new0(uint32_t, GPU_SIZE / 4);
    for (unsigned f = 0; f < NUM_FALCONS; f++) {
        s->falcon_dmem[f] = g_malloc0(FALCON_DMEM_SIZE);
    }
    s->gsp_emem = g_malloc0(GSP_EMEM_SIZE);
    s->gsp_sync_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, gsp_syncpoint_tick, s);
    s->gsp_sync_bh = qemu_bh_new(gsp_syncpoint_tick, s);
    s->gsp_sync_notifier.notify = gsp_syncpoint_set;
    t239_host1x_add_syncpt_notifier(&s->gsp_sync_notifier);
    s->read_seen = bitmap_new(GPU_SIZE / 4);
    object_property_add_bool(OBJECT(dev), "trace-regs", t239_gpu_get_trace_regs,
                             t239_gpu_set_trace_regs);

    {
        TegraGpuHost host = {
            .opaque = s,
            .phys_read = t239_host_phys_read,
            .phys_write = t239_host_phys_write,
            .phys_ram_ptr = t239_host_phys_ram_ptr,
            .write_seq = t239_host_write_seq,
            .tlb_invalidates = t239_host_tlb_invalidates,
            .time_ns = t239_host_time_ns,
            .syncpt_incr = t239_host_syncpt_incr,
            .log = t239_host_log,
            .wait = t239_host_wait,
        };
        const char *dump = getenv("T239_GPU_SHADER_DUMP");

        s->core = tegra_gpu_core_new(&host);
        if (getenv("T239_GPU_GL")) {
            g_autofree char *cache = g_build_filename(g_get_user_cache_dir(), "switch2slopemu",
                                                      "shaders", NULL);

            tegra_gpu_core_set_shader_cache_dir(s->core, cache);
            tegra_gpu_core_init_gl(s->core, NULL);
        }
        if (dump && *dump) {
            tegra_gpu_core_set_shader_dump_dir(s->core, dump);
        }
        tegra_gpu_core_set_trace(s->core, getenv("T239_GPU_TRACE") != NULL);
        qemu_mutex_init(&s->queue_lock);
        qemu_cond_init(&s->queue_cond);
        qemu_cond_init(&s->idle_cond);
        QSIMPLEQ_INIT(&s->queue);
        gpu_start_worker(s);
        qemu_add_vm_change_state_handler(t239_gpu_vm_state_changed, s);
        migration_add_notifier(&s->migration_notifier, t239_gpu_migration_event);
    }
    memory_region_init_io(&s->iomem, OBJECT(dev), &t239_gpu_ops, s, "t239-gpu", GPU_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
    /* nonstall, stall0, stall1, stall2: subtrees 0-3 */
    for (unsigned t = 0; t < FUNC_INTR_SUBTREES; t++) {
        sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq[t]);
    }
}

/*
 * Migration. The register file is saved sparsely as (word index, value)
 * pairs after a count; the falcon DMEMs and the GSP EMEM as one buffer. The
 * core's channel and engine state is an opaque blob. Caches, log counters
 * and the host-side threads are not saved.
 */
#define AUX_BLOB_SIZE (NUM_FALCONS * FALCON_DMEM_SIZE + GSP_EMEM_SIZE)

static int t239_gpu_pre_save(void *opaque)
{
    T239GpuState *s = opaque;
    uint32_t n = 0;
    uint8_t *p;
    uint8_t *core_buf = NULL;

    gpu_drain(s);
    for (size_t i = 0; i < GPU_SIZE / 4; i++) {
        if (s->regs[i]) {
            n++;
        }
    }
    s->regs_blob_len = 4 + n * 8;
    s->regs_blob = g_malloc(s->regs_blob_len);
    stl_le_p(s->regs_blob, n);
    p = s->regs_blob + 4;
    for (size_t i = 0; i < GPU_SIZE / 4; i++) {
        if (s->regs[i]) {
            stl_le_p(p, i);
            stl_le_p(p + 4, s->regs[i]);
            p += 8;
        }
    }

    s->aux_blob_len = AUX_BLOB_SIZE;
    s->aux_blob = g_malloc(AUX_BLOB_SIZE);
    for (unsigned f = 0; f < NUM_FALCONS; f++) {
        memcpy(s->aux_blob + f * FALCON_DMEM_SIZE, s->falcon_dmem[f], FALCON_DMEM_SIZE);
    }
    memcpy(s->aux_blob + NUM_FALCONS * FALCON_DMEM_SIZE, s->gsp_emem, GSP_EMEM_SIZE);

    s->core_blob_len = tegra_gpu_core_save(s->core, &core_buf);
    s->core_blob = core_buf;
    return 0;
}

static int t239_gpu_post_save(void *opaque)
{
    T239GpuState *s = opaque;

    g_free(s->regs_blob);
    g_free(s->aux_blob);
    g_free(s->core_blob);
    s->regs_blob = s->aux_blob = s->core_blob = NULL;
    s->regs_blob_len = s->aux_blob_len = s->core_blob_len = 0;
    return 0;
}

static int t239_gpu_pre_load(void *opaque)
{
    return t239_gpu_post_save(opaque);
}

static int t239_gpu_post_load(void *opaque, int version_id)
{
    T239GpuState *s = opaque;
    uint32_t n;
    int ret = 0;

    if (s->regs_blob_len < 4 || s->aux_blob_len != AUX_BLOB_SIZE) {
        ret = -EINVAL;
        goto out;
    }
    n = ldl_le_p(s->regs_blob);
    if ((uint64_t)n * 8 + 4 != s->regs_blob_len) {
        ret = -EINVAL;
        goto out;
    }
    for (uint32_t i = 0; i < n; i++) {
        uint32_t idx = ldl_le_p(s->regs_blob + 4 + i * 8);

        if (idx >= GPU_SIZE / 4) {
            ret = -EINVAL;
            goto out;
        }
    }
    memset(s->regs, 0, GPU_SIZE);
    for (uint32_t i = 0; i < n; i++) {
        s->regs[ldl_le_p(s->regs_blob + 4 + i * 8)] = ldl_le_p(s->regs_blob + 8 + i * 8);
    }
    for (unsigned f = 0; f < NUM_FALCONS; f++) {
        memcpy(s->falcon_dmem[f], s->aux_blob + f * FALCON_DMEM_SIZE, FALCON_DMEM_SIZE);
    }
    memcpy(s->gsp_emem, s->aux_blob + NUM_FALCONS * FALCON_DMEM_SIZE, GSP_EMEM_SIZE);

    if (!s->core || !tegra_gpu_core_load(s->core, s->core_blob, s->core_blob_len)) {
        error_report("t239-gpu: cannot load the GPU core state");
        ret = -EINVAL;
        goto out;
    }
    s->poll_off = (hwaddr)-1;
    s->poll_count = 0;
    /* Re-drive the interrupt lines from the restored tree. */
    intr_update(s);
out:
    t239_gpu_post_save(s);
    return ret;
}

static const VMStateDescription vmstate_t239_runlist = {
    .name = "t239-gpu/runlist",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(valid, T239Runlist),
        VMSTATE_UINT64(base, T239Runlist),
        VMSTATE_UINT32(entries, T239Runlist),
        VMSTATE_UINT64(seq, T239Runlist),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_t239_gpu = {
    .name = "t239-gpu",
    .version_id = 4,
    .minimum_version_id = 2,
    .pre_save = t239_gpu_pre_save,
    .post_save = t239_gpu_post_save,
    .pre_load = t239_gpu_pre_load,
    .post_load = t239_gpu_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_2DARRAY(runlists, T239GpuState, GSP_RL_DOMAINS, GSP_RL_IDS, 1,
                               vmstate_t239_runlist, T239Runlist),
        VMSTATE_UINT64(runlist_seq, T239GpuState),
        VMSTATE_UINT32_ARRAY(ch_pending, T239GpuState, NUM_CHIDS),
        VMSTATE_UINT32_ARRAY(ch_put, T239GpuState, NUM_CHIDS),
        VMSTATE_UINT32_ARRAY(intr_leaf, T239GpuState, FUNC_INTR_LEAVES),
        VMSTATE_UINT32_ARRAY(intr_leaf_en, T239GpuState, FUNC_INTR_LEAVES),
        VMSTATE_UINT32(intr_top_en, T239GpuState),
        VMSTATE_UINT32(regs_blob_len, T239GpuState),
        VMSTATE_VBUFFER_ALLOC_UINT32(regs_blob, T239GpuState, 2, NULL, regs_blob_len),
        VMSTATE_UINT32(aux_blob_len, T239GpuState),
        VMSTATE_VBUFFER_ALLOC_UINT32(aux_blob, T239GpuState, 2, NULL, aux_blob_len),
        VMSTATE_UINT32(core_blob_len, T239GpuState),
        VMSTATE_VBUFFER_ALLOC_UINT32(core_blob, T239GpuState, 2, NULL, core_blob_len),
        VMSTATE_UINT64_V(gsp_sync_request, T239GpuState, 3),
        VMSTATE_UINT64_V(gsp_sync_completion, T239GpuState, 3),
        VMSTATE_TIMER_PTR_V(gsp_sync_timer, T239GpuState, 3),
        VMSTATE_UINT64_V(pmu_pdb, T239GpuState, 4),
        VMSTATE_UINT64_V(pmu_surface, T239GpuState, 4),
        VMSTATE_END_OF_LIST()
    },
};

static void t239_gpu_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->vmsd = &vmstate_t239_gpu;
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
