/*
 * T239 NVDisplay front end.
 *
 * The aperture at 0x13800000 is NVIDIA's display engine register space
 * PDISP (0x610000-0x6fffff on discrete GPUs), driven on Switch 2 by the
 * display RM and NVKMS built into vi2. Register names and fields follow
 * NVIDIA's published dev_disp.h (open-gpu-kernel-modules,
 * src/common/inc/swref/published/disp/v03_00; display 4.x keeps them).
 *
 * Models display channel allocation, core update notifications and CPU
 * scanout of pitch-linear and block-linear RGB surfaces submitted to window 0.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "hw/irq.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/sysbus.h"
#include "migration/vmstate.h"
#include "hw/qdev-properties.h"
#include "exec/address-spaces.h"
#include "sysemu/dma.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "tegra_block_linear.h"
#include "t239_nvdisplay.h"
#include "gpu_flush.h"
#include "t239_perf.h"
#include "../t239_smmu/t239_smmu.h"

/* Debug traces, all off by default; each env var is read once. */
static bool nvdisp_env_flag(int *cache, const char *name)
{
    if (*cache < 0) {
        *cache = getenv(name) != NULL;
    }
    return *cache;
}

/* T239_TRACE_WINSEM: window semaphore release */
static bool nvdisp_trace_winsem(void)
{
    static int on = -1;

    return nvdisp_env_flag(&on, "T239_TRACE_WINSEM");
}

/* T239_TRACE_WINMETH: per-window method log (capped) */
static bool nvdisp_trace_winmeth(void)
{
    static int on = -1;

    return nvdisp_env_flag(&on, "T239_TRACE_WINMETH");
}

/* T239_TRACE_WINDOWS: window image updates and scanout composition */
static bool nvdisp_trace_windows(void)
{
    static int on = -1;

    return nvdisp_env_flag(&on, "T239_TRACE_WINDOWS");
}

OBJECT_DECLARE_SIMPLE_TYPE(T239NvDisplayState, T239_NVDISPLAY)

#define NVDISP_SIZE          0xf0000     /* PDISP 0x610000-0x6fffff */
#define PDISP(a)             ((a) - 0x610000)

/* Front-end channel control and status (dev_disp.h v03_00). */
#define FE_CHNCTL_CORE       PDISP(0x6104e0)
#define FE_CHNCTL_WIN(i)     PDISP(0x6104e4 + (i) * 4)
#define FE_CHNCTL_WINIM(i)   PDISP(0x610564 + (i) * 4)
#define FE_CHNCTL_CURS(i)    PDISP(0x610604 + (i) * 4)
#define FE_CHNSTATUS_CORE    PDISP(0x610630)
#define FE_CHNSTATUS_WIN(i)  PDISP(0x610664 + (i) * 4)
#define FE_CHNSTATUS_WINIM(i) PDISP(0x6106e4 + (i) * 4)
#define FE_CHNSTATUS_CURS(i) PDISP(0x610784 + (i) * 4)
#define NUM_WIN              32
#define T239_NUM_WINDOWS     6
#define NUM_CURS             8

#define CHNCTL_ALLOCATE      (1u << 0)
#define CHNCTL_WIN_CONNECT   (1u << 1)

#define STATE_SHIFT          16
#define CORE_STATE_DEALLOC   0x0
#define CORE_STATE_IDLE      0xb
#define WIN_STATE_DEALLOC    0x0
#define WIN_STATE_UNCONNECTED 0x1
#define WIN_STATE_IDLE       0x4
#define CURS_STATE_IDLE      0x4

/* Channel user areas (NV_UDISP_FE_CHN_ASSY_BASEADR_*): PUT at +0, GET at +4. */
#define USER_CORE            PDISP(0x680000)
#define USER_WIN_BASE        PDISP(0x690000)   /* WIN(i) at +i*4K, WINIM(i) at +(32+i)*4K */
#define USER_CURS_BASE       PDISP(0x6d8000)
#define USER_PUT             0x0
#define USER_GET             0x4

/* Front-end event status, masks and routing. */
#define FE_EVT_HEAD0          PDISP(0x611800)
#define FE_EVT_AWAKEN_WIN     PDISP(0x611858)
#define FE_INTR_STAT_HEAD0    PDISP(0x611c00)
#define FE_INTR_STAT_CTRL     PDISP(0x611c30)
#define FE_INTR_MASK_HEAD0    PDISP(0x611cc0)
#define FE_INTR_MASK_CTRL     PDISP(0x611cf0)
#define FE_INTR_EN_HEAD0      PDISP(0x611d80)
#define FE_INTR_EN_CTRL       PDISP(0x611db0)
#define FE_INTR_DISPATCH      PDISP(0x611ec0)
/*
 * NV_PDISP_FE_EVT_STAT_HEAD_TIMING bits raised once per frame: VBLANK (2),
 * VACTIVE_SPACE_VBLANK (3), RG_LINE_A (5) and RG_LINE_B (6). The T239 RM
 * enables 3-6 rather than VBLANK and drives its vsync from them.
 */
#define HEAD_VBLANK           (1u << 2)
#define HEAD_FRAME_EVENTS     (HEAD_VBLANK | (1u << 3) | (1u << 5) | (1u << 6))
#define CTRL_AWAKEN           (1u << 8)

/*
 * Modeset supervisor (Volta+ display, as nouveau's gv100 driver programs it).
 * A core UPDATE that changes a head or output raises SUPERVISOR1-3 in turn
 * (FE_EVT_STAT_CTRL_DISP bits 0-2, reported in 0x611c30 bits 0-2 and acked
 * at 0x611860). 0x6107ac + 4*head says what each head takes part in
 * (0x1000: the head changes, 0x10000: its pixel clock changes); RM writes
 * 0x80000000 to 0x6107a8 to restart the hardware after each stage. The
 * UPDATE completes after the third stage. Core channel state is readable
 * at 0x680000 + method (assembly) and 0x688000 + method (armed).
 */
#define FE_EVT_CTRL_DISP      PDISP(0x611860)
#define CTRL_SUPERVISOR_MASK  0x7u
#define FE_SUPERVISOR_MAIN    PDISP(0x6107a8)
#define FE_SUPERVISOR_HEAD(h) PDISP(0x6107ac + (h) * 4)
#define SUPERVISOR_RESTART    (1u << 31)
#define SUPERVISOR_HEAD_MODESET (1u << 12)
#define SUPERVISOR_HEAD_CLOCK (1u << 16)
/* Per-head frame counters, 0x800 apart (dev_disp.h v03_00/v05_01). */
#define HEAD_RASTER_UPDATE(h) PDISP(0x616364 + (h) * 0x800)
#define HEAD_RASTER_UPDATE_PENDING (1u << 31)
/* Lines added to the vertical front porch: how one timing serves several rates. */
#define HEAD_RASTER_EXTEND_ENABLE  (1u << 30)
#define HEAD_RASTER_EXTEND_LINES(v) (((v) >> 16) & 0x3fff)
#define HEAD_LOADV_COUNTER(h)  PDISP(0x61611c + (h) * 0x800)
#define RG_IN_LOADV_COUNTER(h) PDISP(0x616320 + (h) * 0x800)
#define RG_DPCA(h)             PDISP(0x616330 + (h) * 0x800)
#define CORE_STATE_ASSY       PDISP(0x680000)
#define CORE_STATE_ARMED      PDISP(0x688000)
#define CORE_STATE_SIZE       0x8000
#define CORE_HEAD_BASE        0x2000
#define CORE_HEAD_STRIDE      0x400
#define CORE_OR_BASE          0x300
#define CORE_OR_END           0x600
#define DISPATCH_CTRL         (1u << 12)

/*
 * Core channel pushbuffer, written before the core channel is allocated.
 * Not in the published headers; decoded from vi2's writes (0x00e2c213):
 * bits 31:4 hold the pushbuffer's device address >> 12, bits 3:0 flags.
 */
#define FE_PBBASE_CORE       PDISP(0x610b24)
#define FE_PBBASE_WIN(i)     PDISP(0x610b34 + (i) * 0x10)
#define FE_PBBASE_WINIM(i)   FE_PBBASE_WIN(NUM_WIN + (i))
#define PUSHBUFFER_SIZE      0x1000

/*
 * Display capabilities (NvC673DispCapabilities_Map in NV_PDISP_FE_SW,
 * clc673.h). The hardware loads these at reset and vi2's RM adds the head
 * bits of SYS_CAP itself. Provisional T239 profile: 6 windows as on Orin,
 * SOR0 (DisplayPort, for the dock's HDMI bridge) and DSI0 (the panel);
 * clock caps are NVIDIA's documented reset values (clc373.h *_INIT).
 */
#define FE_SW                PDISP(0x640000)
#define CAP_IHUB_COMMON_CAPA 0x010
#define CAP_IHUB_COMMON_CAPC 0x018
#define CAP_SOR_CAP(i)       (0x144 + (i) * 8)
#define CAP_HEAD_CLK_CAP(i)  (0x5e8 + (i) * 4)
#define CAP_SOR_CLK_CAP(i)   (0x608 + (i) * 4)
#define T239_NUM_HEADS       2

static void reset_caps(uint32_t *regs)
{
    uint32_t *caps = &regs[FE_SW / 4];
    unsigned i;

    /* SYS_CAP/SYS_CAPB are rebuilt by RM from 0x610060/0x610064. */
    /* 4096 mempool entries of 64 bytes, planar support. */
    caps[CAP_IHUB_COMMON_CAPA / 4] = 0x1000 | (1u << 16) | (1u << 19);
    /* 128-byte pitch requests, 16 lines buffered, semi-planar, H/V flip. */
    caps[CAP_IHUB_COMMON_CAPC / 4] = 2 | (4u << 4) | (1u << 11) | (1u << 12);
    /* RM copies the IHUB caps from their hardware source at 0x62e000. */
    regs[PDISP(0x62e000) / 4] = caps[CAP_IHUB_COMMON_CAPA / 4];
    regs[PDISP(0x62e008) / 4] = caps[CAP_IHUB_COMMON_CAPC / 4];
    /* TMDS_A, DP_A, DP_B on both SORs. */
    caps[CAP_SOR_CAP(0) / 4] = caps[CAP_SOR_CAP(1) / 4] = (1u << 8) | (1u << 24) | (1u << 25);
    for (i = 0; i < T239_NUM_HEADS; i++) {
        caps[CAP_HEAD_CLK_CAP(i) / 4] = 0x85;                  /* PCLK_MAX_INIT */
    }
    caps[CAP_SOR_CLK_CAP(0) / 4] = 0x36 | (0x3c << 16);        /* DP_MAX, TMDS_MAX _INIT */
    caps[CAP_SOR_CLK_CAP(1) / 4] = 0x36 | (0x3c << 16);
}

#define MAX_WRITE_LOGS       256
#define MAX_METHOD_LOGS      512
#define MAX_PUT_LOGS         64

typedef struct NvDisplayBlend {
    uint32_t control;
    uint32_t alpha;
    uint32_t factors;
} NvDisplayBlend;

static const NvDisplayBlend default_blend = {
    .control = 0xff << 4,
    .alpha = 0xff,
    .factors = 0x00220011,
};

typedef struct NvDisplayImage {
    uint32_t handle;
    uint32_t offset;
    uint32_t size;
    uint32_t pitch;
    uint32_t block_height;
    uint32_t format;
    uint32_t input_point;
    uint32_t input_size;
    uint32_t output_size;
    uint32_t scan_direction;
    uint32_t semaphore_handle;
    uint32_t semaphore_ctl;
    uint32_t semaphore_payload_lo;
    uint32_t semaphore_payload_hi;
    uint32_t acquire_handle;
    uint32_t acquire_ctl;
    uint32_t acquire_value;
    uint32_t notifier_handle;
    uint32_t notifier_ctl;
    NvDisplayBlend blend;
} NvDisplayImage;

/* A latched surface, resolved to where scanout reads it. */
typedef struct NvDisplayScanout {
    AddressSpace *as;
    uint64_t addr;
    uint64_t available;
    uint32_t pitch;
    uint32_t block_height;
    uint32_t format;
    uint32_t scan_direction;
    uint32_t width, height;       /* of the surface */
    uint32_t src_x, src_y;
    uint32_t src_w, src_h;
    uint32_t dst_w, dst_h;
    bool tiled;
    bool maxwell_sectors;
} NvDisplayScanout;

#define MAX_HELD_UPDATES 8

/* An update that waits for its turn behind the armed one. */
typedef struct NvDisplayUpdate {
    NvDisplayImage image;
    bool interlocked;
} NvDisplayUpdate;

typedef struct NvDisplayWindow {
    NvDisplayImage pending;
    NvDisplayImage interlocked;
    AddressSpace *interlocked_as;
    uint32_t pending_position;
    uint32_t position;
    uint32_t interlocked_position;
    bool position_interlocked;
    /* An update that waits for the next vertical blank. */
    NvDisplayImage latch;
    AddressSpace *latch_as;
    int32_t latch_as_idx;     /* migration */
    bool latch_armed;
    bool latch_interlocked;
    NvDisplayUpdate held[MAX_HELD_UPDATES]; /* after it, oldest first, all in latch_as */
    uint32_t num_held;
    uint32_t present_control; /* not migrated: every update sets it */
    uint8_t pending_owner;
    uint8_t owner;
    NvDisplayBlend blend;
    uint32_t *pixels;         /* migration: from old snapshots, unused */
    uint16_t presentations;
    uint32_t width;
    uint32_t height;
    uint32_t pixels_bytes;    /* migration: size of pixels */
    /* What is scanned out (not migrated: resolved again from pending). */
    NvDisplayScanout scanout;
    bool reload;
} NvDisplayWindow;

typedef struct NvDisplayLayer {
    unsigned window;
    NvDisplayScanout scanout;
    uint32_t position;
    NvDisplayBlend blend;
} NvDisplayLayer;

/*
 * Pictures for the console are made on a thread, so that reading and blending
 * surfaces does not hold up the guest, and only when a display asks for one.
 */
typedef struct NvDisplayRender {
    QemuThread thread;
    QemuMutex lock;
    QemuCond cond;
    bool quit;
    bool queued;              /* a job is ready for the thread */
    QEMUBH *done;
    bool busy;                /* main loop: from queueing until done has run */

    /* The job, owned by the thread while it is queued. */
    NvDisplayLayer layers[T239_NUM_WINDOWS];
    unsigned count;
    int width, height;        /* in scanout coordinates */
    bool panel_clockwise;
    DisplaySurface *surface;  /* kept for the next picture */

    /* The thread's own. */
    GThreadPool *helpers;
    QemuSemaphore helped;
    const NvDisplayLayer *layer;
    void (*work)(struct NvDisplayRender *render, uint32_t row0, uint32_t row1);
    uint32_t rows;            /* for work() */
    uint64_t hash;
    bool changed;             /* the picture differs from the last one */

    const uint8_t *source;    /* linear pixels of the layer */
    size_t source_stride;
    uint8_t *buffer;
    size_t buffer_size;
    uint32_t *offsets;
    uint32_t offsets_capacity;
    struct {
        uint32_t *pixels;     /* last complete picture of a window */
        size_t capacity;
        uint32_t width, height;
    } window[T239_NUM_WINDOWS];
} NvDisplayRender;

struct T239NvDisplayState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    uint32_t num_init;        /* "init": offset, value pairs applied at reset */
    uint32_t *init;

    DeviceState *smmu;        /* the DMA translation unit */
    uint32_t num_dma_devices; /* "dma-devices": candidate svc::DeviceNames */
    uint32_t *dma_devices;
    AddressSpace *dma_as;     /* one per candidate */

    uint32_t *regs;
    unsigned long *read_seen;
    unsigned write_logs;
    unsigned put_logs;
    unsigned method_logs;
    unsigned trace_reads;     /* T239_TRACE_WINDOWS: log reads after a core PUT */
    unsigned ctxdma_logs;
    QemuConsole *console;
    bool panel_clockwise;
    NvDisplayWindow windows[T239_NUM_WINDOWS];
    uint32_t pending_viewport;
    uint32_t viewport;
    uint32_t pending_pixel_clock;
    uint32_t pending_raster_size;
    uint32_t raster_extend;     /* HEAD_RASTER_UPDATE in effect */
    uint64_t frame_period_ns;
    QEMUTimer *vblank_timer;
    int64_t vblank_ns;                    /* when the next one is due, not migrated */
    /* One-shot refresh: the raster waits after each frame for an update that releases it. */
    bool raster_stalled;
    bool release_pending;
    uint32_t release_windows;             /* interlocked windows whose updates it waits for */
    int64_t stall_limit_ns;               /* the frame repeats at this time, 0 for never */
    qemu_irq irq;
    NvDisplayRender render;
    bool scanout_visible;
    bool scanout_dirty;                   /* latched since the last picture */
    QEMUBH *latch_bh;
    int64_t watched_ns;                   /* when a display last asked for a picture */
    uint32_t frame_count;                 /* pictures shown that differ from the last */
    unsigned update_logs;
    unsigned rg_sem_logs;
    unsigned compose_logs;                /* debug only, not migrated */
    uint64_t update_key[T239_NUM_WINDOWS]; /* debug only, not migrated */
    unsigned refresh_tick;                /* not migrated */
    AddressSpace *core_as;    /* address space of the last core pushbuffer */
    uint8_t rg_sem_fired[T239_NUM_HEADS]; /* one-time RG semaphores done */
    bool pb_device_logged;
    uint32_t pb_device;       /* index of the candidate that reads the pushbuffer */

    /* Core channel state latched from its methods. */
    uint32_t core_notifier_handle;
    uint32_t core_notifier_ctl;
    /* Modeset supervisor: stage 0 idle, 1-3 waiting for RM's restart. */
    unsigned supervisor_stage;
    uint32_t supervisor_heads[T239_NUM_HEADS];
    AddressSpace *supervisor_as;
    uint32_t supervisor_update;
    uint32_t supervisor_notifier_handle;
    uint32_t supervisor_notifier_ctl;
    unsigned supervisor_logs;

    /* Migration: dma_as indexes (-1: none) standing in for AddressSpace pointers. */
    int32_t interlocked_as_idx[T239_NUM_WINDOWS];
    int32_t core_as_idx;
    int32_t supervisor_as_idx;
};

/*
 * Display instance memory (NV_UDISP_*, dev_disp.h v03_00): RM points the
 * hardware at it with 0x610010 (bit 3 valid, bits 1:0 target) and 0x610014
 * (address >> 16). The first 8 KiB are a hash table of 8-byte entries
 * {handle, client 13:0 | instance 24:14 | channel 31:25}; context DMA
 * objects (NV_DMA_*, 20 bytes) follow.
 */
#define FE_INST_MEM0         PDISP(0x610010)
#define FE_INST_MEM1         PDISP(0x610014)
#define UDISP_HASH_SIZE      0x2000
#define UDISP_SIZE           0x10000

/* Core channel methods (clc67d.h). */
#define NVC67D_UPDATE                    0x0200
#define NVC67D_SET_CONTEXT_DMA_NOTIFIER  0x0208
#define NVC67D_SET_WINDOW_INTERLOCK_FLAGS 0x021c
#define NVC67D_SET_NOTIFIER_CONTROL      0x020c
#define NOTIFIER_CONTROL_NOTIFY          (1u << 12)
#define NOTIFIER_CONTROL_OFFSET(v)       (((v) >> 4) & 0xff)
#define NV_DISP_NOTIFIER_SIZEOF          0x10
#define NV_DISP_NOTIFIER_STATUS_FINISHED (2u << 30)

/* Window channel methods from NVIDIA's published clc67e.h. */
#define NVC67E_UPDATE                   0x0200
#define NVC67E_SET_SEMAPHORE_CONTROL    0x020c
#define NVC67E_SET_SEMAPHORE_RELEASE    0x0214
#define NVC67E_SET_CONTEXT_DMA_SEMAPHORE 0x0218
#define NVC67E_SET_SEMAPHORE_RELEASE_HI 0x023c
#define WIN_SEM_SKIP_ACQUIRE           (1u << 11)
#define WIN_SEM_WRITE_AWAKEN           (1u << 14)
#define WIN_SEM_PAYLOAD_64BIT          (1u << 15)
#define WIN_SEM_SIZEOF                 16
/* Wait for a semaphore before the image latches: vi2 gives the frame's syncpoint here. */
#define NVC67E_SET_ACQ_SEMAPHORE_CONTROL 0x0330
#define NVC67E_SET_ACQ_SEMAPHORE_VALUE  0x0334
#define NVC67E_SET_CONTEXT_DMA_ACQ_SEMAPHORE 0x0338
#define NVC67E_SET_CONTEXT_DMA_NOTIFIER 0x021c
#define NVC67E_SET_NOTIFIER_CONTROL     0x0220
#define NVC67E_SET_SIZE                 0x0224
#define NVC67E_SET_STORAGE              0x0228
#define NVC67E_SET_PARAMS               0x022c
#define NVC67E_SET_PLANAR_STORAGE       0x0230
#define NVC67E_SET_CONTEXT_DMA_ISO      0x0240
#define NVC67E_SET_OFFSET               0x0260
#define NVC67E_SET_SCAN_DIRECTION      0x033c
#define SCAN_FROM_RIGHT                 (1u << 0)
#define SCAN_FROM_BOTTOM                (1u << 1)
#define SCAN_COLUMNS                    (1u << 2)
#define NVC67E_SET_POINT_IN             0x0290
#define NVC67E_SET_PRESENT_CONTROL      0x0308
#define  PRESENT_BEGIN_MODE(v)          (((v) >> 4) & 7)
#define   PRESENT_NON_TEARING           0
#define NVC67E_SET_SIZE_IN              0x0298
#define NVC67E_SET_SIZE_OUT             0x02a4
#define NVC67E_FORMAT_A8R8G8B8          0xcf
#define NVC67E_FORMAT_X8R8G8B8          0xe6
#define NVC67E_FORMAT_R5G6B5            0xe8
#define NVC67E_FORMAT_A8B8G8R8          0xd5
#define NVC67E_FORMAT_X8B8G8R8          0xf9
#define NV_DMA_KIND_BLOCKLINEAR         (1u << 20)
#define NVDISP_MAX_DIMENSION            4096
/* Not an address bit: selects the order of the sectors in a GOB (see GpuMemory::maxwell_sectors). */
#define NVDISP_MAXWELL_SECTORS          (1ull << 39)
#define NV_DISP_WINDOW_NOTIFIER_BEGUN    (1u << 30)

static bool dma_read32(AddressSpace *as, uint64_t addr, uint32_t *v)
{
    if (dma_memory_read(as, addr, v, 4, MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
        return false;
    }
    *v = le32_to_cpu(*v);
    return true;
}

/*
 * Find a context DMA by handle the way the hardware does, through the
 * instance memory hash table. Returns the base address it describes.
 */
static bool resolve_ctxdma(T239NvDisplayState *s, AddressSpace *as, uint32_t handle,
                           unsigned chn, uint64_t *base, uint64_t *limit,
                           uint32_t *flags)
{
    uint64_t inst;
    unsigned i;

    if (!(s->regs[FE_INST_MEM0 / 4] & 0x8) || !handle) {
        return false;
    }
    inst = (uint64_t)(s->regs[FE_INST_MEM1 / 4] & 0xffffff) << 16;
    for (i = 0; i < UDISP_HASH_SIZE / 8; i++) {
        uint32_t h, ctx, w0, lo, hi, llo, lhi;
        unsigned instance, shift;

        if (!dma_read32(as, inst + i * 8, &h)) {
            qemu_log_mask(LOG_GUEST_ERROR, "t239-nvdisplay: instance memory 0x%" PRIx64
                          " unreadable\n", inst);
            return false;
        }
        if (h != handle || !dma_read32(as, inst + i * 8 + 4, &ctx)) {
            continue;
        }
        if (((ctx >> 25) & 0x7f) != chn) {
            continue;
        }
        instance = (ctx >> 14) & 0x7ff;
        /* RM writes objects at instance * 16 but validates instance * 32: try both. */
        for (shift = 4; shift <= 5; shift++) {
            uint64_t obj = inst + ((uint64_t)instance << shift);

            if (obj < inst + UDISP_HASH_SIZE || obj + 20 > inst + UDISP_SIZE ||
                !dma_read32(as, obj, &w0) || !dma_read32(as, obj + 4, &lo) ||
                !dma_read32(as, obj + 8, &hi) || !dma_read32(as, obj + 12, &llo) ||
                !dma_read32(as, obj + 16, &lhi)) {
                continue;
            }
            if (!(w0 & 3)) {
                continue; /* no target node: not a context DMA */
            }
            *base = (((uint64_t)(hi & 0x7f) << 32) | lo) << 8;
            *limit = ((((uint64_t)(lhi & 0x7f) << 32) | llo) << 8) | 0xff;
            if (*limit < *base) {
                continue;
            }
            if (flags) {
                *flags = w0;
            }
            if (s->ctxdma_logs < 32) {
                s->ctxdma_logs++;
                qemu_log_mask(LOG_UNIMP, "t239-nvdisplay: ctxdma 0x%x (chn %u) -> instance 0x%x*%u:"
                              " flags 0x%x, 0x%" PRIx64 "-0x%" PRIx64 "\n",
                              handle, chn, instance, 1u << shift, w0, *base, *limit);
            }
            return true;
        }
    }
    qemu_log_mask(LOG_GUEST_ERROR, "t239-nvdisplay: ctxdma 0x%x (chn %u) not in the hash table\n",
                  handle, chn);
    return false;
}

#define NVC67D_WINDOW_SET_CONTROL(i) (0x1000 + (i) * 0x80)
#define NVC67D_HEAD0_PIXEL_CLOCK       0x200c
#define NVC67D_HEAD0_DISPLAY_RATE      0x21a8
#define DISPLAY_RATE_ONE_SHOT          (1u << 0)
#define DISPLAY_RATE_MIN_REFRESH       (1u << 2)
#define DISPLAY_RATE_INTERVAL_US(v)    (((v) >> 4) & 0x3fffff)
/* Core and window UPDATE: let a raster that waits in the extended blank go on. */
#define UPDATE_RELEASE_ELV             (1u << 0)
/* How often a release looks again at the semaphores its windows wait for. */
#define RELEASE_POLL_NS                (250 * SCALE_US)
#define NVC67D_HEAD0_VIEWPORT_SIZE_IN 0x204c
#define NVC67D_HEAD0_RASTER_SIZE       0x2064
#define NVC67B_UPDATE                  0x0200
#define NVC67B_UPDATE_INTERLOCK        (1u << 1)
#define NVC67B_SET_POINT_OUT           0x0208
#define NVC67E_UPDATE_INTERLOCK        (1u << 12)
#define NVC67E_SET_COMPOSITION_CONTROL 0x02ec
#define NVC67E_SET_COMPOSITION_ALPHA   0x02f0
#define NVC67E_SET_COMPOSITION_FACTORS 0x02f4
#define COMPOSITION_BYPASS             (1u << 16)

static void update_irq(T239NvDisplayState *s)
{
    uint32_t *r = s->regs;
    uint32_t head = r[FE_EVT_HEAD0 / 4] & HEAD_FRAME_EVENTS &
                    r[FE_INTR_MASK_HEAD0 / 4] & r[FE_INTR_EN_HEAD0 / 4];
    uint32_t ctrl = (r[FE_EVT_AWAKEN_WIN / 4] ? CTRL_AWAKEN : 0) |
                    (r[FE_EVT_CTRL_DISP / 4] & CTRL_SUPERVISOR_MASK);
    uint32_t pending;

    ctrl &= r[FE_INTR_MASK_CTRL / 4] & r[FE_INTR_EN_CTRL / 4];
    pending = (head ? 1 : 0) | (ctrl ? DISPATCH_CTRL : 0);
    r[FE_INTR_STAT_HEAD0 / 4] = head;
    r[FE_INTR_STAT_CTRL / 4] = ctrl;
    r[FE_INTR_DISPATCH / 4] = pending;
    qemu_set_irq(s->irq, pending != 0);
}

/* NVC67D_HEAD_SET_*_RG_REL_SEMAPHORE*(a, b): eight slots per head. */
#define NVC67D_HEAD_RG_REL_SEM_CTXDMA(b)  (0x21ac + (b) * 4)
#define NVC67D_HEAD_RG_REL_SEM_CONTROL(b) (0x21cc + (b) * 4)
#define NVC67D_HEAD_RG_REL_SEM_VALUE(b)   (0x21ec + (b) * 4)
#define RG_REL_SEM_SLOTS                  8
#define RG_REL_SEM_RUN_CONTINUOUS         (1u << 10)
#define RG_REL_SEM_PAYLOAD_64BIT          (1u << 15)

/*
 * Raster-generator release semaphores of the armed head state, released
 * once per frame. On Tegra the context DMA may point at the host1x
 * syncpoint shim, where the write increments the syncpoint.
 */
static void release_rg_semaphores(T239NvDisplayState *s, unsigned head)
{
    const uint32_t *armed = &s->regs[CORE_STATE_ARMED / 4];
    unsigned hb = head * CORE_HEAD_STRIDE;

    if (!s->core_as) {
        return;
    }
    for (unsigned b = 0; b < RG_REL_SEM_SLOTS; b++) {
        uint32_t handle = armed[(NVC67D_HEAD_RG_REL_SEM_CTXDMA(b) + hb) / 4];
        uint32_t ctl = armed[(NVC67D_HEAD_RG_REL_SEM_CONTROL(b) + hb) / 4];
        uint32_t value = cpu_to_le32(armed[(NVC67D_HEAD_RG_REL_SEM_VALUE(b) + hb) / 4]);
        uint64_t base, limit, addr;

        if (!handle) {
            s->rg_sem_fired[head] &= ~(1u << b);
            continue;
        }
        if (!(ctl & RG_REL_SEM_RUN_CONTINUOUS) && (s->rg_sem_fired[head] & (1u << b))) {
            continue;
        }
        if (!resolve_ctxdma(s, s->core_as, handle, 0, &base, &limit, NULL)) {
            continue;
        }
        addr = base + (ctl & 0xff) * 16;
        if (addr + 4 > limit + 1 ||
            dma_memory_write(s->core_as, addr, &value, 4, MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
            qemu_log_mask(LOG_GUEST_ERROR, "t239-nvdisplay: RG semaphore 0x%" PRIx64
                          " unwritable\n", addr);
            continue;
        }
        s->rg_sem_fired[head] |= 1u << b;
        if (s->rg_sem_logs < 8) {
            s->rg_sem_logs++;
            qemu_log_mask(LOG_UNIMP, "t239-nvdisplay: head %u RG semaphore %u -> 0x%" PRIx64
                          " (ctl 0x%x)\n", head, b, addr, ctl);
        }
    }
}

static bool window_latch(T239NvDisplayState *s, NvDisplayWindow *w, bool force);
static void trace_update(T239NvDisplayState *s, NvDisplayWindow *w, const char *what,
                         const NvDisplayImage *image, AddressSpace *as);
static void update_frame_period(T239NvDisplayState *s);

/* Read the scanned-out surfaces again after this many frames without a latch. */
#define NVDISP_REFRESH_FRAMES 6

static bool window_acquired(T239NvDisplayState *s, NvDisplayWindow *w);

/*
 * One-shot refresh [STOCK]: vi2 selects it for layers that may present at a
 * varying rate. After each frame the raster stops in the vertical blank until
 * an UPDATE with RELEASE_ELV, or until the minimum refresh interval has passed.
 */
static bool raster_one_shot(T239NvDisplayState *s)
{
    return s->regs[(CORE_STATE_ARMED + NVC67D_HEAD0_DISPLAY_RATE) / 4] & DISPLAY_RATE_ONE_SHOT;
}

/* An update released the raster and all that is interlocked with it is ready. */
static bool raster_released(T239NvDisplayState *s)
{
    if (!s->release_pending) {
        return false;
    }
    for (unsigned i = 0; i < T239_NUM_WINDOWS; i++) {
        if ((s->release_windows & (1u << i)) &&
            (!s->windows[i].latch_armed || !window_acquired(s, &s->windows[i]))) {
            return false;
        }
    }
    return true;
}

static void raster_release(T239NvDisplayState *s, uint32_t windows)
{
    if (!raster_one_shot(s)) {
        return;
    }
    s->release_pending = true;
    s->release_windows |= windows & MAKE_64BIT_MASK(0, T239_NUM_WINDOWS);
    if (s->raster_stalled && s->frame_period_ns) {
        timer_mod(s->vblank_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
}

/* Head 0 starts a frame (load-v): counters advance and updates take effect. */
static void raster_start(T239NvDisplayState *s)
{
    uint32_t frames;

    s->regs[HEAD_LOADV_COUNTER(0) / 4]++;
    /* The head has reached the boundary at which a raster update latches. */
    if (s->regs[HEAD_RASTER_UPDATE(0) / 4] & HEAD_RASTER_UPDATE_PENDING) {
        s->regs[HEAD_RASTER_UPDATE(0) / 4] &= ~HEAD_RASTER_UPDATE_PENDING;
        update_frame_period(s);
    }
    s->regs[RG_IN_LOADV_COUNTER(0) / 4]++;
    frames = (s->regs[RG_DPCA(0) / 4] >> 16) + 1;
    s->regs[RG_DPCA(0) / 4] = (frames & 0xffff) << 16;
    if (raster_released(s)) {
        s->release_pending = false;
        s->release_windows = 0;
    }
    for (unsigned i = 0; i < T239_NUM_WINDOWS; i++) {
        if (window_latch(s, &s->windows[i], false)) {
            s->release_windows &= ~(1u << i);
        }
    }
    release_rg_semaphores(s, 0);
}

static void vblank_tick(void *opaque)
{
    T239NvDisplayState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t due = s->vblank_ns;
    int64_t next;

    if (!s->raster_stalled) {
        s->regs[FE_EVT_HEAD0 / 4] |= HEAD_FRAME_EVENTS;
        trace_update(s, &s->windows[0], "vblank", NULL, NULL);
        s->refresh_tick++;
        t239_perf_end(T239_PERF_VBLANK, t239_perf_begin());
        if (raster_one_shot(s)) {
            uint32_t rate = s->regs[(CORE_STATE_ARMED + NVC67D_HEAD0_DISPLAY_RATE) / 4];

            s->raster_stalled = true;
            s->stall_limit_ns = 0;
            if (rate & DISPLAY_RATE_MIN_REFRESH) {
                /* The interval counts from the start of the frame that just ended. */
                s->stall_limit_ns = MAX(now, now - (int64_t)s->frame_period_ns +
                                        DISPLAY_RATE_INTERVAL_US(rate) * (int64_t)SCALE_US);
            }
            update_irq(s);
        }
    }
    if (s->raster_stalled) {
        bool expired = s->stall_limit_ns && now >= s->stall_limit_ns;

        if (raster_one_shot(s) && !expired && !raster_released(s)) {
            next = s->release_pending ? now + RELEASE_POLL_NS : INT64_MAX;
            if (s->stall_limit_ns) {
                next = MIN(next, s->stall_limit_ns);
            }
            if (next != INT64_MAX) {
                timer_mod(s->vblank_timer, next);
            }
            return;
        }
        s->raster_stalled = false;
        due = now;
    }
    raster_start(s);
    update_irq(s);
    if (!s->frame_period_ns) {
        return;
    }
    /* Keep the rate: a late tick must not delay all that follow. */
    next = due + s->frame_period_ns;
    if (next <= now || next > now + s->frame_period_ns) {
        next = now + s->frame_period_ns;
    }
    s->vblank_ns = next;
    timer_mod(s->vblank_timer, next);
}

static void update_frame_period(T239NvDisplayState *s)
{
    uint64_t period = 0;
    uint32_t clock = s->pending_pixel_clock & 0x7fffffff;
    uint32_t width = s->pending_raster_size & 0x7fff;
    uint32_t height = (s->pending_raster_size >> 16) & 0x7fff;
    uint32_t extend = s->regs[HEAD_RASTER_UPDATE(0) / 4];

    /* A pending extension takes effect at the next frame boundary. */
    if (extend & HEAD_RASTER_UPDATE_PENDING) {
        extend = s->raster_extend;
    }
    s->raster_extend = extend;
    if (height && (extend & HEAD_RASTER_EXTEND_ENABLE)) {
        height += HEAD_RASTER_EXTEND_LINES(extend);
    }

    if (clock && width && height && s->viewport) {
        period = ((uint64_t)width * height * NANOSECONDS_PER_SECOND) / clock;
        if (s->pending_pixel_clock >> 31) {
            period += period / 1000;
        }
        /* Reject timings outside the useful range of the emulated head. */
        if (period < 250000 || period > NANOSECONDS_PER_SECOND) {
            period = 0;
        }
    }
    if (period == s->frame_period_ns) {
        return;
    }
    s->frame_period_ns = period;
    if (period) {
        s->vblank_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + period;
        timer_mod(s->vblank_timer, s->vblank_ns);
    } else {
        timer_del(s->vblank_timer);
    }
}

static void core_update_finish(T239NvDisplayState *s, AddressSpace *as,
                               uint32_t data, uint32_t notifier_handle,
                               uint32_t ctl);

/* Heads an UPDATE reconfigures: compare assembly and armed core state. */
static void supervisor_heads(T239NvDisplayState *s, uint32_t *heads, bool *any)
{
    const uint32_t *assy = &s->regs[CORE_STATE_ASSY / 4];
    const uint32_t *armed = &s->regs[CORE_STATE_ARMED / 4];

    *any = false;
    for (unsigned h = 0; h < T239_NUM_HEADS; h++) {
        unsigned base = (CORE_HEAD_BASE + h * CORE_HEAD_STRIDE) / 4;

        heads[h] = 0;
        for (unsigned i = 0; i < CORE_HEAD_STRIDE / 4; i++) {
            if (assy[base + i] != armed[base + i]) {
                heads[h] |= SUPERVISOR_HEAD_MODESET;
            }
        }
        if (assy[(NVC67D_HEAD0_PIXEL_CLOCK + h * CORE_HEAD_STRIDE) / 4] !=
            armed[(NVC67D_HEAD0_PIXEL_CLOCK + h * CORE_HEAD_STRIDE) / 4]) {
            heads[h] |= SUPERVISOR_HEAD_CLOCK;
        }
    }
    /* An output's SET_CONTROL carries the owning heads in bits 7:0. */
    for (unsigned i = CORE_OR_BASE / 4; i < CORE_OR_END / 4; i++) {
        if (assy[i] != armed[i]) {
            uint32_t owners = (assy[i] | armed[i]) & 0xff;

            for (unsigned h = 0; h < T239_NUM_HEADS; h++) {
                if (owners & (1u << h)) {
                    heads[h] |= SUPERVISOR_HEAD_MODESET;
                }
            }
        }
    }
    for (unsigned h = 0; h < T239_NUM_HEADS; h++) {
        *any |= heads[h] != 0;
    }
}

static void supervisor_raise(T239NvDisplayState *s)
{
    /* RM clears the head words after each stage; reload them. */
    for (unsigned h = 0; h < T239_NUM_HEADS; h++) {
        s->regs[FE_SUPERVISOR_HEAD(h) / 4] = s->supervisor_heads[h];
    }
    s->regs[FE_EVT_CTRL_DISP / 4] |= 1u << (s->supervisor_stage - 1);
    if (s->supervisor_logs < 64) {
        s->supervisor_logs++;
        qemu_log_mask(LOG_UNIMP, "t239-nvdisplay: supervisor %u (heads 0x%x 0x%x)\n",
                      s->supervisor_stage, s->regs[FE_SUPERVISOR_HEAD(0) / 4],
                      s->regs[FE_SUPERVISOR_HEAD(1) / 4]);
    }
    update_irq(s);
}

/* RM's restart after a supervisor stage. */
static void supervisor_restart(T239NvDisplayState *s)
{
    if (!s->supervisor_stage) {
        return;
    }
    if (s->supervisor_stage < 3) {
        s->supervisor_stage++;
        supervisor_raise(s);
        return;
    }
    s->supervisor_stage = 0;
    for (unsigned h = 0; h < T239_NUM_HEADS; h++) {
        s->regs[FE_SUPERVISOR_HEAD(h) / 4] = 0;
    }
    core_update_finish(s, s->supervisor_as, s->supervisor_update,
                       s->supervisor_notifier_handle, s->supervisor_notifier_ctl);
}

/*
 * UPDATE: a modeset runs the supervisor sequence first; otherwise the state
 * is latched at once and completion reported straight away.
 */
static void core_update(T239NvDisplayState *s, AddressSpace *as, uint32_t data)
{
    uint32_t heads[T239_NUM_HEADS];
    bool modeset;

    if (s->supervisor_stage) {
        qemu_log_mask(LOG_GUEST_ERROR, "t239-nvdisplay: core UPDATE during supervisor %u\n",
                      s->supervisor_stage);
    }
    supervisor_heads(s, heads, &modeset);
    if (modeset && !s->supervisor_stage) {
        for (unsigned h = 0; h < T239_NUM_HEADS; h++) {
            s->supervisor_heads[h] = heads[h];
        }
        s->supervisor_as = as;
        s->supervisor_update = data;
        /* Supervisor work may submit other updates with their own notifiers. */
        s->supervisor_notifier_handle = s->core_notifier_handle;
        s->supervisor_notifier_ctl = s->core_notifier_ctl;
        s->supervisor_stage = 1;
        supervisor_raise(s);
        return;
    }
    core_update_finish(s, as, data, s->core_notifier_handle,
                       s->core_notifier_ctl);
}

static void core_update_finish(T239NvDisplayState *s, AddressSpace *as,
                               uint32_t data, uint32_t notifier_handle,
                               uint32_t ctl)
{
    uint64_t base, limit, addr;
    uint32_t v = cpu_to_le32(NV_DISP_NOTIFIER_STATUS_FINISHED);
    bool changed = s->viewport != s->pending_viewport;

    memcpy(&s->regs[CORE_STATE_ARMED / 4], &s->regs[CORE_STATE_ASSY / 4], CORE_STATE_SIZE);
    memset(s->rg_sem_fired, 0, sizeof(s->rg_sem_fired));
    s->viewport = s->pending_viewport;
    update_frame_period(s);
    if (!raster_one_shot(s)) {
        s->release_pending = false;
        s->release_windows = 0;
        if (s->raster_stalled && s->frame_period_ns) {
            timer_mod(s->vblank_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        }
    } else if (data & UPDATE_RELEASE_ELV) {
        raster_release(s, s->regs[(CORE_STATE_ARMED + NVC67D_SET_WINDOW_INTERLOCK_FLAGS) / 4]);
    }
    for (unsigned i = 0; i < T239_NUM_WINDOWS; i++) {
        NvDisplayWindow *w = &s->windows[i];

        changed |= w->owner != w->pending_owner;
        w->owner = w->pending_owner;
    }
    if (changed) {
        s->scanout_dirty = true;
    }

    if (!(ctl & NOTIFIER_CONTROL_NOTIFY) ||
        !resolve_ctxdma(s, as, notifier_handle, 0, &base, &limit, NULL)) {
        return;
    }
    addr = base + NOTIFIER_CONTROL_OFFSET(ctl) * NV_DISP_NOTIFIER_SIZEOF;
    if (addr + 4 > limit + 1 ||
        dma_memory_write(as, addr, &v, 4, MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR, "t239-nvdisplay: core notifier 0x%" PRIx64 " unwritable\n", addr);
        return;
    }
    if (s->update_logs < 32) {
        s->update_logs++;
        qemu_log_mask(LOG_UNIMP, "t239-nvdisplay: core UPDATE 0x%x: notifier 0x%" PRIx64 " finished\n",
                      data, addr);
    }
}

static void core_method(T239NvDisplayState *s, AddressSpace *as, uint32_t method, uint32_t data)
{
    s->core_as = as;
    /* The assembly copy; PUT/GET share its first words. */
    if (method >= 0x10 && method < CORE_STATE_SIZE && method != NVC67D_UPDATE) {
        s->regs[(CORE_STATE_ASSY + method) / 4] = data;
    }
    switch (method) {
    case NVC67D_SET_CONTEXT_DMA_NOTIFIER:
        s->core_notifier_handle = data;
        break;
    case NVC67D_SET_NOTIFIER_CONTROL:
        s->core_notifier_ctl = data;
        break;
    case NVC67D_UPDATE:
        core_update(s, as, data);
        break;
    case NVC67D_HEAD0_PIXEL_CLOCK:
        s->pending_pixel_clock = data;
        break;
    case NVC67D_HEAD0_VIEWPORT_SIZE_IN:
        s->pending_viewport = data & 0x7fff7fff;
        break;
    case NVC67D_HEAD0_RASTER_SIZE:
        s->pending_raster_size = data;
        break;
    default:
        if (method >= NVC67D_WINDOW_SET_CONTROL(0) &&
            method < NVC67D_WINDOW_SET_CONTROL(T239_NUM_WINDOWS) &&
            !(method % 0x80)) {
            unsigned i = (method - NVC67D_WINDOW_SET_CONTROL(0)) / 0x80;

            s->windows[i].pending_owner = data & 0xf;
        }
        break;
    }
}

static void clear_scanout(T239NvDisplayState *s)
{
    if (s->scanout_visible) {
        dpy_gfx_replace_surface(s->console, NULL);
        s->scanout_visible = false;
    }
}

static unsigned multiply_alpha(unsigned a, unsigned b)
{
    return (a * b + 127) / 255;
}

/* C67E uses the same selector values for the four blend factors. */
static unsigned blend_factor(unsigned selector, unsigned k1, unsigned k2,
                             unsigned src_alpha, unsigned dst_alpha)
{
    switch (selector) {
    case 1:
        return 255;
    case 2:
        return k1;
    case 3:
        return k2;
    case 4:
        return 255 - k1;
    case 5:
        return multiply_alpha(k1, src_alpha);
    case 6:
        return multiply_alpha(k1, dst_alpha);
    case 7:
        return 255 - multiply_alpha(k1, src_alpha);
    case 8:
        return 255 - multiply_alpha(k1, dst_alpha);
    default:
        return 0;
    }
}

static unsigned blend_component(unsigned src, unsigned dst,
                                unsigned src_factor, unsigned dst_factor)
{
    return MIN(255, (src * src_factor + dst * dst_factor + 127) / 255);
}

/* Turning pictures in small squares keeps both sides in the cache. */
#define SQUARE 32

typedef struct NvDisplayBlendFactors {
    uint8_t src_color, dst_color, src_alpha, dst_alpha;
} NvDisplayBlendFactors;

static NvDisplayBlendFactors blend_factors(const NvDisplayBlend *b,
                                           unsigned src_alpha, unsigned dst_alpha)
{
    /* The color-key comparison is not modelled. */
    uint32_t factors = b->factors >> ((b->control & 3) ? 4 : 0);
    unsigned k1 = b->alpha & 0xff;
    unsigned k2 = (b->alpha >> 8) & 0xff;

    return (NvDisplayBlendFactors) {
        .src_color = blend_factor(factors & 0xf, k1, k2, src_alpha, dst_alpha),
        .dst_color = blend_factor((factors >> 8) & 0xf, k1, k2, src_alpha, dst_alpha),
        .src_alpha = blend_factor((factors >> 16) & 0xf, k1, k2, src_alpha, dst_alpha),
        .dst_alpha = blend_factor((factors >> 24) & 0xf, k1, k2, src_alpha, dst_alpha),
    };
}

static bool blend_uses_dst_alpha(const NvDisplayBlend *b)
{
    uint32_t factors = b->factors >> ((b->control & 3) ? 4 : 0);

    for (unsigned i = 0; i < 32; i += 8) {
        unsigned selector = (factors >> i) & 0xf;

        if (selector == 6 || selector == 8) {
            return true;
        }
    }
    return false;
}

static inline uint32_t blend_pixel(uint32_t src, uint32_t dst, NvDisplayBlendFactors f)
{
    uint32_t result;

    if (f.src_color == 255 && f.src_alpha == 255 && !f.dst_color && !f.dst_alpha) {
        return src;
    }
    if (f.dst_color == 255 && f.dst_alpha == 255 &&
        ((!f.src_color && !f.src_alpha) || !src)) {
        return dst;
    }
    result = blend_component(src >> 24, dst >> 24, f.src_alpha, f.dst_alpha) << 24;
    for (unsigned i = 0; i < 24; i += 8) {
        result |= blend_component((src >> i) & 0xff, (dst >> i) & 0xff,
                                  f.src_color, f.dst_color) << i;
    }
    return result;
}

/* Rows of a picture that one thread works on; whole squares. */
#define RENDER_THREADS 4

static uint32_t render_band(const NvDisplayRender *render, unsigned n)
{
    return MIN(ROUND_UP(render->rows * n / RENDER_THREADS, SQUARE), render->rows);
}

static void render_helper(gpointer data, gpointer opaque)
{
    NvDisplayRender *render = opaque;
    unsigned n = GPOINTER_TO_UINT(data);

    render->work(render, render_band(render, n), render_band(render, n + 1));
    qemu_sem_post(&render->helped);
}

/* Do @work on @rows rows with all threads. */
static void render_split(NvDisplayRender *render, uint32_t rows,
                         void (*work)(NvDisplayRender *, uint32_t, uint32_t))
{
    render->work = work;
    render->rows = rows;
    for (unsigned n = 1; n < RENDER_THREADS; n++) {
        g_thread_pool_push(render->helpers, GUINT_TO_POINTER(n), NULL);
    }
    work(render, 0, render_band(render, 1));
    for (unsigned n = 1; n < RENDER_THREADS; n++) {
        qemu_sem_wait(&render->helped);
    }
}

/* Blend the current layer, rows @first to @end in scanout coordinates. */
static void compose_window(NvDisplayRender *render, uint32_t first, uint32_t end)
{
    const NvDisplayLayer *w = render->layer;
    const uint32_t *pixels = render->window[w->window].pixels;
    int win_width = render->window[w->window].width;
    int win_height = render->window[w->window].height;
    int width = render->width, height = render->height;
    bool panel_clockwise = render->panel_clockwise;
    DisplaySurface *surface = render->surface;
    int x = (int16_t)(w->position & 0xffff);
    int y = (int16_t)(w->position >> 16);
    int left = MAX(0, x);
    int top = MAX((int)first, y);
    int right = MIN(width, x + win_width);
    int bottom = MIN((int)end, y + win_height);
    bool copy = (w->blend.control & COMPOSITION_BYPASS) ||
                (w->blend.alpha == default_blend.alpha &&
                 w->blend.factors == default_blend.factors);
    bool by_dst = !copy && blend_uses_dst_alpha(&w->blend);
    uint8_t *data = surface_data(surface);
    int stride = surface_stride(surface);
    NvDisplayBlendFactors factors[256];

    if (right <= left || bottom <= top) {
        return;
    }
    if (!copy && !by_dst) {
        for (unsigned a = 0; a < 256; a++) {
            factors[a] = blend_factors(&w->blend, a, 0);
        }
    }
    for (int row0 = top; row0 < bottom; row0 += SQUARE) {
        int row1 = MIN(row0 + SQUARE, bottom);
        int step = panel_clockwise ? SQUARE : right - left;

        for (int col0 = left; col0 < right; col0 += step) {
            int col1 = MIN(col0 + step, right);

            for (int row = row0; row < row1; row++) {
                const uint32_t *src = pixels + (size_t)(row - y) * win_width + (col0 - x);
                uint8_t *dst = panel_clockwise ?
                               data + (size_t)col0 * stride + (height - 1 - row) * 4 :
                               data + (size_t)row * stride + col0 * 4;
                int next = panel_clockwise ? stride : 4;

                if (copy && !panel_clockwise) {
                    memcpy(dst, src, (col1 - col0) * 4);
                    continue;
                }
                for (int col = col0; col < col1; col++, src++, dst += next) {
                    uint32_t *out = (uint32_t *)dst;

                    if (copy) {
                        *out = *src;
                    } else {
                        *out = blend_pixel(*src, *out, by_dst ?
                                           blend_factors(&w->blend, *src >> 24, *out >> 24) :
                                           factors[*src >> 24]);
                    }
                }
            }
        }
    }
}

static bool window_resolve(T239NvDisplayState *s, NvDisplayWindow *w,
                           const NvDisplayImage *image, AddressSpace *as);

/* Queue a picture of the armed state. Returns false if there is none. */
static bool render_start(T239NvDisplayState *s)
{
    NvDisplayRender *render = &s->render;
    const NvDisplayWindow *layers[T239_NUM_WINDOWS];
    unsigned count = 0;
    int width = 0;
    int height = 0;
    int out_width, out_height;

    /* Only the first head currently drives the QEMU console. */
    for (unsigned i = 0; i < T239_NUM_WINDOWS; i++) {
        NvDisplayWindow *w = &s->windows[i];
        unsigned depth = (w->blend.control >> 4) & 0xff;
        unsigned j;

        if (w->reload) {
            w->reload = false;
            window_resolve(s, w, &w->pending, s->core_as);
        }
        if (w->owner != 0 || !w->width || !w->height || !w->scanout.as) {
            continue;
        }

        /* Larger depths go behind smaller ones. Keep channel order for ties. */
        for (j = count; j > 0 &&
             ((layers[j - 1]->blend.control >> 4) & 0xff) < depth; j--) {
            layers[j] = layers[j - 1];
        }
        layers[j] = w;
        count++;
        width = MAX(width, (int16_t)(w->position & 0xffff) + (int)w->width);
        height = MAX(height, (int16_t)(w->position >> 16) + (int)w->height);
    }

    if (s->viewport) {
        width = s->viewport & 0xffff;
        height = s->viewport >> 16;
    }
    width = MIN(width, NVDISP_MAX_DIMENSION);
    height = MIN(height, NVDISP_MAX_DIMENSION);
    if (nvdisp_trace_windows() && s->compose_logs < 64) {
        s->compose_logs++;
        qemu_log_mask(LOG_UNIMP, "t239-nvdisplay: compose %u windows %dx%d"
                      " (owners %x %x %x, sizes %ux%u %ux%u %ux%u)\n",
                      count, width, height, s->windows[0].owner,
                      s->windows[1].owner, s->windows[2].owner,
                      s->windows[0].width, s->windows[0].height,
                      s->windows[1].width, s->windows[1].height,
                      s->windows[2].width, s->windows[2].height);
    }
    if (!count || width <= 0 || height <= 0) {
        clear_scanout(s);
        return false;
    }

    /* The built-in panel is portrait in scanout coordinates and mounted
     * in landscape. External landscape modes already use console axes. */
    render->panel_clockwise = s->panel_clockwise && height > width;
    render->width = width;
    render->height = height;
    render->count = count;
    for (unsigned i = 0; i < count; i++) {
        render->layers[i] = (NvDisplayLayer) {
            .window = layers[i] - s->windows,
            .scanout = layers[i]->scanout,
            .position = layers[i]->position,
            .blend = layers[i]->blend,
        };
    }
    out_width = render->panel_clockwise ? height : width;
    out_height = render->panel_clockwise ? width : height;
    if (render->surface && (surface_width(render->surface) != out_width ||
                            surface_height(render->surface) != out_height)) {
        qemu_free_displaysurface(render->surface);
        render->surface = NULL;
    }
    if (!render->surface) {
        render->surface = qemu_create_displaysurface(out_width, out_height);
    }
    qemu_mutex_lock(&render->lock);
    render->queued = true;
    qemu_cond_signal(&render->cond);
    qemu_mutex_unlock(&render->lock);
    return true;
}

/* The first byte of an image in guest RAM. */
static const void *image_host(const NvDisplayScanout *image)
{
    hwaddr offset, length = 1;
    MemoryRegion *mr;

    RCU_READ_LOCK_GUARD();
    mr = address_space_translate(image->as, image->addr, &offset, &length, false,
                                 MEMTXATTRS_UNSPECIFIED);
    if (!memory_region_is_ram(mr)) {
        return NULL;
    }
    return (uint8_t *)memory_region_get_ram_ptr(mr) + offset;
}

/* Take an image that the GPU rendered from there instead of from memory. */
static bool read_target(NvDisplayRender *render, const NvDisplayScanout *image,
                        size_t row_bytes)
{
    const void *host;
    uint32_t stride;

    if (!image->tiled || image->format == NVC67E_FORMAT_R5G6B5 ||
        image->pitch != ROUND_UP(row_bytes, 1 << TEGRA_GOB_WIDTH_SHIFT)) {
        return false;
    }
    host = image_host(image);
    if (!host) {
        return false;
    }
    render->source = tegra_gpu_read_surface(host, row_bytes, image->height,
                                            image->block_height, &stride);
    render->source_stride = stride;
    return render->source;
}

static bool read_window(NvDisplayRender *render, const NvDisplayScanout *image,
                        size_t row_bytes)
{
    AddressSpace *as = image->as;
    uint64_t addr = image->addr;
    uint32_t height = image->height;
    size_t linear_size = row_bytes * height;
    size_t stripe_bytes = 0;
    uint32_t stripe_rows = 1;
    uint64_t required;
    size_t size;

    if (image->pitch < row_bytes) {
        return false;
    }
    required = (uint64_t)(height - 1) * image->pitch + row_bytes;
    if (image->tiled) {
        /* Read complete GOBs for the visible columns only. The guest can
         * assign a larger pitch, so skip the padding between stripes. */
        if (image->block_height > 5) {
            return false;
        }
        stripe_rows = 1 << (TEGRA_GOB_HEIGHT_SHIFT + image->block_height);
        stripe_bytes = ROUND_UP(row_bytes, 1 << TEGRA_GOB_WIDTH_SHIFT) *
                       stripe_rows;
        required = (uint64_t)(ROUND_DOWN(height - 1, stripe_rows)) *
                   image->pitch + stripe_bytes;
    }
    if (required > image->available) {
        return false;
    }

    size = linear_size + stripe_bytes;
    if (size > render->buffer_size) {
        render->buffer = g_realloc(render->buffer, size);
        render->buffer_size = size;
    }
    if (!image->tiled) {
        for (uint32_t y = 0; y < height; y++) {
            if (dma_memory_read(as, addr + (uint64_t)y * image->pitch,
                                render->buffer + y * row_bytes, row_bytes,
                                MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
                return false;
            }
        }
        return true;
    }

    uint8_t *stripe = render->buffer + linear_size;
    uint32_t gobs = stripe_bytes / stripe_rows >> TEGRA_GOB_WIDTH_SHIFT;

    for (uint32_t y = 0; y < height; y += stripe_rows) {
        if (dma_memory_read(as, addr + (uint64_t)y * image->pitch, stripe,
                            stripe_bytes, MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
            return false;
        }
        for (uint32_t row = 0; row < MIN(stripe_rows, height - y); row++) {
            uint8_t *dst = render->buffer + (y + row) * row_bytes;
            for (uint32_t x = 0; x < row_bytes; x += 16) {
                uint64_t src = tegra_block_linear_offset(x, row, gobs,
                                                         image->block_height,
                                                         !image->maxwell_sectors);
                memcpy(dst + x, stripe + src, MIN(16, row_bytes - x));
            }
        }
    }
    return true;
}

/*
 * Publish the window's release after the image and its immediate state
 * have latched. A Tegra context DMA can resolve to the host1x shim.
 * Acquiring this same semaphore first (WIN_SEM_SKIP_ACQUIRE clear) is not
 * implemented; vi2 uses the separate one of window_acquired().
 */
static void window_release_semaphore(T239NvDisplayState *s,
                                     const NvDisplayImage *image,
                                     AddressSpace *as, unsigned channel)
{
    uint64_t base, limit;
    uint64_t offset = (image->semaphore_ctl & 0xff) * WIN_SEM_SIZEOF;
    uint32_t payload[2] = {
        cpu_to_le32(image->semaphore_payload_lo),
        cpu_to_le32(image->semaphore_payload_hi),
    };
    unsigned size = image->semaphore_ctl & WIN_SEM_PAYLOAD_64BIT ? 8 : 4;

    if (!(image->semaphore_ctl & WIN_SEM_SKIP_ACQUIRE) ||
        !resolve_ctxdma(s, as, image->semaphore_handle, channel,
                        &base, &limit, NULL) ||
        offset + size - 1 > limit - base) {
        return;
    }
    if (nvdisp_trace_winsem()) {
        qemu_log("t239-nvdisplay: window %u semaphore ctxdma 0x%x ctl 0x%x"
                 " -> 0x%" PRIx64 " payload 0x%x\n", channel - 1,
                 image->semaphore_handle, image->semaphore_ctl, base + offset,
                 image->semaphore_payload_lo);
    }
    if (dma_memory_write(as, base + offset, payload, size,
                         MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "t239-nvdisplay: window %u semaphore 0x%" PRIx64
                      " unwritable\n", channel - 1, base + offset);
        return;
    }
    if (image->semaphore_ctl & WIN_SEM_WRITE_AWAKEN) {
        s->regs[FE_EVT_AWAKEN_WIN / 4] |= 1u << (channel - 1);
        update_irq(s);
    }
}

static void window_present(T239NvDisplayState *s, NvDisplayWindow *w,
                           const NvDisplayImage *image, AddressSpace *as,
                           bool interlocked)
{
    unsigned channel = w - s->windows + 1;
    uint64_t base, limit;
    uint64_t offset = NOTIFIER_CONTROL_OFFSET(image->notifier_ctl) *
                      NV_DISP_NOTIFIER_SIZEOF;
    uint32_t status;

    w->blend = image->blend;
    if (interlocked) {
        w->position = w->interlocked_position;
    }
    s->scanout_dirty = true;
    qemu_bh_schedule(s->latch_bh);
    t239_perf_end(T239_PERF_PRESENT, t239_perf_begin());

    window_release_semaphore(s, image, as, channel);
    w->presentations++;
    status = cpu_to_le32(NV_DISP_WINDOW_NOTIFIER_BEGUN | w->presentations);
    /* Publish the pollable BEGUN state after latching the frame. */
    if (!resolve_ctxdma(s, as, image->notifier_handle, channel,
                        &base, &limit, NULL) ||
        offset + sizeof(status) > limit - base + 1) {
        return;
    }

    if (dma_memory_write(as, base + offset, &status, sizeof(status),
                         MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "t239-nvdisplay: window %u notifier 0x%" PRIx64
                      " unwritable\n", channel - 1, base + offset);
        return;
    }
    if (image->notifier_ctl & 1) {
        s->regs[FE_EVT_AWAKEN_WIN / 4] |= 1u << (channel - 1);
        update_irq(s);
    }
}

/* Find what scanout has to read for an image. Returns false, with the last
 * one still in place, if it cannot be displayed. */
static bool window_resolve(T239NvDisplayState *s, NvDisplayWindow *w,
                           const NvDisplayImage *image, AddressSpace *as)
{
    uint32_t width = image->size & 0xffff;
    uint32_t height = image->size >> 16;
    uint32_t src_x = image->input_point & 0xffff;
    uint32_t src_y = image->input_point >> 16;
    uint32_t src_w, src_h, dst_w, dst_h;
    uint64_t offset = (uint64_t)image->offset << 8;
    unsigned channel = w - s->windows + 1;
    uint64_t base, limit;
    uint32_t flags;
    bool columns = image->scan_direction & SCAN_COLUMNS;

    switch (image->format) {
    case NVC67E_FORMAT_A8R8G8B8:
    case NVC67E_FORMAT_X8R8G8B8:
    case NVC67E_FORMAT_A8B8G8R8:
    case NVC67E_FORMAT_X8B8G8R8:
    case NVC67E_FORMAT_R5G6B5:
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "t239-nvdisplay: window %u format 0x%x"
                      " unimplemented\n", channel - 1, image->format);
        return false;
    }

    if (width > NVDISP_MAX_DIMENSION || height > NVDISP_MAX_DIMENSION ||
        src_x >= width || src_y >= height) {
        return false;
    }

    src_w = image->input_size ? image->input_size & 0xffff : width - src_x;
    src_h = image->input_size ? image->input_size >> 16 : height - src_y;
    dst_w = image->output_size ? image->output_size & 0xffff :
            columns ? src_h : src_w;
    dst_h = image->output_size ? image->output_size >> 16 :
            columns ? src_w : src_h;
    if (!src_w || !src_h || src_w > width - src_x || src_h > height - src_y ||
        !dst_w || !dst_h || dst_w > NVDISP_MAX_DIMENSION ||
        dst_h > NVDISP_MAX_DIMENSION) {
        return false;
    }

    /* Use the same stream that fetched the pushbuffer. */
    if (!resolve_ctxdma(s, as, image->handle, channel, &base, &limit, &flags) ||
        offset > limit - base) {
        return false;
    }
    w->scanout = (NvDisplayScanout) {
        .as = as,
        .addr = (base & ~NVDISP_MAXWELL_SECTORS) + offset,
        .available = limit - base - offset + 1,
        .pitch = image->pitch,
        .block_height = image->block_height,
        .format = image->format,
        .scan_direction = image->scan_direction,
        .width = width,
        .height = height,
        .src_x = src_x,
        .src_y = src_y,
        .src_w = src_w,
        .src_h = src_h,
        .dst_w = dst_w,
        .dst_h = dst_h,
        .tiled = flags & NV_DMA_KIND_BLOCKLINEAR,
        .maxwell_sectors = base & NVDISP_MAXWELL_SECTORS,
    };
    w->width = dst_w;
    w->height = dst_h;
    return true;
}

/* Convert rows of the current layer from render->buffer to its window. */
static void render_sample(NvDisplayRender *render, uint32_t row0, uint32_t row1)
{
    const NvDisplayScanout *image = &render->layer->scanout;
    const uint32_t src_w = image->src_w, src_h = image->src_h;
    const uint32_t dst_w = image->dst_w, dst_h = image->dst_h;
    const bool columns = image->scan_direction & SCAN_COLUMNS;
    const bool from_right = image->scan_direction & SCAN_FROM_RIGHT;
    const bool from_bottom = image->scan_direction & SCAN_FROM_BOTTOM;
    const bool swap_rb = image->format == NVC67E_FORMAT_A8B8G8R8 ||
                         image->format == NVC67E_FORMAT_X8B8G8R8;
    const bool rgb565 = image->format == NVC67E_FORMAT_R5G6B5;
    const bool opaque = image->format == NVC67E_FORMAT_X8R8G8B8 ||
                        image->format == NVC67E_FORMAT_X8B8G8R8 || rgb565;
    const unsigned bpp = rgb565 ? sizeof(uint16_t) : sizeof(uint32_t);
    uint32_t *pixels = render->window[render->layer->window].pixels;

    for (uint32_t y0 = row0; y0 < row1; y0 += SQUARE) {
        const uint32_t y1 = MIN(y0 + SQUARE, row1);
        const uint32_t step = columns ? SQUARE : dst_w;

        for (uint32_t x0 = 0; x0 < dst_w; x0 += step) {
            const uint32_t x1 = MIN(x0 + step, dst_w);

            for (uint32_t y = y0; y < y1; y++) {
                uint32_t line = y * (columns ? src_w : src_h) / dst_h;
                uint32_t *dst = pixels + (size_t)y * dst_w;
                const uint8_t *src = render->source;

                if (columns) {
                    line = image->src_x + (from_right ? src_w - 1 - line : line);
                    src += line * bpp;
                } else {
                    line = image->src_y + (from_bottom ? src_h - 1 - line : line);
                    src += line * render->source_stride;
                }
                for (uint32_t x = x0; x < x1; x++) {
                    const uint8_t *from = src + render->offsets[x];
                    uint32_t pixel;

                    if (rgb565) {
                        pixel = lduw_le_p(from);
                        pixel = rgb_to_pixel32(extract32(pixel, 11, 5) * 255 / 31,
                                               extract32(pixel, 5, 6) * 255 / 63,
                                               extract32(pixel, 0, 5) * 255 / 31);
                    } else {
                        pixel = ldl_le_p(from);
                    }
                    if (swap_rb) {
                        pixel = ((pixel & 0xff) << 16) | (pixel & 0xff00ff00) |
                                ((pixel >> 16) & 0xff);
                    }
                    dst[x] = opaque ? pixel | 0xff000000 : pixel;
                }
            }
        }
    }
}

/* Fetch a layer into its window's pixel buffer. If a DMA read fails, the last
 * complete picture stays there. */
static void render_fetch(NvDisplayRender *render, const NvDisplayLayer *layer)
{
    const NvDisplayScanout *image = &layer->scanout;
    const uint32_t src_w = image->src_w, src_h = image->src_h;
    const uint32_t dst_w = image->dst_w, dst_h = image->dst_h;
    const bool columns = image->scan_direction & SCAN_COLUMNS;
    const bool from_right = image->scan_direction & SCAN_FROM_RIGHT;
    const bool from_bottom = image->scan_direction & SCAN_FROM_BOTTOM;
    const unsigned bpp = image->format == NVC67E_FORMAT_R5G6B5 ?
                         sizeof(uint16_t) : sizeof(uint32_t);
    const size_t row_bytes = image->width * bpp;
    const size_t pixels = (size_t)dst_w * dst_h;
    typeof(&render->window[0]) w = &render->window[layer->window];

    if (!read_target(render, image, row_bytes)) {
        /* The GPU writes its render targets back lazily. */
        tegra_gpu_flush_all();
        if (!read_window(render, image, row_bytes)) {
            return;
        }
        render->source = render->buffer;
        render->source_stride = row_bytes;
    }
    if (pixels > w->capacity) {
        w->pixels = g_renew(uint32_t, w->pixels, pixels);
        w->capacity = pixels;
    }
    if (dst_w > render->offsets_capacity) {
        render->offsets = g_renew(uint32_t, render->offsets, dst_w);
        render->offsets_capacity = dst_w;
    }
    /*
     * Nearest-neighbor sampling until the NVDisplay filter is modelled. A
     * step along a line of the output moves along one axis of the surface.
     */
    for (uint32_t x = 0; x < dst_w; x++) {
        uint32_t sample = x * (columns ? src_h : src_w) / dst_w;

        if (columns) {
            sample = image->src_y + (from_bottom ? src_h - 1 - sample : sample);
            render->offsets[x] = sample * render->source_stride;
        } else {
            sample = image->src_x + (from_right ? src_w - 1 - sample : sample);
            render->offsets[x] = sample * bpp;
        }
    }
    render->layer = layer;
    render_split(render, dst_h, render_sample);
    w->width = dst_w;
    w->height = dst_h;
}

/* To tell a new picture from a repeated one. */
static uint64_t picture_hash(DisplaySurface *surface)
{
    size_t words = surface_width(surface) / 2;
    uint64_t hash = 0;

    for (int y = 0; y < surface_height(surface); y++) {
        const uint64_t *row = (const uint64_t *)((uint8_t *)surface_data(surface) +
                                                 (size_t)y * surface_stride(surface));

        for (size_t x = 0; x < words; x++) {
            hash = (hash ^ row[x]) * 0x9e3779b97f4a7c15ULL;
            hash ^= hash >> 29;
        }
    }
    return hash;
}

static void *render_thread(void *opaque)
{
    NvDisplayRender *render = opaque;
    uint64_t hash;

    rcu_register_thread();
    qemu_mutex_lock(&render->lock);
    for (;;) {
        int64_t begin;

        while (!render->queued && !render->quit) {
            qemu_cond_wait(&render->cond, &render->lock);
        }
        if (render->quit) {
            break;
        }
        render->queued = false;
        qemu_mutex_unlock(&render->lock);

        begin = t239_perf_begin();
        for (unsigned i = 0; i < render->count; i++) {
            render_fetch(render, &render->layers[i]);
        }
        t239_perf_end(T239_PERF_FETCH, begin);
        begin = t239_perf_begin();
        memset(surface_data(render->surface), 0,
               (size_t)surface_stride(render->surface) * surface_height(render->surface));
        for (unsigned i = 0; i < render->count; i++) {
            render->layer = &render->layers[i];
            render_split(render, render->height, compose_window);
        }
        t239_perf_end(T239_PERF_COMPOSE, begin);
        hash = picture_hash(render->surface);
        render->changed = hash != render->hash;
        render->hash = hash;
        if (render->changed) {
            t239_perf_end(T239_PERF_CHANGED, t239_perf_begin());
        }
        qemu_bh_schedule(render->done);
        qemu_mutex_lock(&render->lock);
    }
    qemu_mutex_unlock(&render->lock);
    rcu_unregister_thread();
    return NULL;
}

/* Main loop: show the finished picture. */
static void render_done(void *opaque)
{
    T239NvDisplayState *s = opaque;
    DisplaySurface *surface = s->render.surface;
    DisplaySurface *shown = qemu_console_surface(s->console);
    int64_t begin = t239_perf_begin();

    s->render.busy = false;
    if (s->scanout_visible && surface_width(shown) == surface_width(surface) &&
        surface_height(shown) == surface_height(surface) &&
        surface_stride(shown) == surface_stride(surface)) {
        memcpy(surface_data(shown), surface_data(surface),
               (size_t)surface_stride(surface) * surface_height(surface));
    } else {
        s->render.surface = NULL;
        dpy_gfx_replace_surface(s->console, surface);
        s->scanout_visible = true;
    }
    if (s->render.changed) {
        s->frame_count++;
    }
    dpy_gfx_update_full(s->console);
    graphic_hw_update_done(s->console);
    t239_perf_end(T239_PERF_SHOW, begin);
    if (s->scanout_dirty) {
        qemu_bh_schedule(s->latch_bh);
    }
}

static void render_picture(T239NvDisplayState *s)
{
    s->scanout_dirty = false;
    s->refresh_tick = 0;
    s->render.busy = render_start(s);
}

/*
 * After an update, once all windows of the frame have latched: while a display
 * is watching, make the picture now instead of when the display asks for it.
 */
static void latch_done(void *opaque)
{
    T239NvDisplayState *s = opaque;

    if (!s->render.busy && s->scanout_dirty && s->watched_ns &&
        qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - s->watched_ns < 100 * SCALE_MS) {
        render_picture(s);
    }
}

/* A display wants the current picture. */
static void nvdisplay_gfx_update(void *opaque)
{
    T239NvDisplayState *s = opaque;

    s->watched_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    if (s->render.busy) {
        return; /* render_done() answers */
    }
    if (s->scanout_dirty || s->refresh_tick >= NVDISP_REFRESH_FRAMES) {
        render_picture(s);
    }
    if (!s->render.busy) {
        graphic_hw_update_done(s->console);
    }
}

static void window_update(T239NvDisplayState *s, NvDisplayWindow *w,
                          const NvDisplayImage *image, AddressSpace *as,
                          bool interlocked)
{
    uint32_t width = image->size & 0xffff;
    uint32_t height = image->size >> 16;
    unsigned channel = w - s->windows + 1;

    if (nvdisp_trace_windows()) {
        uint64_t *last = s->update_key;
        uint64_t key = ((uint64_t)image->handle << 32) ^ image->size ^
                       ((uint64_t)image->format << 56) ^ image->offset;
        if (channel - 1 < T239_NUM_WINDOWS && last[channel - 1] != key) {
            last[channel - 1] = key;
            qemu_log_mask(LOG_UNIMP, "t239-nvdisplay: window %u update handle 0x%x"
                          " size 0x%x format 0x%x offset 0x%x owner %u\n",
                          channel - 1, image->handle, image->size, image->format,
                          image->offset, w->owner);
        }
    }
    w->reload = false;
    if (!image->handle || !width || !height) {
        w->scanout.as = NULL;
        w->width = w->height = 0;
    } else {
        window_resolve(s, w, image, as);
    }
    /* The hardware latches and releases every update, displayable or not: the
     * driver counts the releases, so a missing one stalls all later frames. */
    window_present(s, w, image, as, interlocked);
}

/* Whether what the armed update waits for has happened, usually that the GPU drew the image. */
static bool window_acquired(T239NvDisplayState *s, NvDisplayWindow *w)
{
    const NvDisplayImage *image = &w->latch;
    uint64_t offset = (image->acquire_ctl & 0xff) * WIN_SEM_SIZEOF;
    uint64_t base, limit;
    uint32_t value;

    if (!image->acquire_handle ||
        !resolve_ctxdma(s, w->latch_as, image->acquire_handle, w - s->windows + 1,
                        &base, &limit, NULL) ||
        offset + 3 > limit - base || !dma_read32(w->latch_as, base + offset, &value)) {
        return true;
    }
    return (int32_t)(value - image->acquire_value) >= 0;
}

/* T239_TRACE_WINDOWS: when updates arrive and latch, and whether their fence is reached. */
static void trace_update(T239NvDisplayState *s, NvDisplayWindow *w, const char *what,
                         const NvDisplayImage *image, AddressSpace *as)
{
    uint64_t base = 0, limit = 0;
    uint32_t value = 0;

    if (!nvdisp_trace_windows()) {
        return;
    }
    if (image && image->acquire_handle &&
        resolve_ctxdma(s, as, image->acquire_handle, w - s->windows + 1, &base, &limit, NULL)) {
        base += (image->acquire_ctl & 0xff) * WIN_SEM_SIZEOF;
        dma_read32(as, base, &value);
    }
    qemu_log("t239-nvdisplay: %" PRId64 " us: window %u %s handle 0x%x fence 0x%" PRIx64
             " at %u of %u, armed %d held %u\n",
             qemu_clock_get_us(QEMU_CLOCK_VIRTUAL), (unsigned)(w - s->windows), what,
             image ? image->handle : 0, base, value, image ? image->acquire_value : 0,
             w->latch_armed, w->num_held);
}

static bool window_latch(T239NvDisplayState *s, NvDisplayWindow *w, bool force)
{
    NvDisplayImage image = w->latch;
    AddressSpace *as = w->latch_as;
    bool interlocked = w->latch_interlocked;

    if (!w->latch_armed || (!force && !window_acquired(s, w))) {
        return false;
    }
    w->latch_armed = w->num_held > 0;
    if (w->latch_armed) {
        w->latch = w->held[0].image;
        w->latch_interlocked = w->held[0].interlocked;
        w->num_held--;
        memmove(w->held, w->held + 1, w->num_held * sizeof(w->held[0]));
    }
    trace_update(s, w, "latches", &image, as);
    window_update(s, w, &image, as, interlocked);
    return true;
}

/*
 * Updates take effect at the next vertical blank after what they wait for,
 * unless they may tear. The channel would stop at a second one until then; here
 * it completes the first, or holds the second if the first still has to wait.
 */
static void window_queue_update(T239NvDisplayState *s, NvDisplayWindow *w,
                                const NvDisplayImage *image, AddressSpace *as,
                                bool interlocked)
{
    trace_update(s, w, "gets", image, as);
    if (!s->frame_period_ns ||
        PRESENT_BEGIN_MODE(w->present_control) != PRESENT_NON_TEARING) {
        while (window_latch(s, w, true)) {
        }
        window_update(s, w, image, as, interlocked);
        return;
    }
    if (w->num_held == MAX_HELD_UPDATES || (w->latch_armed && as != w->latch_as)) {
        while (window_latch(s, w, true)) {
        }
    }
    while (window_latch(s, w, false)) {
    }
    if (w->latch_armed) {
        w->held[w->num_held].image = *image;
        w->held[w->num_held].interlocked = interlocked;
        w->num_held++;
        return;
    }
    w->latch = *image;
    w->latch_as = as;
    w->latch_interlocked = interlocked;
    w->latch_armed = true;
}

static void window_method(T239NvDisplayState *s, NvDisplayWindow *w,
                          AddressSpace *as, uint32_t method, uint32_t data)
{
    NvDisplayImage *image = &w->pending;
    bool interlocked = data & NVC67E_UPDATE_INTERLOCK;

    if (nvdisp_trace_winmeth()) {
        static unsigned n;

        if (n < 200000) {
            n++;
            qemu_log("t239-nvdisplay: win %u method 0x%04x = 0x%08x\n",
                     (unsigned)(w - s->windows), method, data);
        }
    }
    switch (method) {
    case NVC67E_UPDATE:
        if (interlocked && !w->position_interlocked) {
            w->interlocked = *image;
            w->interlocked_as = as;
            break;
        }
        if (interlocked) {
            w->position_interlocked = false;
        }
        window_queue_update(s, w, image, as, interlocked);
        if (data & UPDATE_RELEASE_ELV) {
            raster_release(s, 1u << (w - s->windows));
        }
        break;
    case NVC67E_SET_PRESENT_CONTROL:
        w->present_control = data;
        break;
    case NVC67E_SET_COMPOSITION_CONTROL:
        image->blend.control = data;
        break;
    case NVC67E_SET_COMPOSITION_ALPHA:
        image->blend.alpha = data;
        break;
    case NVC67E_SET_COMPOSITION_FACTORS:
        image->blend.factors = data;
        break;
    case NVC67E_SET_SEMAPHORE_CONTROL:
        image->semaphore_ctl = data;
        break;
    case NVC67E_SET_SEMAPHORE_RELEASE:
        image->semaphore_payload_lo = data;
        break;
    case NVC67E_SET_CONTEXT_DMA_SEMAPHORE:
        image->semaphore_handle = data;
        break;
    case NVC67E_SET_SEMAPHORE_RELEASE_HI:
        image->semaphore_payload_hi = data;
        break;
    case NVC67E_SET_CONTEXT_DMA_ACQ_SEMAPHORE:
        image->acquire_handle = data;
        break;
    case NVC67E_SET_ACQ_SEMAPHORE_CONTROL:
        image->acquire_ctl = data;
        break;
    case NVC67E_SET_ACQ_SEMAPHORE_VALUE:
        image->acquire_value = data;
        break;
    case NVC67E_SET_CONTEXT_DMA_NOTIFIER:
        image->notifier_handle = data;
        break;
    case NVC67E_SET_NOTIFIER_CONTROL:
        image->notifier_ctl = data;
        break;
    case NVC67E_SET_SIZE:
        image->size = data;
        break;
    case NVC67E_SET_STORAGE:
        image->block_height = data & 0xf;
        break;
    case NVC67E_SET_PARAMS:
        image->format = data & 0xff;
        break;
    case NVC67E_SET_PLANAR_STORAGE:
        image->pitch = (data & 0x1fff) << 6;
        break;
    case NVC67E_SET_CONTEXT_DMA_ISO:
        image->handle = data;
        break;
    case NVC67E_SET_OFFSET:
        image->offset = data;
        break;
    case NVC67E_SET_SCAN_DIRECTION:
        image->scan_direction = data & (SCAN_FROM_RIGHT | SCAN_FROM_BOTTOM |
                                        SCAN_COLUMNS);
        break;
    case NVC67E_SET_POINT_IN:
        image->input_point = data;
        break;
    case NVC67E_SET_SIZE_IN:
        image->input_size = data;
        break;
    case NVC67E_SET_SIZE_OUT:
        image->output_size = data;
        break;
    default:
        break;
    }
}

static void immediate_method(T239NvDisplayState *s, NvDisplayWindow *w,
                             uint32_t method, uint32_t data)
{
    if (nvdisp_trace_winmeth()) {
        qemu_log("t239-nvdisplay: winim %u method 0x%04x = 0x%08x\n",
                 (unsigned)(w - s->windows), method, data);
    }
    switch (method) {
    case NVC67B_SET_POINT_OUT:
        w->pending_position = data;
        break;
    case NVC67B_UPDATE:
        if (!(data & NVC67B_UPDATE_INTERLOCK)) {
            w->position = w->pending_position;
            s->scanout_dirty = true;
        } else {
            w->interlocked_position = w->pending_position;
            if (w->interlocked_as) {
                window_queue_update(s, w, &w->interlocked, w->interlocked_as, true);
                w->interlocked_as = NULL;
            } else {
                w->position_interlocked = true;
            }
        }
        break;
    default:
        break;
    }
}

static AddressSpace *pushbuffer_as(T239NvDisplayState *s, uint64_t addr)
{
    uint32_t data;

    if (s->pb_device < s->num_dma_devices &&
        dma_read32(&s->dma_as[s->pb_device], addr, &data)) {
        return &s->dma_as[s->pb_device];
    }

    for (uint32_t d = 0; d < s->num_dma_devices; d++) {
        if (d != s->pb_device && dma_read32(&s->dma_as[d], addr, &data)) {
            s->pb_device = d;
            return &s->dma_as[d];
        }
    }
    return NULL;
}

/* Execute a bounded 4 KiB display DMA pushbuffer. GET and PUT are byte
 * offsets. A JUMP to an earlier offset permits a ring to wrap. */
static void channel_methods(T239NvDisplayState *s, int channel,
                            uint32_t get, uint32_t put)
{
    bool core = channel < 0;
    bool immediate = channel >= NUM_WIN;
    hwaddr pb_reg = core ? FE_PBBASE_CORE :
                    immediate ? FE_PBBASE_WINIM(channel - NUM_WIN) :
                    FE_PBBASE_WIN(channel);
    NvDisplayWindow *w = core ? NULL : &s->windows[channel % NUM_WIN];
    uint64_t pb = (uint64_t)(s->regs[pb_reg / 4] >> 4) << 12;
    const char *name = core ? "core" : immediate ? "winim" : "win";
    uint32_t off = get;
    unsigned words = 0;
    AddressSpace *as;

    if (get == put || !pb || get >= PUSHBUFFER_SIZE ||
        put >= PUSHBUFFER_SIZE || ((get | put) & 3)) {
        return;
    }

    as = pushbuffer_as(s, pb + off);
    if (!as) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "t239-nvdisplay: %s pushbuffer 0x%" PRIx64
                      "+0x%x unreadable\n", name, pb, off);
        return;
    }
    if (!s->pb_device_logged) {
        s->pb_device_logged = true;
        qemu_log_mask(LOG_UNIMP, "t239-nvdisplay: %s pushbuffer 0x%" PRIx64
                      " read through device %u\n",
                      name, pb, s->dma_devices[s->pb_device]);
    }

    while (off != put && words < PUSHBUFFER_SIZE / 4) {
        uint32_t hdr, count, method, op;

        if (off >= PUSHBUFFER_SIZE || !dma_read32(as, pb + off, &hdr)) {
            return;
        }
        off += 4;
        words++;
        op = hdr >> 29;
        count = (hdr >> 18) & 0x3ff;
        method = hdr & 0x3ffc;

        if (op == 1) {
            off = hdr & 0xffc;
            continue;
        }
        if (op != 0 && op != 2) {
            return;
        }

        for (uint32_t i = 0; i < count; i++, off += 4, words++) {
            uint32_t data, m = op == 2 ? method : method + i * 4;

            if (off == put || off >= PUSHBUFFER_SIZE ||
                words >= PUSHBUFFER_SIZE / 4 ||
                !dma_read32(as, pb + off, &data)) {
                return;
            }
            if (s->method_logs < MAX_METHOD_LOGS) {
                s->method_logs++;
                qemu_log_mask(LOG_UNIMP, "t239-nvdisplay: %s [0x%04x] = 0x%08x\n",
                              name, m, data);
            }
            if (core) {
                core_method(s, as, m, data);
            } else if (immediate) {
                immediate_method(s, w, m, data);
            } else {
                window_method(s, w, as, m, data);
            }
        }
    }
}

static void set_state(T239NvDisplayState *s, hwaddr status, uint32_t state)
{
    uint32_t *r = &s->regs[status / 4];

    *r = (*r & ~(0x1fu << STATE_SHIFT)) | (state << STATE_SHIFT);
}

/* Returns true if the write was a channel control register. */
static bool chnctl_write(T239NvDisplayState *s, hwaddr off, uint32_t v)
{
    bool alloc = v & CHNCTL_ALLOCATE;
    hwaddr status;
    uint32_t state;
    const char *kind;
    unsigned idx = 0;

    if (off == FE_CHNCTL_CORE) {
        kind = "core";
        status = FE_CHNSTATUS_CORE;
        state = alloc ? CORE_STATE_IDLE : CORE_STATE_DEALLOC;
    } else if (off >= FE_CHNCTL_WIN(0) && off < FE_CHNCTL_WIN(NUM_WIN)) {
        idx = (off - FE_CHNCTL_WIN(0)) / 4;
        kind = "win";
        status = FE_CHNSTATUS_WIN(idx);
        state = !alloc ? WIN_STATE_DEALLOC :
                (v & CHNCTL_WIN_CONNECT) ? WIN_STATE_IDLE : WIN_STATE_UNCONNECTED;
    } else if (off >= FE_CHNCTL_WINIM(0) && off < FE_CHNCTL_WINIM(NUM_WIN)) {
        idx = (off - FE_CHNCTL_WINIM(0)) / 4;
        kind = "winim";
        status = FE_CHNSTATUS_WINIM(idx);
        state = alloc ? WIN_STATE_IDLE : WIN_STATE_DEALLOC;
    } else if (off >= FE_CHNCTL_CURS(0) && off < FE_CHNCTL_CURS(NUM_CURS)) {
        idx = (off - FE_CHNCTL_CURS(0)) / 4;
        kind = "curs";
        status = FE_CHNSTATUS_CURS(idx);
        state = alloc ? CURS_STATE_IDLE : 0;
    } else {
        return false;
    }

    s->regs[off / 4] = v;
    set_state(s, status, state);
    if (idx < T239_NUM_WINDOWS && off == FE_CHNCTL_WIN(idx) && !alloc) {
        NvDisplayWindow *w = &s->windows[idx];

        g_free(w->pixels);
        *w = (NvDisplayWindow){
            .pending_owner = w->pending_owner,
            .owner = w->owner,
            .pending.blend = default_blend,
        };
        s->scanout_dirty = true;
    }
    qemu_log_mask(LOG_UNIMP, "t239-nvdisplay: %s channel %u ctl 0x%08x -> state 0x%x\n",
                  kind, idx, v, state);
    return true;
}

/* Returns true if the write was a channel's PUT pointer. */
static bool user_put_write(T239NvDisplayState *s, hwaddr off, uint32_t v)
{
    hwaddr base;

    if (off >= USER_CORE && off < USER_CORE + 0x1000) {
        base = USER_CORE;
    } else if (off >= USER_WIN_BASE && off < USER_WIN_BASE + 2 * NUM_WIN * 0x1000) {
        base = off & ~(hwaddr)0xfff;
    } else if (off >= USER_CURS_BASE && off < USER_CURS_BASE + NUM_CURS * 0x1000) {
        base = off & ~(hwaddr)0xfff;
    } else {
        return false;
    }
    if (off - base != USER_PUT) {
        return false;
    }

    if (base == USER_CORE) {
        channel_methods(s, -1, s->regs[(base + USER_GET) / 4], v);
    } else if (base >= USER_WIN_BASE && base < USER_WIN_BASE + 2 * NUM_WIN * 0x1000) {
        unsigned channel = (base - USER_WIN_BASE) / 0x1000;

        if (channel % NUM_WIN < T239_NUM_WINDOWS) {
            channel_methods(s, channel, s->regs[(base + USER_GET) / 4], v);
        }
    }
    if (base == USER_CORE && nvdisp_trace_windows()) {
        s->trace_reads = 64;
    }
    s->regs[(base + USER_PUT) / 4] = v;
    s->regs[(base + USER_GET) / 4] = v;
    if (s->put_logs < MAX_PUT_LOGS) {
        s->put_logs++;
        qemu_log_mask(LOG_UNIMP, "t239-nvdisplay: channel user area 0x%06" HWADDR_PRIx
                      " PUT = 0x%08x\n", base + 0x610000, v);
    }
    return true;
}

static uint64_t t239_nvdisplay_read(void *opaque, hwaddr off, unsigned size)
{
    T239NvDisplayState *s = opaque;
    uint32_t v = s->regs[off / 4];

    if (s->trace_reads) {
        s->trace_reads--;
        qemu_log_mask(LOG_UNIMP, "t239-nvdisplay: read 0x%05" HWADDR_PRIx
                      " (PDISP 0x%06" HWADDR_PRIx ") = 0x%08x\n", off, off + 0x610000, v);
        set_bit(off / 4, s->read_seen);
    } else if (!test_and_set_bit(off / 4, s->read_seen)) {
        qemu_log_mask(LOG_UNIMP, "t239-nvdisplay: first read of 0x%05" HWADDR_PRIx
                      " (PDISP 0x%06" HWADDR_PRIx ") = 0x%08x\n", off, off + 0x610000, v);
    }
    return v;
}

static void t239_nvdisplay_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    T239NvDisplayState *s = opaque;

    if (chnctl_write(s, off, v) || user_put_write(s, off, v)) {
        return;
    }

    switch (off) {
    case FE_EVT_HEAD0:
    case FE_EVT_AWAKEN_WIN:
    case FE_EVT_CTRL_DISP:
        s->regs[off / 4] &= ~v;
        update_irq(s);
        return;
    case FE_SUPERVISOR_MAIN:
        if (s->supervisor_logs < 64) {
            s->supervisor_logs++;
            qemu_log_mask(LOG_UNIMP, "t239-nvdisplay: supervisor restart 0x%08x (stage %u)\n",
                          (uint32_t)v, s->supervisor_stage);
        }
        if (v & SUPERVISOR_RESTART) {
            supervisor_restart(s);
        }
        return;
    case FE_INTR_MASK_HEAD0:
    case FE_INTR_MASK_CTRL:
    case FE_INTR_EN_HEAD0:
    case FE_INTR_EN_CTRL:
        s->regs[off / 4] = v;
        update_irq(s);
        return;
    case FE_INTR_STAT_HEAD0:
    case FE_INTR_STAT_CTRL:
    case FE_INTR_DISPATCH:
        return;
    default:
        break;
    }

    if (s->regs[off / 4] != v && s->write_logs < MAX_WRITE_LOGS) {
        s->write_logs++;
        qemu_log_mask(LOG_UNIMP, "t239-nvdisplay: write 0x%05" HWADDR_PRIx
                      " (PDISP 0x%06" HWADDR_PRIx ") = 0x%08x\n", off, off + 0x610000, (uint32_t)v);
    }
    s->regs[off / 4] = v;
}

static const MemoryRegionOps t239_nvdisplay_ops = {
    .read = t239_nvdisplay_read,
    .write = t239_nvdisplay_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void t239_nvdisplay_reset(DeviceState *dev)
{
    T239NvDisplayState *s = T239_NVDISPLAY(dev);
    memset(s->regs, 0, NVDISP_SIZE);
    s->core_notifier_handle = 0;
    s->core_notifier_ctl = 0;
    s->supervisor_stage = 0;
    s->pb_device = UINT32_MAX;
    s->pending_viewport = 0;
    s->viewport = 0;
    s->pending_pixel_clock = 0;
    s->pending_raster_size = 0;
    s->raster_extend = 0;
    s->frame_period_ns = 0;
    s->raster_stalled = false;
    s->release_pending = false;
    s->release_windows = 0;
    s->stall_limit_ns = 0;
    timer_del(s->vblank_timer);
    for (unsigned i = 0; i < T239_NUM_WINDOWS; i++) {
        g_free(s->windows[i].pixels);
        s->windows[i] = (NvDisplayWindow){ .pending.blend = default_blend };
    }
    s->scanout_dirty = true;
    clear_scanout(s);
    reset_caps(s->regs);
    for (uint32_t i = 0; i + 1 < s->num_init; i += 2) {
        if (s->init[i] < NVDISP_SIZE) {
            s->regs[s->init[i] / 4] = s->init[i + 1];
        }
    }
    /*
     * A mode the bootloader left armed on head 0 (see "init") keeps
     * running: start its frame timer as if an UPDATE had applied it.
     */
    {
        const uint32_t *armed = &s->regs[CORE_STATE_ARMED / 4];

        s->pending_pixel_clock = armed[NVC67D_HEAD0_PIXEL_CLOCK / 4];
        s->pending_raster_size = armed[NVC67D_HEAD0_RASTER_SIZE / 4];
        s->pending_viewport = armed[NVC67D_HEAD0_VIEWPORT_SIZE_IN / 4] & 0x7fff7fff;
        s->viewport = s->pending_viewport;
        update_frame_period(s);
    }
    update_irq(s);
}

static const GraphicHwOps t239_nvdisplay_gfx_ops = {
    .gfx_update = nvdisplay_gfx_update,
    .gfx_update_async = true,
};

static void t239_nvdisplay_realize(DeviceState *dev, Error **errp)
{
    T239NvDisplayState *s = T239_NVDISPLAY(dev);

    if (s->smmu) {
        uint32_t d;

        s->dma_as = g_new0(AddressSpace, s->num_dma_devices);
        for (d = 0; d < s->num_dma_devices; d++) {
            address_space_init(&s->dma_as[d], t239_smmu_dma_region(s->smmu, s->dma_devices[d]),
                               "t239-nvdisplay-dma");
        }
    } else {
        s->num_dma_devices = 0;
    }
    s->regs = g_new0(uint32_t, NVDISP_SIZE / 4);
    s->read_seen = bitmap_new(NVDISP_SIZE / 4);
    memory_region_init_io(&s->iomem, OBJECT(dev), &t239_nvdisplay_ops, s,
                          "t239-nvdisplay", NVDISP_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq);
    s->vblank_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, vblank_tick, s);
    s->console = graphic_console_init(dev, 0, &t239_nvdisplay_gfx_ops, s);
    qemu_mutex_init(&s->render.lock);
    qemu_cond_init(&s->render.cond);
    qemu_sem_init(&s->render.helped, 0);
    s->render.helpers = g_thread_pool_new(render_helper, &s->render, RENDER_THREADS - 1,
                                          FALSE, NULL);
    s->render.done = qemu_bh_new(render_done, s);
    s->latch_bh = qemu_bh_new(latch_done, s);
    qemu_thread_create(&s->render.thread, "t239-scanout", render_thread, &s->render,
                       QEMU_THREAD_JOINABLE);
}

static void t239_nvdisplay_finalize(Object *obj)
{
    T239NvDisplayState *s = T239_NVDISPLAY(obj);

    for (uint32_t d = 0; s->dma_as && d < s->num_dma_devices; d++) {
        address_space_destroy(&s->dma_as[d]);
    }
    g_free(s->dma_as);
    g_free(s->regs);
    g_free(s->read_seen);
    if (s->render.done) {
        qemu_mutex_lock(&s->render.lock);
        s->render.quit = true;
        qemu_cond_signal(&s->render.cond);
        qemu_mutex_unlock(&s->render.lock);
        qemu_thread_join(&s->render.thread);
        qemu_bh_delete(s->render.done);
        qemu_bh_delete(s->latch_bh);
        g_thread_pool_free(s->render.helpers, FALSE, TRUE);
        qemu_sem_destroy(&s->render.helped);
        qemu_mutex_destroy(&s->render.lock);
        qemu_cond_destroy(&s->render.cond);
        if (s->render.surface) {
            qemu_free_displaysurface(s->render.surface);
        }
        g_free(s->render.buffer);
        g_free(s->render.offsets);
        for (unsigned i = 0; i < T239_NUM_WINDOWS; i++) {
            g_free(s->render.window[i].pixels);
        }
    }
    if (s->vblank_timer) {
        timer_del(s->vblank_timer);
        timer_free(s->vblank_timer);
    }
    for (unsigned i = 0; i < T239_NUM_WINDOWS; i++) {
        g_free(s->windows[i].pixels);
    }
}

static Property t239_nvdisplay_props[] = {
    DEFINE_PROP_ARRAY("init", T239NvDisplayState, num_init, init, qdev_prop_uint32, uint32_t),
    DEFINE_PROP_LINK("smmu", T239NvDisplayState, smmu, TYPE_DEVICE, DeviceState *),
    DEFINE_PROP_BOOL("panel-clockwise", T239NvDisplayState, panel_clockwise, false),
    DEFINE_PROP_ARRAY("dma-devices", T239NvDisplayState, num_dma_devices, dma_devices,
                      qdev_prop_uint32, uint32_t),
    DEFINE_PROP_END_OF_LIST(),
};

static int32_t as_to_index(T239NvDisplayState *s, AddressSpace *as)
{
    for (uint32_t d = 0; as && s->dma_as && d < s->num_dma_devices; d++) {
        if (as == &s->dma_as[d]) {
            return d;
        }
    }
    return -1;
}

static AddressSpace *index_to_as(T239NvDisplayState *s, int32_t idx)
{
    if (idx < 0 || !s->dma_as || (uint32_t)idx >= s->num_dma_devices) {
        return NULL;
    }
    return &s->dma_as[idx];
}

static int t239_nvdisplay_pre_save(void *opaque)
{
    T239NvDisplayState *s = opaque;

    for (unsigned i = 0; i < T239_NUM_WINDOWS; i++) {
        s->interlocked_as_idx[i] = as_to_index(s, s->windows[i].interlocked_as);
        s->windows[i].latch_as_idx = as_to_index(s, s->windows[i].latch_as);
    }
    s->core_as_idx = as_to_index(s, s->core_as);
    s->supervisor_as_idx = as_to_index(s, s->supervisor_as);
    return 0;
}

static int t239_nvdisplay_post_load(void *opaque, int version_id)
{
    T239NvDisplayState *s = opaque;

    /* -1 means "unset"; any other index must resolve to a DMA address space. */
    for (unsigned i = 0; i < T239_NUM_WINDOWS; i++) {
        s->windows[i].interlocked_as = index_to_as(s, s->interlocked_as_idx[i]);
        if (s->windows[i].latch_armed) {
            s->windows[i].latch_as = index_to_as(s, s->windows[i].latch_as_idx);
            s->windows[i].latch_armed = s->windows[i].latch_as;
        }
        if (s->interlocked_as_idx[i] >= 0 && !s->windows[i].interlocked_as) {
            error_report("t239-nvdisplay: bad interlocked_as_idx[%u] = %d", i,
                         s->interlocked_as_idx[i]);
            return -EINVAL;
        }
    }
    s->core_as = index_to_as(s, s->core_as_idx);
    s->supervisor_as = index_to_as(s, s->supervisor_as_idx);
    if ((s->core_as_idx >= 0 && !s->core_as) ||
        (s->supervisor_as_idx >= 0 && !s->supervisor_as)) {
        error_report("t239-nvdisplay: bad core/supervisor as idx %d/%d",
                     s->core_as_idx, s->supervisor_as_idx);
        return -EINVAL;
    }
    /* The shown image is not migrated: assume the last programmed one. */
    for (unsigned i = 0; i < T239_NUM_WINDOWS; i++) {
        NvDisplayWindow *w = &s->windows[i];

        g_free(w->pixels);
        w->pixels = NULL;
        w->scanout.as = NULL;
        w->reload = w->width && w->pending.handle && s->core_as;
        if (nvdisp_trace_windows()) {
            qemu_log_mask(LOG_UNIMP, "t239-nvdisplay: loaded window %u %ux%u handle 0x%x"
                          " offset 0x%x size 0x%x format 0x%x pitch 0x%x bh 0x%x\n",
                          i, w->width, w->height, w->pending.handle, w->pending.offset,
                          w->pending.size, w->pending.format, w->pending.pitch,
                          w->pending.block_height);
        }
    }
    /* The console surface is not migrated: rebuild it from the windows. */
    s->scanout_visible = false;
    s->scanout_dirty = true;
    /* The rate follows from registers; older snapshots saved a wrong one. */
    s->raster_extend = s->regs[HEAD_RASTER_UPDATE(0) / 4] & ~HEAD_RASTER_UPDATE_PENDING;
    update_frame_period(s);
    update_irq(s);
    return 0;
}

static int t239_nvdisplay_window_pre_save(void *opaque)
{
    NvDisplayWindow *w = opaque;

    w->pixels_bytes = 0;
    return 0;
}

static int t239_nvdisplay_window_pre_load(void *opaque)
{
    NvDisplayWindow *w = opaque;

    /* VBUFFER_ALLOC allocates a fresh buffer: drop the live one first. */
    g_free(w->pixels);
    w->pixels = NULL;
    w->latch_armed = false;
    w->num_held = 0;
    return 0;
}

static int t239_nvdisplay_window_post_load(void *opaque, int version_id)
{
    NvDisplayWindow *w = opaque;

    if (w->pixels_bytes > (uint64_t)NVDISP_MAX_DIMENSION * NVDISP_MAX_DIMENSION *
                          sizeof(uint32_t)) {
        error_report("t239-nvdisplay: window pixel buffer too large (%u bytes)",
                     w->pixels_bytes);
        return -EINVAL;
    }
    /* Snapshots hold either 0 or width * height * 4. */
    if (w->pixels_bytes &&
        w->pixels_bytes != (uint64_t)w->width * w->height * sizeof(uint32_t)) {
        error_report("t239-nvdisplay: window pixel size %u does not match %ux%u",
                     w->pixels_bytes, w->width, w->height);
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_t239_nvdisplay_blend = {
    .name = "t239-nvdisplay-blend",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(control, NvDisplayBlend),
        VMSTATE_UINT32(alpha, NvDisplayBlend),
        VMSTATE_UINT32(factors, NvDisplayBlend),
        VMSTATE_END_OF_LIST()
    },
};

static int t239_nvdisplay_image_pre_load(void *opaque)
{
    NvDisplayImage *image = opaque;

    image->scan_direction = 0;
    image->acquire_handle = 0;
    return 0;
}

static bool t239_nvdisplay_scan_direction_needed(void *opaque)
{
    NvDisplayImage *image = opaque;

    return image->scan_direction != 0;
}

static const VMStateDescription vmstate_t239_nvdisplay_scan_direction = {
    .name = "t239-nvdisplay-image/scan-direction",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = t239_nvdisplay_scan_direction_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(scan_direction, NvDisplayImage),
        VMSTATE_END_OF_LIST()
    },
};

static bool t239_nvdisplay_acquire_needed(void *opaque)
{
    NvDisplayImage *image = opaque;

    return image->acquire_handle;
}

static const VMStateDescription vmstate_t239_nvdisplay_acquire = {
    .name = "t239-nvdisplay-image/acquire",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = t239_nvdisplay_acquire_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(acquire_handle, NvDisplayImage),
        VMSTATE_UINT32(acquire_ctl, NvDisplayImage),
        VMSTATE_UINT32(acquire_value, NvDisplayImage),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_t239_nvdisplay_image = {
    .name = "t239-nvdisplay-image",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_load = t239_nvdisplay_image_pre_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(handle, NvDisplayImage),
        VMSTATE_UINT32(offset, NvDisplayImage),
        VMSTATE_UINT32(size, NvDisplayImage),
        VMSTATE_UINT32(pitch, NvDisplayImage),
        VMSTATE_UINT32(block_height, NvDisplayImage),
        VMSTATE_UINT32(format, NvDisplayImage),
        VMSTATE_UINT32(input_point, NvDisplayImage),
        VMSTATE_UINT32(input_size, NvDisplayImage),
        VMSTATE_UINT32(output_size, NvDisplayImage),
        VMSTATE_UINT32(semaphore_handle, NvDisplayImage),
        VMSTATE_UINT32(semaphore_ctl, NvDisplayImage),
        VMSTATE_UINT32(semaphore_payload_lo, NvDisplayImage),
        VMSTATE_UINT32(semaphore_payload_hi, NvDisplayImage),
        VMSTATE_UINT32(notifier_handle, NvDisplayImage),
        VMSTATE_UINT32(notifier_ctl, NvDisplayImage),
        VMSTATE_STRUCT(blend, NvDisplayImage, 1, vmstate_t239_nvdisplay_blend, NvDisplayBlend),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_t239_nvdisplay_scan_direction,
        &vmstate_t239_nvdisplay_acquire,
        NULL
    },
};

static bool t239_nvdisplay_latch_needed(void *opaque)
{
    NvDisplayWindow *w = opaque;

    return w->latch_armed;
}

static const VMStateDescription vmstate_t239_nvdisplay_latch = {
    .name = "t239-nvdisplay-window/latch",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = t239_nvdisplay_latch_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(latch_armed, NvDisplayWindow),
        VMSTATE_BOOL(latch_interlocked, NvDisplayWindow),
        VMSTATE_INT32(latch_as_idx, NvDisplayWindow),
        VMSTATE_STRUCT(latch, NvDisplayWindow, 1, vmstate_t239_nvdisplay_image, NvDisplayImage),
        VMSTATE_END_OF_LIST()
    },
};

static bool t239_nvdisplay_held_needed(void *opaque)
{
    NvDisplayWindow *w = opaque;

    return w->num_held;
}

static const VMStateDescription vmstate_t239_nvdisplay_update = {
    .name = "t239-nvdisplay-update",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(image, NvDisplayUpdate, 1, vmstate_t239_nvdisplay_image, NvDisplayImage),
        VMSTATE_BOOL(interlocked, NvDisplayUpdate),
        VMSTATE_END_OF_LIST()
    },
};

static bool t239_nvdisplay_held_valid(void *opaque, int version_id)
{
    NvDisplayWindow *w = opaque;

    return w->num_held <= MAX_HELD_UPDATES;
}

static const VMStateDescription vmstate_t239_nvdisplay_held = {
    .name = "t239-nvdisplay-window/held",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = t239_nvdisplay_held_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(num_held, NvDisplayWindow),
        VMSTATE_VALIDATE("held updates", t239_nvdisplay_held_valid),
        VMSTATE_STRUCT_ARRAY(held, NvDisplayWindow, MAX_HELD_UPDATES, 1,
                             vmstate_t239_nvdisplay_update, NvDisplayUpdate),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_t239_nvdisplay_window = {
    .name = "t239-nvdisplay-window",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = t239_nvdisplay_window_pre_save,
    .pre_load = t239_nvdisplay_window_pre_load,
    .post_load = t239_nvdisplay_window_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(pending, NvDisplayWindow, 1, vmstate_t239_nvdisplay_image, NvDisplayImage),
        VMSTATE_STRUCT(interlocked, NvDisplayWindow, 1, vmstate_t239_nvdisplay_image,
                       NvDisplayImage),
        VMSTATE_UINT32(pending_position, NvDisplayWindow),
        VMSTATE_UINT32(position, NvDisplayWindow),
        VMSTATE_UINT32(interlocked_position, NvDisplayWindow),
        VMSTATE_BOOL(position_interlocked, NvDisplayWindow),
        VMSTATE_UINT8(pending_owner, NvDisplayWindow),
        VMSTATE_UINT8(owner, NvDisplayWindow),
        VMSTATE_STRUCT(blend, NvDisplayWindow, 1, vmstate_t239_nvdisplay_blend, NvDisplayBlend),
        VMSTATE_UINT16(presentations, NvDisplayWindow),
        VMSTATE_UINT32(width, NvDisplayWindow),
        VMSTATE_UINT32(height, NvDisplayWindow),
        VMSTATE_UINT32(pixels_bytes, NvDisplayWindow),
        VMSTATE_VBUFFER_ALLOC_UINT32(pixels, NvDisplayWindow, 1, NULL, pixels_bytes),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_t239_nvdisplay_latch,
        &vmstate_t239_nvdisplay_held,
        NULL
    },
};

static bool t239_nvdisplay_stall_needed(void *opaque)
{
    T239NvDisplayState *s = opaque;

    return s->raster_stalled || s->release_pending;
}

static const VMStateDescription vmstate_t239_nvdisplay_stall = {
    .name = "t239-nvdisplay/stall",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = t239_nvdisplay_stall_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(raster_stalled, T239NvDisplayState),
        VMSTATE_BOOL(release_pending, T239NvDisplayState),
        VMSTATE_UINT32(release_windows, T239NvDisplayState),
        VMSTATE_INT64(stall_limit_ns, T239NvDisplayState),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_t239_nvdisplay = {
    .name = "t239-nvdisplay",
    .version_id = 2,
    .minimum_version_id = 2,
    .pre_save = t239_nvdisplay_pre_save,
    .post_load = t239_nvdisplay_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BUFFER_POINTER_UNSAFE(regs, T239NvDisplayState, 0, NVDISP_SIZE),
        VMSTATE_STRUCT_ARRAY(windows, T239NvDisplayState, T239_NUM_WINDOWS, 1,
                             vmstate_t239_nvdisplay_window, NvDisplayWindow),
        VMSTATE_UINT32(pending_viewport, T239NvDisplayState),
        VMSTATE_UINT32(viewport, T239NvDisplayState),
        VMSTATE_UINT32(pending_pixel_clock, T239NvDisplayState),
        VMSTATE_UINT32(pending_raster_size, T239NvDisplayState),
        VMSTATE_UINT64(frame_period_ns, T239NvDisplayState),
        VMSTATE_TIMER_PTR(vblank_timer, T239NvDisplayState),
        VMSTATE_UINT8_ARRAY(rg_sem_fired, T239NvDisplayState, T239_NUM_HEADS),
        VMSTATE_UINT32(pb_device, T239NvDisplayState),
        VMSTATE_UINT32(core_notifier_handle, T239NvDisplayState),
        VMSTATE_UINT32(core_notifier_ctl, T239NvDisplayState),
        VMSTATE_UINT32(supervisor_stage, T239NvDisplayState),
        VMSTATE_UINT32_ARRAY(supervisor_heads, T239NvDisplayState, T239_NUM_HEADS),
        VMSTATE_UINT32(supervisor_update, T239NvDisplayState),
        VMSTATE_UINT32(supervisor_notifier_handle, T239NvDisplayState),
        VMSTATE_UINT32(supervisor_notifier_ctl, T239NvDisplayState),
        VMSTATE_INT32_ARRAY(interlocked_as_idx, T239NvDisplayState, T239_NUM_WINDOWS),
        VMSTATE_INT32(core_as_idx, T239NvDisplayState),
        VMSTATE_INT32(supervisor_as_idx, T239NvDisplayState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_t239_nvdisplay_stall,
        NULL
    },
};

static void get_frame_count(Object *obj, Visitor *v, const char *name,
                            void *opaque, Error **errp)
{
    visit_type_uint32(v, name, &T239_NVDISPLAY(obj)->frame_count, errp);
}

static void t239_nvdisplay_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    object_class_property_add(klass, "frame-count", "uint32", get_frame_count,
                              NULL, NULL, NULL);
    dc->realize = t239_nvdisplay_realize;
    dc->reset = t239_nvdisplay_reset;
    device_class_set_props(dc, t239_nvdisplay_props);
    dc->desc = "T239 NVDisplay front end";
    dc->vmsd = &vmstate_t239_nvdisplay;
}

static const TypeInfo t239_nvdisplay_info = {
    .name = TYPE_T239_NVDISPLAY,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(T239NvDisplayState),
    .instance_finalize = t239_nvdisplay_finalize,
    .class_init = t239_nvdisplay_class_init,
};

static void t239_nvdisplay_register_types(void)
{
    type_register_static(&t239_nvdisplay_info);
}

type_init(t239_nvdisplay_register_types)
