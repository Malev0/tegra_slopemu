/*
 * Tegra X1 GM20B GPU core: surfaces in GPU memory.
 *
 * Block linear layout as in yuzu's video_core/textures/decoders.cpp
 * (Copyright 2018 yuzu Emulator Project, GPL-2.0-or-later).
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace tegra_gpu {

class GpuMemory;

/* A 2D surface; for pitch linear surfaces, @pitch is in bytes. */
struct Surface {
    uint64_t address = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t bytes_per_pixel = 0;
    bool pitch_linear = false;
    uint32_t pitch = 0;
    uint32_t block_height_log2 = 0; /* in GOBs */
    bool turing_color = false;

    uint64_t size() const;
    /* Byte offset of pixel (x, y). */
    uint64_t offset(uint32_t x, uint32_t y) const { return offset_bytes(x * bytes_per_pixel, y); }
    /* Byte offset of byte @xb of row @y. */
    uint64_t offset_bytes(uint32_t xb, uint32_t y) const;
    /*
     * The bytes of rows [y0, y1) up to byte @xb_end of each row: [begin, end).
     * Block linear surfaces cover whole rows of blocks.
     */
    void row_span(uint32_t xb_end, uint32_t y0, uint32_t y1, uint64_t &begin, uint64_t &end) const;
    /* Contiguous bytes starting at byte @xb of a row. */
    uint32_t run_bytes(uint32_t xb) const { return pitch_linear ? UINT32_MAX : 16 - (xb & 15); }
    /* Whether the pixels cover every byte of the surface, without padding. */
    bool covers_all_bytes() const;

    bool operator==(const Surface &) const = default;
};

/* Refuse to touch surfaces larger than this; such state is garbage. */
constexpr uint64_t kMaxSurfaceSize = 256ull << 20;

/* A host copy of the rows of a surface that an operation touches. */
class SurfaceWindow {
public:
    /*
     * Rows [y0, y1), bytes [0, xb_end) of each. With @read false the
     * window starts zeroed, for when every byte of it is overwritten.
     */
    bool load(GpuMemory &memory, const Surface &surface, uint32_t xb_end, uint32_t y0,
              uint32_t y1, bool read = true);
    bool store(GpuMemory &memory) const;

    /* Byte @xb of row @y, nullptr if outside the window. */
    uint8_t *at(uint32_t xb, uint32_t y)
    {
        const uint64_t off = surface_.offset_bytes(xb, y);
        return off >= begin_ && off < begin_ + buf_.size() ? &buf_[off - begin_] : nullptr;
    }
    const Surface &surface() const { return surface_; }
    /* The window's bytes as they are in memory. */
    const std::vector<uint8_t> &raw() const { return buf_; }
    std::vector<uint8_t> &raw() { return buf_; }

private:
    Surface surface_;
    uint64_t begin_ = 0;
    std::vector<uint8_t> buf_;
};

struct Rect {
    uint32_t x0, y0, x1, y1; /* [x0, x1) x [y0, y1) */

    bool empty() const { return x0 >= x1 || y0 >= y1; }
};

/* The rows of a window loaded over the whole surface, tightly packed. */
void window_to_linear(SurfaceWindow &window, std::vector<uint8_t> &out);

/*
 * Fill @rect of @surface with @pixel (bytes_per_pixel bytes). Only bytes
 * set in @byte_mask (same size as a pixel) are written.
 */
bool fill_surface(GpuMemory &memory, const Surface &surface, const Rect &rect,
                  const uint8_t *pixel, const uint8_t *byte_mask);

/* Pack a clear color for a render target format; nullopt if unsupported. */
struct PackedColor {
    uint32_t bytes_per_pixel;
    std::array<uint8_t, 16> pixel;
    /* Bytes that each of R, G, B, A occupies, for color write masks. */
    std::array<std::array<uint8_t, 16>, 4> channel_mask;
};
std::optional<PackedColor> pack_color(uint32_t rt_format, const float color[4],
                                      const uint32_t raw[4]);
/* Bytes per pixel of a render target format, 0 if unknown. */
uint32_t rt_format_bytes(uint32_t rt_format);

/* Pack depth/stencil for a zeta format; nullopt if unsupported. */
struct PackedDepth {
    uint32_t bytes_per_pixel;
    std::array<uint8_t, 8> pixel;
    std::array<uint8_t, 8> depth_mask;
    std::array<uint8_t, 8> stencil_mask;
};
std::optional<PackedDepth> pack_depth(uint32_t zeta_format, float depth, uint8_t stencil);

uint64_t hash_bytes(const void *data, size_t len, uint64_t hash = 0x9e3779b97f4a7c15ull);

} // namespace tegra_gpu
