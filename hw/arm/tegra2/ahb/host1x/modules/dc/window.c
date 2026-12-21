/*
 * ARM NVIDIA Tegra2 emulation.
 *
 * Copyright (c) 2014-2015 Dmitry Osipenko <digetx@gmail.com>
 *
 *  This program is free software; you can redistribute it and/or modify it
 *  under the terms of the GNU General Public License as published by the
 *  Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful, but WITHOUT
 *  ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 *  FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License
 *  for more details.
 *
 *  You should have received a copy of the GNU General Public License along
 *  with this program; if not, see <http://www.gnu.org/licenses/>.
 */

#include "tegra_common.h"
#include "tegra_block_linear.h"

#include "exec/memory.h"
#include "ui/console.h"

#include "registers/color_palette.h"
#include "registers/color_space.h"
#include "registers/digital_vibrance.h"
#include "registers/horizontal_filtering.h"
#include "registers/vertical_filtering.h"
#include "window.h"
#include "write_tracker.h"
#include "gpu_flush.h"

#include "host1x_priv.h"
#include "../../../../axi/mc/mc.h"

#define OFFSET_IN_RANGE(offset, handler)                    \
    ((handler.begin <= offset) && (offset <= handler.end))

/*
 * Tegra names components from the least significant bits (B8G8R8A8 is
 * blue in bits 7:0), pixman from the most significant ones.
 */
static int tegra_dc_to_pixman(int format)
{
    switch (format) {
    case 0: // P1
        break;
        g_assert_not_reached();
    case 1: // P2
        g_assert_not_reached();
    case 2: // P4
        g_assert_not_reached();
    case 3: // P8
        g_assert_not_reached();
    case 4: // B4G4R4A4
        return PIXMAN_a4r4g4b4;
    case 5: // B5G5R5A
        return PIXMAN_a1r5g5b5;
    case 6: // B5G6R5
        return PIXMAN_r5g6b5;
    case 7: // AB5G5R5
        return PIXMAN_a1b5g5r5;
    case 12: // B8G8R8A8
        return PIXMAN_a8r8g8b8;
    case 13: // R8G8B8A8
        return PIXMAN_a8b8g8r8;
    case 14: // B6x2G6x2R6x2A8
        return PIXMAN_a8r8g8b8;
    case 15: // R6x2G6x2B6x2A8
        return PIXMAN_a8b8g8r8;
    case 16: // YCbCr422
        g_assert_not_reached();
    case 17: // YUV422
        g_assert_not_reached();
    case 18: // YCbCr420P
	return -1;
        g_assert_not_reached();
    case 19: // YUV420P
        g_assert_not_reached();
    case 20: // YCbCr422P
        g_assert_not_reached();
    case 21: // YUV422P
        g_assert_not_reached();
    case 22: // YCbCr422R
        g_assert_not_reached();
    case 23: // YUV422R
        g_assert_not_reached();
    case 24: // YCbCr422RA
        g_assert_not_reached();
    case 25: // YUV422RA
        g_assert_not_reached();
    }

    return PIXMAN_a8b8g8r8;
}

static win_regs * alloc_regs(int cap)
{
    win_regs *regs = g_malloc0(sizeof(win_regs));
    unsigned regs_sz;

    switch (cap) {
    case CAP_COLOR_PALETTE:
        regs->shadow_type = ACTIVE;
        regs->io_handler = pallette_handler;
        regs_sz = sizeof(color_palette);
        break;
    case CAP_HORIZONTAL_FILTERING:
        regs->shadow_type = ACTIVE;
        regs->io_handler = h_filter_handler;
        regs_sz = sizeof(h_filter);
        break;
    case CAP_COLOR_SPACE_CONVERSION:
        regs->shadow_type = ACTIVE;
        regs->io_handler = csc_handler;
        regs_sz = sizeof(csc);
        break;
    case CAP_VERTICAL_FILTERING:
        regs->shadow_type = ACTIVE;
        regs->io_handler = v_filter_handler;
        regs_sz = sizeof(v_filter);
        break;
    case CAP_DIGITAL_VIBRANCE:
        regs->shadow_type = ASSEMBLY;
        regs->io_handler = dv_handler;
        regs_sz = sizeof(dv);
        break;
    default:
        g_assert_not_reached();
    };

    switch (regs->shadow_type) {
    case ARMED:
//         regs->armed = g_malloc(regs_sz);
        /* Fallthrough. */
    case ASSEMBLY:
        regs->assembly = g_malloc(regs_sz);
        /* Fallthrough. */
    case ACTIVE:
        regs->active = g_malloc(regs_sz);
    };

    regs->regs_sz = regs_sz;

    return regs;
}

uint32_t read_window(display_window *win, uint32_t offset, int st)
{
    win_regs *regs;

    QLIST_FOREACH(regs, &win->regs_list, next) {
        if (OFFSET_IN_RANGE(offset, regs->io_handler)) {
            switch (st) {
            case ASSEMBLY:
                if (regs->shadow_type != ACTIVE)
                    return regs->io_handler.read(regs->assembly, offset);
                /* Fallthrough. */
            case ACTIVE:
                return regs->io_handler.read(regs->active, offset);
            };
        }
    }

    if (OFFSET_IN_RANGE(offset, win_common_handler)) {
        if (st == ACTIVE) {
            return win_common_handler.read(&win->regs_active, offset);
        } else {
            return win_common_handler.read(&win->regs_assembly, offset);
        }
    }

    return 0;
}

static void free_window_surface(display_window *win)
{
    qemu_free_displaysurface(win->surface);
    win->surface = NULL;
    g_free(win->pixels);
    win->pixels = NULL;
    win->fetched = false;
}

/* (Re)create the host surface for the window's current size and format. */
static void update_window_surface(display_window *win)
{
    int format = tegra_dc_to_pixman(win->regs_shown.win_color_depth.color_depth);
    int width = win->regs_shown.win_size.h_size;
    int height = win->regs_shown.win_size.v_size;

    if (format == -1 || width == 0 || height == 0) {
        free_window_surface(win);
        return;
    }
    if (win->surface && surface_width(win->surface) == width &&
        surface_height(win->surface) == height &&
        surface_format(win->surface) == format) {
        return;
    }

    free_window_surface(win);
    int linesize = width * PIXMAN_FORMAT_BPP(format) / 8;
    win->pixels = g_malloc0((size_t)linesize * height);
    win->surface = qemu_create_displaysurface_from(width, height, format,
                                                   linesize, win->pixels);
}

/* Where the window's source pixels are, as fetch_surface() reads them. */
typedef struct WindowSource {
    uint64_t addr;
    uint32_t linesize, stride, h_offset, v_offset;
    bool block_linear;
    uint32_t bh, gobs_x;
    uint64_t begin, size; /* the bytes read, from @addr */
} WindowSource;

uint64_t display_window_base_addr(const display_window *win)
{
    const win_common_regs *r = &win->regs_shown;

    return ((uint64_t)r->winbuf_start_addr_hi.start_addr_hi << 32) |
           r->winbuf_start_addr.reg32;
}

static WindowSource window_source(display_window *win, uint32_t width, uint32_t height,
                                  uint32_t bpp)
{
    win_common_regs *r = &win->regs_shown;
    WindowSource src = {
        .addr = ((uint64_t)r->winbuf_start_addr_hi.start_addr_hi << 32) |
                r->winbuf_start_addr.reg32,
        .linesize = width * bpp,
        .stride = r->win_line_stride.line_stride,
        .h_offset = r->winbuf_addr_h_offset.reg32,
        .v_offset = r->winbuf_addr_v_offset.reg32,
        .block_linear = r->winbuf_surface_kind.surface_kind == 2,
        .bh = r->winbuf_surface_kind.block_height,
    };

    if (src.stride == 0) {
        src.stride = src.linesize;
    }
    /*
     * When fetching in decrementing direction, the offsets point at the last
     * byte of the row and the last line. Turn them into the top left corner.
     */
    if (r->win_options.h_direction) {
        src.h_offset = src.h_offset + 1 - src.linesize;
    }
    if (r->win_options.v_direction) {
        src.v_offset = src.v_offset + 1 - height;
    }

    if (!src.block_linear) {
        /* Pitch. TODO: tiled (16x16) surfaces. */
        src.begin = (uint64_t)src.v_offset * src.stride + src.h_offset;
        src.size = (uint64_t)(height - 1) * src.stride + src.linesize;
    } else {
        /* Block linear: the line stride is the surface width in bytes. */
        uint32_t rows = src.v_offset + height;
        uint32_t blocks_y = DIV_ROUND_UP(rows, 1u << (TEGRA_GOB_HEIGHT_SHIFT + src.bh));

        src.gobs_x = DIV_ROUND_UP(src.stride, 1u << TEGRA_GOB_WIDTH_SHIFT);
        src.begin = 0;
        src.size = ((uint64_t)src.gobs_x << (TEGRA_GOB_SHIFT + src.bh)) * blocks_y;
    }
    return src;
}

/*
 * Read a @width x @height pixel area of the source surface into @dst
 * (linear, @width * bpp bytes per row).
 */
static void fetch_surface(display_window *win, const WindowSource *src, uint8_t *dst,
                          uint32_t height)
{
    if (!src->block_linear) {
        for (uint32_t y = 0; y < height; y++) {
            address_space_read(win->dma_as,
                               src->addr + src->begin + (uint64_t)y * src->stride,
                               MEMTXATTRS_UNSPECIFIED, dst + (size_t)y * src->linesize,
                               src->linesize);
        }
        return;
    }

    g_autofree uint8_t *tiled = g_malloc(src->size);

    address_space_read(win->dma_as, src->addr, MEMTXATTRS_UNSPECIFIED, tiled, src->size);
    for (uint32_t y = 0; y < height; y++) {
        uint8_t *row = dst + (size_t)y * src->linesize;

        /* The 16 bytes from a multiple of 16 in a row are contiguous. */
        for (uint32_t x = 0; x < src->linesize;) {
            uint64_t xb = (uint64_t)src->h_offset + x;
            uint32_t n = MIN(16 - (xb & 15), src->linesize - x);
            uint64_t off = tegra_block_linear_offset(xb, src->v_offset + y,
                                                         src->gobs_x, src->bh, false);

            /* Bytes outside the surface (bad offsets or sizes) are black. */
            if (xb + n > src->stride || off + n > src->size) {
                memset(row + x, 0, n);
            } else {
                memcpy(row + x, tiled + off, n);
            }
            x += n;
        }
    }
}

bool refresh_window(display_window *win)
{
    win_common_regs *r = &win->regs_shown;

    update_window_surface(win);
    if (!win->surface || !win->dma_as) {
        return false;
    }

    /* The window size is post-rotation, the direction bits apply to the source. */
    uint32_t width = surface_width(win->surface);
    uint32_t height = surface_height(win->surface);
    uint32_t bpp = surface_bytes_per_pixel(win->surface);
    bool h_dir = r->win_options.h_direction;
    bool v_dir = r->win_options.v_direction;
    bool scan_column = r->win_options.reg32 & BIT(4);
    uint32_t src_w = scan_column ? height : width;
    uint32_t src_h = scan_column ? width : height;
    WindowSource src = window_source(win, src_w, src_h, bpp);
    /* The GPU writes its render targets back lazily; this sees writes by seq. */
    tegra_gpu_flush_all();
    uint64_t seq = tegra_write_seq(win->dma_as, src.addr + src.begin, src.size);

    if (win->fetched && seq <= win->write_seq &&
        !memcmp(&win->regs_fetched, r, sizeof(*r))) {
        return false;
    }
    win->fetched = true;
    win->write_seq = seq;
    win->regs_fetched = *r;

    if (!scan_column && !h_dir && !v_dir) {
        fetch_surface(win, &src, win->pixels, height);
        return true;
    }

    g_autofree uint8_t *pixels = g_malloc((size_t)src_w * src_h * bpp);

    fetch_surface(win, &src, pixels, src_h);
    for (uint32_t oy = 0; oy < height; oy++) {
        uint8_t *row = win->pixels + (size_t)oy * width * bpp;

        for (uint32_t ox = 0; ox < width; ox++) {
            uint32_t sx = scan_column ? oy : ox;
            uint32_t sy = scan_column ? ox : oy;

            if (h_dir) {
                sx = src_w - 1 - sx;
            }
            if (v_dir) {
                sy = src_h - 1 - sy;
            }
            memcpy(row + ox * bpp, pixels + ((size_t)sy * src_w + sx) * bpp, bpp);
        }
    }
    return true;
}

void write_window(display_window *win, uint32_t offset, uint32_t value, int st)
{
    win_regs *regs;

    QLIST_FOREACH(regs, &win->regs_list, next) {
        if (OFFSET_IN_RANGE(offset, regs->io_handler)) {
            switch (st) {
            case ACTIVE:
                regs->io_handler.write(regs->active, offset, value);
                /* Fallthrough. */
            case ASSEMBLY:
                if (regs->shadow_type != ACTIVE)
                    regs->io_handler.write(regs->assembly, offset, value);
                return;
            };
        }
    }

    if (OFFSET_IN_RANGE(offset, win_common_handler)) {
        if (st == ACTIVE) {
            win_common_handler.write(&win->regs_active, offset, value);
        }

        win_common_handler.write(&win->regs_assembly, offset, value);
    }
}

void latch_window_assembly(display_window *win)
{
    win_regs *regs;

    QLIST_FOREACH(regs, &win->regs_list, next) {
        if (regs->shadow_type == ACTIVE)
            continue;

        memcpy(regs->active, regs->assembly, regs->regs_sz);
    }
}

void init_window(display_window *win, int caps)
{
    win_regs *regs;
    int cap;

    win->caps = caps;

    memset(win, 0, sizeof(display_window));

    FOREACH_BIT_SET(caps, cap, CAPS_NB) {
        regs = alloc_regs(cap);
        QLIST_INSERT_HEAD(&win->regs_list, regs, next);
    }
}

void reset_window(display_window *win)
{
    win_regs *regs;

    QLIST_FOREACH(regs, &win->regs_list, next) {
        if (regs->io_handler.reset != NULL) {
            switch (regs->shadow_type) {
            case ARMED:
//                 regs->armed = g_malloc(regs_sz);
            /* Fallthrough. */
            case ASSEMBLY:
                regs->io_handler.reset(regs->assembly);
            /* Fallthrough. */
            case ACTIVE:
                regs->io_handler.reset(regs->active);
            };
        }
    }

    win_common_handler.reset(&win->regs_active);
    win_common_handler.reset(&win->regs_assembly);
    win->fetched = false;
    win->shown = false;
}
