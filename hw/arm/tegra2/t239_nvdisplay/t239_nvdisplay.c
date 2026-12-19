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
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/sysbus.h"
#include "hw/qdev-properties.h"
#include "exec/address-spaces.h"
#include "sysemu/dma.h"
#include "ui/console.h"
#include "tegra_block_linear.h"
#include "t239_nvdisplay.h"
#include "../t239_smmu/t239_smmu.h"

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

/*
 * Core channel pushbuffer, written before the core channel is allocated.
 * Not in the published headers; decoded from vi2's writes (0x00e2c213):
 * bits 31:4 hold the pushbuffer's device address >> 12, bits 3:0 flags.
 */
#define FE_PBBASE_CORE       PDISP(0x610b24)
#define FE_PBBASE_WIN(i)     PDISP(0x610b34 + (i) * 0x10)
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

typedef struct NvDisplayWindow {
    uint32_t handle;
    uint32_t offset;
    uint32_t size;
    uint32_t pitch;
    uint32_t block_height;
    uint32_t format;
    uint32_t input_point;
    uint32_t input_size;
    uint32_t output_size;
} NvDisplayWindow;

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
    unsigned trace_reads;     /* log every read for a while after a core PUT */
    unsigned ctxdma_logs;
    QemuConsole *console;
    NvDisplayWindow window;
    uint8_t *scanout_buffer;
    size_t scanout_buffer_size;
    bool scanout_visible;
    unsigned update_logs;
    bool pb_device_logged;
    uint32_t pb_device;       /* index of the candidate that reads the pushbuffer */

    /* Core channel state latched from its methods. */
    uint32_t core_notifier_handle;
    uint32_t core_notifier_ctl;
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
#define NVC67D_SET_NOTIFIER_CONTROL      0x020c
#define NOTIFIER_CONTROL_NOTIFY          (1u << 12)
#define NOTIFIER_CONTROL_OFFSET(v)       (((v) >> 4) & 0xff)
#define NV_DISP_NOTIFIER_SIZEOF          0x10
#define NV_DISP_NOTIFIER_STATUS_FINISHED (2u << 30)

/* Window channel methods from NVIDIA's published clc67e.h. */
#define NVC67E_UPDATE                   0x0200
#define NVC67E_SET_SIZE                 0x0224
#define NVC67E_SET_STORAGE              0x0228
#define NVC67E_SET_PARAMS               0x022c
#define NVC67E_SET_PLANAR_STORAGE       0x0230
#define NVC67E_SET_CONTEXT_DMA_ISO      0x0240
#define NVC67E_SET_OFFSET               0x0260
#define NVC67E_SET_POINT_IN             0x0290
#define NVC67E_SET_SIZE_IN              0x0298
#define NVC67E_SET_SIZE_OUT             0x02a4
#define NVC67E_FORMAT_A8R8G8B8          0xcf
#define NVC67E_FORMAT_X8R8G8B8          0xe6
#define NVC67E_FORMAT_A8B8G8R8          0xd5
#define NVC67E_FORMAT_X8B8G8R8          0xf9
#define NV_DMA_KIND_BLOCKLINEAR         (1u << 20)
#define NVDISP_MAX_DIMENSION            4096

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

/* UPDATE: the state is latched at once, so report completion straight away. */
static void core_update(T239NvDisplayState *s, AddressSpace *as, uint32_t data)
{
    uint32_t ctl = s->core_notifier_ctl;
    uint64_t base, limit, addr;
    uint32_t v = cpu_to_le32(NV_DISP_NOTIFIER_STATUS_FINISHED);

    if (!(ctl & NOTIFIER_CONTROL_NOTIFY) ||
        !resolve_ctxdma(s, as, s->core_notifier_handle, 0, &base, &limit, NULL)) {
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
    default:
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

static bool read_window(T239NvDisplayState *s, AddressSpace *as,
                        uint64_t addr, uint64_t available, uint32_t height,
                        size_t row_bytes, bool tiled)
{
    const NvDisplayWindow *w = &s->window;
    size_t linear_size = row_bytes * height;
    size_t stripe_bytes = 0;
    uint32_t stripe_rows = 1;
    uint64_t required;
    size_t size;

    if (w->pitch < row_bytes) {
        return false;
    }
    required = (uint64_t)(height - 1) * w->pitch + row_bytes;
    if (tiled) {
        /* Read complete GOBs for the visible columns only. The guest can
         * assign a larger pitch, so skip the padding between stripes. */
        if (w->block_height > 5) {
            return false;
        }
        stripe_rows = 1 << (TEGRA_GOB_HEIGHT_SHIFT + w->block_height);
        stripe_bytes = ROUND_UP(row_bytes, 1 << TEGRA_GOB_WIDTH_SHIFT) *
                       stripe_rows;
        required = (uint64_t)(ROUND_DOWN(height - 1, stripe_rows)) *
                   w->pitch + stripe_bytes;
    }
    if (required > available) {
        return false;
    }

    size = linear_size + stripe_bytes;
    if (size > s->scanout_buffer_size) {
        s->scanout_buffer = g_realloc(s->scanout_buffer, size);
        s->scanout_buffer_size = size;
    }
    if (!tiled) {
        for (uint32_t y = 0; y < height; y++) {
            if (dma_memory_read(as, addr + (uint64_t)y * w->pitch,
                                s->scanout_buffer + y * row_bytes, row_bytes,
                                MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
                return false;
            }
        }
        return true;
    }

    uint8_t *stripe = s->scanout_buffer + linear_size;
    uint32_t gobs = stripe_bytes / stripe_rows >> TEGRA_GOB_WIDTH_SHIFT;

    for (uint32_t y = 0; y < height; y += stripe_rows) {
        if (dma_memory_read(as, addr + (uint64_t)y * w->pitch, stripe,
                            stripe_bytes, MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
            return false;
        }
        for (uint32_t row = 0; row < MIN(stripe_rows, height - y); row++) {
            uint8_t *dst = s->scanout_buffer + (y + row) * row_bytes;
            for (uint32_t x = 0; x < row_bytes; x += 16) {
                uint64_t src = tegra_block_linear_offset(x, row, gobs,
                                                         w->block_height);
                memcpy(dst + x, stripe + src, MIN(16, row_bytes - x));
            }
        }
    }
    return true;
}

static void window_update(T239NvDisplayState *s, AddressSpace *as)
{
    const NvDisplayWindow *w = &s->window;
    uint32_t width = w->size & 0xffff;
    uint32_t height = w->size >> 16;
    uint32_t src_x = w->input_point & 0xffff;
    uint32_t src_y = w->input_point >> 16;
    uint32_t src_w, src_h, dst_w, dst_h;
    uint64_t offset = (uint64_t)w->offset << 8;
    uint64_t base, limit;
    uint32_t flags;
    size_t row_bytes;
    bool swap_rb;
    DisplaySurface *surface;

    if (!w->handle || !width || !height) {
        clear_scanout(s);
        return;
    }

    switch (w->format) {
    case NVC67E_FORMAT_A8R8G8B8:
    case NVC67E_FORMAT_X8R8G8B8:
        swap_rb = false;
        break;
    case NVC67E_FORMAT_A8B8G8R8:
    case NVC67E_FORMAT_X8B8G8R8:
        swap_rb = true;
        break;
    default:
        return;
    }

    if (width > NVDISP_MAX_DIMENSION || height > NVDISP_MAX_DIMENSION ||
        src_x >= width || src_y >= height) {
        return;
    }

    src_w = w->input_size ? w->input_size & 0xffff : width - src_x;
    src_h = w->input_size ? w->input_size >> 16 : height - src_y;
    dst_w = w->output_size ? w->output_size & 0xffff : src_w;
    dst_h = w->output_size ? w->output_size >> 16 : src_h;
    if (!src_w || !src_h || src_w > width - src_x || src_h > height - src_y ||
        !dst_w || !dst_h || dst_w > NVDISP_MAX_DIMENSION ||
        dst_h > NVDISP_MAX_DIMENSION) {
        return;
    }

    row_bytes = width * sizeof(uint32_t);
    /* Use the same stream that fetched the pushbuffer. Leave the last
     * complete frame visible if any DMA read fails. */
    if (!resolve_ctxdma(s, as, w->handle, 1, &base, &limit, &flags) ||
        offset > limit - base ||
        !read_window(s, as, base + offset, limit - base - offset + 1,
                     height, row_bytes, flags & NV_DMA_KIND_BLOCKLINEAR)) {
        return;
    }

    surface = qemu_console_surface(s->console);
    if (!s->scanout_visible || surface_width(surface) != dst_w ||
        surface_height(surface) != dst_h) {
        surface = qemu_create_displaysurface(dst_w, dst_h);
        dpy_gfx_replace_surface(s->console, surface);
        s->scanout_visible = true;
    }
    /* Nearest-neighbor sampling until the NVDisplay filter is modelled. */
    for (uint32_t y = 0; y < dst_h; y++) {
        uint32_t sy = src_y + y * src_h / dst_h;
        const uint8_t *src = s->scanout_buffer + sy * row_bytes;
        uint32_t *dst = (uint32_t *)((uint8_t *)surface_data(surface) +
                                     y * surface_stride(surface));

        for (uint32_t x = 0; x < dst_w; x++) {
            uint32_t sx = src_x + x * src_w / dst_w;
            uint32_t pixel = ldl_le_p(src + sx * sizeof(uint32_t));

            if (swap_rb) {
                pixel = ((pixel & 0xff) << 16) | (pixel & 0xff00) |
                        ((pixel >> 16) & 0xff);
            }
            dst[x] = pixel & 0xffffff;
        }
    }
    dpy_gfx_update_full(s->console);
}

static void window_method(T239NvDisplayState *s, AddressSpace *as,
                          uint32_t method, uint32_t data)
{
    NvDisplayWindow *w = &s->window;

    switch (method) {
    case NVC67E_UPDATE:
        window_update(s, as);
        break;
    case NVC67E_SET_SIZE:
        w->size = data;
        break;
    case NVC67E_SET_STORAGE:
        w->block_height = data & 0xf;
        break;
    case NVC67E_SET_PARAMS:
        w->format = data & 0xff;
        break;
    case NVC67E_SET_PLANAR_STORAGE:
        w->pitch = (data & 0x1fff) << 6;
        break;
    case NVC67E_SET_CONTEXT_DMA_ISO:
        w->handle = data;
        break;
    case NVC67E_SET_OFFSET:
        w->offset = data;
        break;
    case NVC67E_SET_POINT_IN:
        w->input_point = data;
        break;
    case NVC67E_SET_SIZE_IN:
        w->input_size = data;
        break;
    case NVC67E_SET_SIZE_OUT:
        w->output_size = data;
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
static void channel_methods(T239NvDisplayState *s, bool core,
                            uint32_t get, uint32_t put)
{
    hwaddr pb_reg = core ? FE_PBBASE_CORE : FE_PBBASE_WIN(0);
    uint64_t pb = (uint64_t)(s->regs[pb_reg / 4] >> 4) << 12;
    const char *name = core ? "core" : "win0";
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
            } else {
                window_method(s, as, m, data);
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
    if (off == FE_CHNCTL_WIN(0) && !alloc) {
        s->window = (NvDisplayWindow){};
        clear_scanout(s);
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

    if (base == USER_CORE || base == USER_WIN_BASE) {
        channel_methods(s, base == USER_CORE, s->regs[(base + USER_GET) / 4], v);
    }
    if (base == USER_CORE) {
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
    uint32_t i;

    memset(s->regs, 0, NVDISP_SIZE);
    s->core_notifier_handle = 0;
    s->core_notifier_ctl = 0;
    s->pb_device = UINT32_MAX;
    s->window = (NvDisplayWindow){};
    clear_scanout(s);
    reset_caps(s->regs);
    for (i = 0; i + 1 < s->num_init; i += 2) {
        if (s->init[i] < NVDISP_SIZE) {
            s->regs[s->init[i] / 4] = s->init[i + 1];
        }
    }
}

static const GraphicHwOps t239_nvdisplay_gfx_ops = {};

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
    s->console = graphic_console_init(dev, 0, &t239_nvdisplay_gfx_ops, s);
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
    g_free(s->scanout_buffer);
}

static Property t239_nvdisplay_props[] = {
    DEFINE_PROP_ARRAY("init", T239NvDisplayState, num_init, init, qdev_prop_uint32, uint32_t),
    DEFINE_PROP_LINK("smmu", T239NvDisplayState, smmu, TYPE_DEVICE, DeviceState *),
    DEFINE_PROP_ARRAY("dma-devices", T239NvDisplayState, num_dma_devices, dma_devices,
                      qdev_prop_uint32, uint32_t),
    DEFINE_PROP_END_OF_LIST(),
};

static void t239_nvdisplay_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = t239_nvdisplay_realize;
    dc->reset = t239_nvdisplay_reset;
    device_class_set_props(dc, t239_nvdisplay_props);
    dc->desc = "T239 NVDisplay front end";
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
