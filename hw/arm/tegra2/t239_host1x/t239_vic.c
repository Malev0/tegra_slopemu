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
 * Bit 39 of a surface address selects the GPU's sector order inside GOBs.
 *
 * Config structure, as vi2 fills it (32-bit words):
 *   0x004 output format      0x008 target left | right << 16
 *   0x00c target top | bottom << 16
 *   0x010 output width - 1 | (height - 1) << 16
 *   0x200 slot 0: bit 0 enable
 *   0x208 slot 0 format      0x20c source left, right, top, bottom (16.16)
 *   0x21c destination left | right << 16, then top | bottom << 16
 *   0x224 surface width - 1 | (height - 1) << 16
 * A format has the pixel format in bits 0-6, a nonzero layout in bits 12-15
 * for block linear and log2 of the block height in bits 16-19.
 *
 * Not modelled: further slots (their place is not known), blending, colour
 * matrices, filtering (scaling picks the nearest pixel) and YUV formats.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/bswap.h"
#include "sysemu/dma.h"
#include "tegra_block_linear.h"
#include "t239_vic.h"
#include "gpu_flush.h"
#include "t239_perf.h"

#define VIC_EXECUTE           0x300
#define VIC_CONFIG_OFFSET     0x708
#define VIC_OUTPUT_LUMA       0x720
#define VIC_SLOT0_LUMA        0x1200

#define VIC_SECTOR_GPU        (1ull << 39)

#define CFG_OUT_FORMAT        (0x004 / 4)
#define CFG_TARGET_X          (0x008 / 4)
#define CFG_TARGET_Y          (0x00c / 4)
#define CFG_OUT_SIZE          (0x010 / 4)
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
        qemu_log_mask(LOG_UNIMP, "t239-vic: surface 0x%" PRIx64 " format 0x%08x %ux%u not modelled\n",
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

static void vic_execute(T239VicState *s, AddressSpace *as)
{
    const MemTxAttrs attrs = MEMTXATTRS_UNSPECIFIED;
    uint64_t config = (uint64_t)s->regs[VIC_CONFIG_OFFSET / 4] << 8;
    uint32_t cfg[CFG_WORDS];
    g_autofree uint8_t *src_data = NULL;
    g_autofree uint8_t *dst_data = NULL;
    VicSurface src, dst;
    uint32_t left, right, top, bottom, dst_w, dst_h;
    uint64_t src_x, src_y, step_x, step_y;

    /* The GPU writes its render targets back lazily. */
    tegra_gpu_flush_all();
    if (dma_memory_read(as, config, cfg, sizeof(cfg), attrs) != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR, "t239-vic: cannot read config 0x%" PRIx64 "\n", config);
        return;
    }
    for (unsigned i = 0; i < CFG_WORDS; i++) {
        cfg[i] = le32_to_cpu(cfg[i]);
    }
    if (!(cfg[CFG_SLOT0] & 1)) {
        qemu_log_mask(LOG_UNIMP, "t239-vic: slot 0 disabled, nothing composed\n");
        return;
    }
    if (!surface_init(&src, s->regs[VIC_SLOT0_LUMA / 4], cfg[CFG_SLOT_FORMAT], cfg[CFG_SLOT_SIZE]) ||
        !surface_init(&dst, s->regs[VIC_OUTPUT_LUMA / 4], cfg[CFG_OUT_FORMAT], cfg[CFG_OUT_SIZE])) {
        return;
    }
    qemu_log_mask(LOG_UNIMP, "t239-vic: blit 0x%" PRIx64 " %ux%u -> 0x%" PRIx64 " %ux%u\n",
                  src.addr, src.width, src.height, dst.addr, dst.width, dst.height);

    src_data = g_malloc(src.size);
    dst_data = g_malloc(dst.size);
    if (dma_memory_read(as, src.addr, src_data, src.size, attrs) != MEMTX_OK ||
        dma_memory_read(as, dst.addr, dst_data, dst.size, attrs) != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR, "t239-vic: cannot read the surfaces\n");
        return;
    }

    left = cfg[CFG_SLOT_DST_X] & 0xffff;
    right = cfg[CFG_SLOT_DST_X] >> 16;
    top = cfg[CFG_SLOT_DST_Y] & 0xffff;
    bottom = cfg[CFG_SLOT_DST_Y] >> 16;
    if (right < left || bottom < top) {
        return;
    }
    dst_w = right - left + 1;
    dst_h = bottom - top + 1;
    /* Source rectangle edges are inclusive pixel positions in 16.16. */
    src_x = cfg[CFG_SLOT_SRC];
    src_y = cfg[CFG_SLOT_SRC + 2];
    step_x = ((uint64_t)cfg[CFG_SLOT_SRC + 1] + 0x10000 - src_x) / dst_w;
    step_y = ((uint64_t)cfg[CFG_SLOT_SRC + 3] + 0x10000 - src_y) / dst_h;
    left = MAX(left, cfg[CFG_TARGET_X] & 0xffff);
    top = MAX(top, cfg[CFG_TARGET_Y] & 0xffff);
    right = MIN(MIN(right, cfg[CFG_TARGET_X] >> 16), dst.width - 1);
    bottom = MIN(MIN(bottom, cfg[CFG_TARGET_Y] >> 16), dst.height - 1);

    for (uint32_t y = top; y <= bottom; y++) {
        uint64_t sy = (src_y + (y - (cfg[CFG_SLOT_DST_Y] & 0xffff)) * step_y) >> 16;

        for (uint32_t x = left; x <= right; x++) {
            uint64_t sx = (src_x + (x - (cfg[CFG_SLOT_DST_X] & 0xffff)) * step_x) >> 16;
            uint32_t v = ldl_le_p(surface_pixel(&src, src_data, MIN(sx, src.width - 1),
                                                MIN(sy, src.height - 1)));

            if (src.opaque) {
                v |= 0xff000000;
            }
            if (src.swap_rb != dst.swap_rb) {
                v = swap_red_blue(v);
            }
            stl_le_p(surface_pixel(&dst, dst_data, x, y), v);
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

        vic_execute(s, as);
        t239_perf_end(T239_PERF_VIC, begin);
    }
}
