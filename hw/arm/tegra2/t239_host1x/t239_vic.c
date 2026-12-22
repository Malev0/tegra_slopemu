/*
 * T239 VIC (video image compositor) methods, high-level
 *
 * vi2 uses the VIC to copy a layer's last frame into a capture buffer, for
 * example when an applet opens over HOME. EXECUTE reads the config
 * structure from memory and blits slot 0 to the output surface.
 *
 * Methods (byte offsets; addresses are in units of 256 bytes):
 *   0x300 EXECUTE            0x708 config structure
 *   0x720 output surface     0x1200 slot 0 surface
 *   0x724, 0x728 output U and V planes
 * Bit 39 of a surface address selects the GPU's sector order inside GOBs.
 *
 * Config structure, as vi2 fills it (32-bit words):
 *   0x004 output format      0x008 target left | right << 16
 *   0x00c target top | bottom << 16
 *   0x010 output width - 1 | (height - 1) << 16
 *   0x014 size of the output's first plane, 0x018 of its chroma planes, alike
 *   0x060 output colour matrix: 3 rows of 4 (R, G, B, offset), 1.0 = 0x10000
 *   0x200 slot 0: bit 0 enable
 *   0x208 slot 0 format      0x20c source left, right, top, bottom (16.16)
 *   0x21c destination left | right << 16, then top | bottom << 16
 *   0x224 surface width - 1 | (height - 1) << 16
 * A format has the pixel format in bits 0-6, a nonzero layout in bits 12-15
 * for block linear and log2 of the block height in bits 16-19.
 *
 * capsrv takes screenshots as planar YUV with half the chroma rows (format
 * 0x47), pitch linear, at full size and as a thumbnail.
 *
 * Not modelled: further slots (their place is not known), blending, colour
 * matrices of RGB outputs, filters (scaling down averages the pixels, scaling
 * up picks the nearest) and other YUV formats.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/bswap.h"
#include "qemu/main-loop.h"
#include "sysemu/dma.h"
#include "tegra_block_linear.h"
#include "t239_vic.h"
#include "gpu_flush.h"
#include "t239_perf.h"

#define VIC_EXECUTE           0x300
#define VIC_CONFIG_OFFSET     0x708
#define VIC_OUTPUT_LUMA       0x720
#define VIC_OUTPUT_CHROMA_U   0x724
#define VIC_OUTPUT_CHROMA_V   0x728
#define VIC_SLOT0_LUMA        0x1200

#define VIC_SECTOR_GPU        (1ull << 39)

#define CFG_OUT_FORMAT        (0x004 / 4)
#define CFG_TARGET_X          (0x008 / 4)
#define CFG_TARGET_Y          (0x00c / 4)
#define CFG_OUT_SIZE          (0x010 / 4)
#define CFG_OUT_LUMA_SIZE     (0x014 / 4)
#define CFG_OUT_CHROMA_SIZE   (0x018 / 4)
#define CFG_OUT_MATRIX        (0x060 / 4)
#define CFG_SLOT0             (0x200 / 4)
#define CFG_SLOT_FORMAT       (CFG_SLOT0 + 2)
#define CFG_SLOT_SRC          (CFG_SLOT0 + 3)
#define CFG_SLOT_DST_X        (CFG_SLOT0 + 7)
#define CFG_SLOT_DST_Y        (CFG_SLOT0 + 8)
#define CFG_SLOT_SIZE         (CFG_SLOT0 + 9)
#define CFG_WORDS             (0x240 / 4)

#define FORMAT_RGBA8          0x1f
#define FORMAT_BGRA8          0x20
#define FORMAT_RGBX8          0x23
#define FORMAT_YUV422R_PLANAR 0x47

#define MAX_DIMENSION         8192

typedef struct VicSurface {
    uint64_t addr;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;           /* Bytes; whole GOBs when block linear */
    uint32_t block_height;    /* log2, in GOBs */
    size_t size;
    bool linear;
    bool gpu_sectors;
    bool swap_rb;
    bool opaque;              /* No alpha channel */
} VicSurface;

#define THUMBNAIL_WIDTH 320

/* Jobs repeat every frame: log only the first few of each kind. */
#define vic_log(...) do {                               \
        static unsigned logs;                           \
        if (logs < 16) {                                \
            logs++;                                     \
            qemu_log_mask(LOG_UNIMP, "t239-vic: " __VA_ARGS__); \
        }                                               \
    } while (0)

static bool surface_init(VicSurface *sf, uint32_t addr, uint32_t format, uint32_t size)
{
    uint64_t a = (uint64_t)addr << 8;
    uint32_t pixel = format & 0x7f;

    sf->gpu_sectors = a & VIC_SECTOR_GPU;
    sf->addr = a & (VIC_SECTOR_GPU - 1);
    sf->width = (size & 0xffff) + 1;
    sf->height = (size >> 16) + 1;
    sf->linear = !((format >> 12) & 0xf);
    sf->block_height = (format >> 16) & 0xf;
    sf->swap_rb = pixel == FORMAT_BGRA8;
    sf->opaque = pixel == FORMAT_RGBX8;
    if ((pixel != FORMAT_RGBA8 && pixel != FORMAT_BGRA8 && pixel != FORMAT_RGBX8) ||
        !addr || sf->block_height > 5 ||
        sf->width > MAX_DIMENSION || sf->height > MAX_DIMENSION) {
        vic_log("surface 0x%" PRIx64 " format 0x%08x %ux%u not modelled\n",
                sf->addr, format, sf->width, sf->height);
        return false;
    }
    if (sf->linear) {
        sf->pitch = ROUND_UP(sf->width * 4, 256);
        sf->size = (size_t)sf->pitch * sf->height;
    } else {
        sf->pitch = ROUND_UP(sf->width * 4, 1u << TEGRA_GOB_WIDTH_SHIFT);
        sf->size = (size_t)sf->pitch *
                   ROUND_UP(sf->height, 1u << (TEGRA_GOB_HEIGHT_SHIFT + sf->block_height));
    }
    return true;
}

static uint8_t *surface_pixel(const VicSurface *sf, uint8_t *data, uint32_t x, uint32_t y)
{
    if (sf->linear) {
        return data + (size_t)y * sf->pitch + x * 4;
    }
    return data + tegra_block_linear_offset(x * 4, y, sf->pitch >> TEGRA_GOB_WIDTH_SHIFT,
                                            sf->block_height, sf->gpu_sectors);
}

static uint32_t swap_red_blue(uint32_t v)
{
    return (v & 0xff00ff00) | (v & 0xff) << 16 | ((v >> 16) & 0xff);
}

/* A blit: where each output pixel comes from. */
typedef struct VicBlit {
    const VicSurface *src;
    uint8_t *src_data;
    uint64_t src_x, src_y, step_x, step_y;  /* 16.16 */
    uint32_t dst_x, dst_y;                  /* of the slot, before clipping */
    uint32_t left, right, top, bottom;      /* what to draw, inclusive */
} VicBlit;

/* Output pixel (@x, @y) as R, G, B, A from the low byte up. */
static uint32_t blit_sample(const VicBlit *b, uint32_t x, uint32_t y)
{
    const VicSurface *src = b->src;
    uint64_t fx = b->src_x + (x - b->dst_x) * b->step_x;
    uint64_t fy = b->src_y + (y - b->dst_y) * b->step_y;
    uint32_t x0 = MIN(fx >> 16, src->width - 1), y0 = MIN(fy >> 16, src->height - 1);
    uint32_t x1 = MIN((fx + b->step_x - 1) >> 16, src->width - 1);
    uint32_t y1 = MIN((fy + b->step_y - 1) >> 16, src->height - 1);
    uint32_t v;

    if (b->step_x < 0x20000 && b->step_y < 0x20000) {
        v = ldl_le_p(surface_pixel(src, b->src_data, x0, y0));
    } else {
        uint32_t sum[4] = { 0 }, n = 0;

        for (uint32_t sy = y0; sy <= MAX(y0, y1); sy++) {
            for (uint32_t sx = x0; sx <= MAX(x0, x1); sx++, n++) {
                const uint8_t *p = surface_pixel(src, b->src_data, sx, sy);

                for (unsigned i = 0; i < 4; i++) {
                    sum[i] += p[i];
                }
            }
        }
        v = 0;
        for (unsigned i = 0; i < 4; i++) {
            v |= (sum[i] + n / 2) / n << (8 * i);
        }
    }
    if (src->opaque) {
        v |= 0xff000000;
    }
    return src->swap_rb ? swap_red_blue(v) : v;
}

/* Row @row of the output matrix applied to @v; 1.0 is 256 in the result. */
static int32_t matrix_row(const uint32_t *cfg, unsigned row, uint32_t v)
{
    const uint32_t *m = &cfg[CFG_OUT_MATRIX + 4 * row];
    int64_t sum = 0;

    for (unsigned i = 0; i < 3; i++) {
        sum += (int64_t)(int32_t)m[i] * ((v >> (8 * i)) & 0xff);
    }
    return (sum * 256 / 255 + (int64_t)(int32_t)m[3] * 256) >> 8; /* 8 fraction bits */
}

static uint8_t to_byte(int32_t v)
{
    return MIN(MAX((v + 128) >> 8, 0), 255);
}

/* Planar YUV with a chroma sample for every two rows. */
static void vic_execute_yuv(T239VicState *s, AddressSpace *as, const uint32_t *cfg,
                            const VicBlit *b)
{
    const MemTxAttrs attrs = MEMTXATTRS_UNSPECIFIED;
    static const uint32_t methods[3] = {
        VIC_OUTPUT_LUMA, VIC_OUTPUT_CHROMA_U, VIC_OUTPUT_CHROMA_V
    };
    uint32_t width = b->right + 1 - b->left;
    g_autofree uint8_t *rows = g_malloc(3 * (size_t)width);
    g_autofree int32_t *chroma = g_new(int32_t, 2 * (size_t)width);

    for (uint32_t y = b->top; y <= b->bottom; y++) {
        bool first = !(y & 1) || y == b->top;
        bool last = (y & 1) || y == b->bottom;

        for (uint32_t i = 0; i < width; i++) {
            uint32_t v = blit_sample(b, b->left + i, y);

            rows[i] = to_byte(matrix_row(cfg, 0, v));
            for (unsigned c = 0; c < 2; c++) {
                int32_t value = matrix_row(cfg, 1 + c, v);
                int32_t *half = &chroma[c * width + i];

                *half = first ? value : (*half + value) / 2;
                if (last) {
                    rows[(1 + c) * width + i] = to_byte(*half);
                }
            }
        }
        for (unsigned plane = 0; plane < (last ? 3 : 1); plane++) {
            uint32_t size = cfg[plane ? CFG_OUT_CHROMA_SIZE : CFG_OUT_LUMA_SIZE];
            uint32_t pitch = (size & 0xffff) + 1;
            uint32_t row = plane ? y / 2 : y;
            uint64_t addr = (uint64_t)s->regs[methods[plane] / 4] << 8;

            if (!addr || b->left + width > pitch || row > size >> 16 ||
                dma_memory_write(as, addr + (uint64_t)row * pitch + b->left,
                                 rows + plane * width, width, attrs) != MEMTX_OK) {
                qemu_log_mask(LOG_GUEST_ERROR, "t239-vic: cannot write plane %u at 0x%" PRIx64 "\n",
                              plane, addr);
                return;
            }
        }
    }
}

/* Have the GPU write back what it rendered to a surface. */
static void flush_surface(AddressSpace *as, const VicSurface *sf)
{
    g_autoptr(GArray) runs = g_array_new(false, false, sizeof(uint64_t));

    RCU_READ_LOCK_GUARD();
    for (uint64_t done = 0; done < sf->size;) {
        hwaddr offset, length = sf->size - done;
        MemoryRegion *mr = address_space_translate(as, sf->addr + done, &offset, &length, false,
                                                   MEMTXATTRS_UNSPECIFIED);
        uint64_t *last = runs->len ? &g_array_index(runs, uint64_t, runs->len - 2) : NULL;
        uint64_t run[2];

        if (!length || !memory_region_is_ram(mr)) {
            break;
        }
        run[0] = (uintptr_t)memory_region_get_ram_ptr(mr) + offset;
        run[1] = length;
        if (last && last[0] + last[1] == run[0]) {
            last[1] += length;
        } else {
            g_array_append_vals(runs, run, 2);
        }
        done += length;
    }
    tegra_gpu_flush_host((const uint64_t *)runs->data, runs->len / 2);
}

static void vic_execute(T239VicState *s, AddressSpace *as)
{
    const MemTxAttrs attrs = MEMTXATTRS_UNSPECIFIED;
    uint64_t config = (uint64_t)s->regs[VIC_CONFIG_OFFSET / 4] << 8;
    uint32_t cfg[CFG_WORDS];
    g_autofree uint8_t *src_data = NULL;
    g_autofree uint8_t *dst_data = NULL;
    VicSurface src, dst;
    VicBlit blit;
    uint32_t left, right, top, bottom;
    bool yuv;

    if (dma_memory_read(as, config, cfg, sizeof(cfg), attrs) != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR, "t239-vic: cannot read config 0x%" PRIx64 "\n", config);
        return;
    }
    for (unsigned i = 0; i < CFG_WORDS; i++) {
        cfg[i] = le32_to_cpu(cfg[i]);
    }
    if (!(cfg[CFG_SLOT0] & 1)) {
        vic_log("slot 0 disabled, nothing composed\n");
        return;
    }
    if (!surface_init(&src, s->regs[VIC_SLOT0_LUMA / 4], cfg[CFG_SLOT_FORMAT], cfg[CFG_SLOT_SIZE])) {
        return;
    }
    yuv = (cfg[CFG_OUT_FORMAT] & 0x7f) == FORMAT_YUV422R_PLANAR &&
          !((cfg[CFG_OUT_FORMAT] >> 12) & 0xf);
    if (yuv) {
        dst.width = (cfg[CFG_OUT_SIZE] & 0xffff) + 1;
        dst.height = (cfg[CFG_OUT_SIZE] >> 16) + 1;
        dst.addr = (uint64_t)s->regs[VIC_OUTPUT_LUMA / 4] << 8;
        if (dst.width > MAX_DIMENSION || dst.height > MAX_DIMENSION) {
            return;
        }
    } else if (!surface_init(&dst, s->regs[VIC_OUTPUT_LUMA / 4], cfg[CFG_OUT_FORMAT],
                             cfg[CFG_OUT_SIZE])) {
        return;
    }
    vic_log("blit 0x%" PRIx64 " %ux%u -> 0x%" PRIx64 " %ux%u%s\n", src.addr, src.width,
            src.height, dst.addr, dst.width, dst.height, yuv ? " YUV" : "");

    /*
     * The gameplay recorder has a thumbnail made of every frame. No video
     * comes out of it (see t239_nvenc.c), so unlike the hardware make only two
     * a second in the same place; reading the frames back would slow the game.
     */
    if (yuv && dst.width <= THUMBNAIL_WIDTH) {
        int64_t now = g_get_monotonic_time();

        if (s->thumbnail == dst.addr && now - s->thumbnail_time < G_USEC_PER_SEC / 2) {
            return;
        }
        s->thumbnail = dst.addr;
        s->thumbnail_time = now;
    }

    /*
     * The GPU writes its render targets back lazily. This is costly, so only
     * jobs that get this far pay for it: the gameplay recorder converts every
     * frame to a format for the video encoder that is not modelled.
     */
    flush_surface(as, &src);
    src_data = g_malloc(src.size);
    if (dma_memory_read(as, src.addr, src_data, src.size, attrs) != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR, "t239-vic: cannot read the source\n");
        return;
    }

    left = cfg[CFG_SLOT_DST_X] & 0xffff;
    right = cfg[CFG_SLOT_DST_X] >> 16;
    top = cfg[CFG_SLOT_DST_Y] & 0xffff;
    bottom = cfg[CFG_SLOT_DST_Y] >> 16;
    if (right < left || bottom < top) {
        return;
    }
    blit = (VicBlit) {
        .src = &src,
        .src_data = src_data,
        /* Source rectangle edges are inclusive pixel positions in 16.16. */
        .src_x = cfg[CFG_SLOT_SRC],
        .src_y = cfg[CFG_SLOT_SRC + 2],
        .step_x = ((uint64_t)cfg[CFG_SLOT_SRC + 1] + 0x10000 - cfg[CFG_SLOT_SRC]) /
                  (right - left + 1),
        .step_y = ((uint64_t)cfg[CFG_SLOT_SRC + 3] + 0x10000 - cfg[CFG_SLOT_SRC + 2]) /
                  (bottom - top + 1),
        .dst_x = left,
        .dst_y = top,
        .left = MAX(left, cfg[CFG_TARGET_X] & 0xffff),
        .top = MAX(top, cfg[CFG_TARGET_Y] & 0xffff),
        .right = MIN(MIN(right, cfg[CFG_TARGET_X] >> 16), dst.width - 1),
        .bottom = MIN(MIN(bottom, cfg[CFG_TARGET_Y] >> 16), dst.height - 1),
    };
    if (blit.left > blit.right || blit.top > blit.bottom) {
        return;
    }
    if (yuv) {
        vic_execute_yuv(s, as, cfg, &blit);
        return;
    }

    dst_data = g_malloc(dst.size);
    if (dma_memory_read(as, dst.addr, dst_data, dst.size, attrs) != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR, "t239-vic: cannot read the output surface\n");
        return;
    }
    for (uint32_t y = blit.top; y <= blit.bottom; y++) {
        for (uint32_t x = blit.left; x <= blit.right; x++) {
            uint32_t v = blit_sample(&blit, x, y);

            stl_le_p(surface_pixel(&dst, dst_data, x, y), dst.swap_rb ? swap_red_blue(v) : v);
        }
    }
    if (dma_memory_write(as, dst.addr, dst_data, dst.size, attrs) != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR, "t239-vic: cannot write the output surface\n");
    }
}

void t239_vic_method(T239VicState *s, AddressSpace *as, uint32_t method, uint32_t v)
{
    if (method / 4 >= T239_VIC_NUM_METHODS) {
        qemu_log_mask(LOG_UNIMP, "t239-vic: method 0x%x = 0x%08x\n", method, v);
        return;
    }
    s->regs[method / 4] = v;
    if (method == VIC_EXECUTE) {
        int64_t begin = t239_perf_begin();

        /*
         * This waits for the GPU and moves whole images: let the CPUs go on.
         * Only the channel's thread changes the registers.
         */
        bql_unlock();
        vic_execute(s, as);
        bql_lock();
        t239_perf_end(T239_PERF_VIC, begin);
    }
}
