/*
 * Tegra X1 GM20B GPU core: surfaces in GPU memory.
 *
 * Block linear layout as in yuzu's video_core/textures/decoders.cpp
 * (Copyright 2018 yuzu Emulator Project, GPL-2.0-or-later).
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#include "surface.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "../../../include/tegra_block_linear.h"
#include "memory.h"

namespace tegra_gpu {

namespace {

uint32_t div_ceil_shift(uint32_t value, uint32_t shift)
{
    return (value + (1u << shift) - 1) >> shift;
}

uint8_t unorm8(float f)
{
    return uint8_t(std::lround(std::clamp(f, 0.0f, 1.0f) * 255.0f));
}

uint16_t unorm16(float f)
{
    return uint16_t(std::lround(std::clamp(f, 0.0f, 1.0f) * 65535.0f));
}

float linear_to_srgb(float f)
{
    f = std::clamp(f, 0.0f, 1.0f);
    return f <= 0.0031308f ? f * 12.92f : 1.055f * std::pow(f, 1.0f / 2.4f) - 0.055f;
}

uint16_t to_half(float f)
{
    uint32_t bits;
    std::memcpy(&bits, &f, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000;
    const int32_t exponent = int32_t((bits >> 23) & 0xff) - 127 + 15;
    uint32_t mantissa = bits & 0x7fffff;

    if (((bits >> 23) & 0xff) == 0xff) {
        return sign | 0x7c00 | (mantissa ? 0x200 : 0); /* Inf/NaN */
    }
    if (exponent >= 0x1f) {
        return sign | 0x7c00;
    }
    if (exponent <= 0) {
        if (exponent < -10) {
            return sign;
        }
        mantissa |= 0x800000;
        const uint32_t shift = 14 - exponent;
        uint32_t half = mantissa >> shift;
        if ((mantissa >> (shift - 1)) & 1) {
            half++;
        }
        return sign | half;
    }
    uint32_t half = sign | (uint32_t(exponent) << 10) | (mantissa >> 13);
    if (mantissa & 0x1000) {
        half++; /* Round; may carry into the exponent, which is correct. */
    }
    return uint16_t(half);
}

template <typename T> void put(std::array<uint8_t, 16> &pixel, uint32_t offset, T value)
{
    std::memcpy(pixel.data() + offset, &value, sizeof(T));
}

void mask_bytes(PackedColor &c, uint32_t channel, uint32_t offset, uint32_t size)
{
    std::fill_n(c.channel_mask[channel].begin() + offset, size, 0xff);
}

} // namespace

uint64_t Surface::size() const
{
    if (pitch_linear) {
        return uint64_t(pitch) * height;
    }
    const uint32_t stride = width * bytes_per_pixel;
    const uint32_t gobs_x = div_ceil_shift(stride, TEGRA_GOB_WIDTH_SHIFT);
    const uint32_t blocks_y = div_ceil_shift(height, TEGRA_GOB_HEIGHT_SHIFT + block_height_log2);
    return (uint64_t(gobs_x) << (TEGRA_GOB_SHIFT + block_height_log2)) * blocks_y;
}

uint64_t Surface::offset_bytes(uint32_t xb, uint32_t y) const
{
    if (pitch_linear) {
        return uint64_t(y) * pitch + xb;
    }
    const uint32_t stride = width * bytes_per_pixel;
    const uint32_t gobs_x = div_ceil_shift(stride, TEGRA_GOB_WIDTH_SHIFT);
    return tegra_block_linear_offset(xb, y, gobs_x, block_height_log2,
                                     turing_color);
}

bool Surface::covers_all_bytes() const
{
    const uint32_t row = width * bytes_per_pixel;
    return pitch_linear ? pitch == row
                        : row % 64 == 0 && height % (8u << block_height_log2) == 0;
}

void Surface::row_span(uint32_t xb_end, uint32_t y0, uint32_t y1, uint64_t &begin,
                       uint64_t &end) const
{
    if (y0 >= y1) {
        begin = end = 0;
        return;
    }
    if (pitch_linear) {
        begin = uint64_t(y0) * pitch;
        end = uint64_t(y1 - 1) * pitch + xb_end;
        return;
    }
    const uint32_t gobs_x = div_ceil_shift(width * bytes_per_pixel, TEGRA_GOB_WIDTH_SHIFT);
    const uint64_t block_row = uint64_t(gobs_x) << (TEGRA_GOB_SHIFT + block_height_log2);
    const uint32_t shift = TEGRA_GOB_HEIGHT_SHIFT + block_height_log2;
    begin = (y0 >> shift) * block_row;
    end = (((y1 - 1) >> shift) + 1) * block_row;
}

bool SurfaceWindow::load(GpuMemory &memory, const Surface &surface, uint32_t xb_end,
                         uint32_t y0, uint32_t y1, bool read)
{
    uint64_t end;
    surface_ = surface;
    surface.row_span(xb_end, y0, y1, begin_, end);
    if (end - begin_ > kMaxSurfaceSize) {
        return false;
    }
    buf_.assign(end - begin_, 0);
    return !read || memory.read(surface.address + begin_, buf_.data(), buf_.size());
}

bool SurfaceWindow::store(GpuMemory &memory) const
{
    return memory.write(surface_.address + begin_, buf_.data(), buf_.size());
}

void window_to_linear(SurfaceWindow &window, std::vector<uint8_t> &out)
{
    const Surface &s = window.surface();
    const uint32_t row = s.width * s.bytes_per_pixel;
    out.resize(size_t(row) * s.height);
    for (uint32_t y = 0; y < s.height; y++) {
        uint8_t *line = out.data() + size_t(y) * row;
        for (uint32_t xb = 0; xb < row;) {
            const uint32_t n = std::min(s.run_bytes(xb), row - xb);
            if (const uint8_t *p = window.at(xb, y)) {
                std::memcpy(line + xb, p, n);
            }
            xb += n;
        }
    }
}

bool fill_surface(GpuMemory &memory, const Surface &s, const Rect &rect, const uint8_t *pixel,
                  const uint8_t *byte_mask)
{
    const uint32_t bpp = s.bytes_per_pixel;
    const uint64_t size = s.size();
    if (bpp == 0 || size == 0 || size > kMaxSurfaceSize) {
        return false;
    }
    Rect r = { rect.x0, rect.y0, std::min(rect.x1, s.width), std::min(rect.y1, s.height) };
    if (r.empty()) {
        return true;
    }

    const bool all_bytes = std::all_of(byte_mask, byte_mask + bpp, [](uint8_t b) { return b == 0xff; });
    const bool whole = r.x0 == 0 && r.y0 == 0 && r.x1 == s.width && r.y1 == s.height;
    std::vector<uint8_t> buf(size);

    if (all_bytes && whole && !s.pitch_linear) {
        /* Every pixel gets the same value, so the layout does not matter. */
        for (uint64_t i = 0; i < size; i += bpp) {
            std::memcpy(&buf[i], pixel, std::min<uint64_t>(bpp, size - i));
        }
        return memory.write(s.address, buf.data(), size);
    }

    if (!memory.read(s.address, buf.data(), size)) {
        return false;
    }
    for (uint32_t y = r.y0; y < r.y1; y++) {
        for (uint32_t x = r.x0; x < r.x1; x++) {
            uint8_t *dst = &buf[s.offset(x, y)];
            for (uint32_t b = 0; b < bpp; b++) {
                dst[b] = (dst[b] & ~byte_mask[b]) | (pixel[b] & byte_mask[b]);
            }
        }
    }
    return memory.write(s.address, buf.data(), size);
}

uint64_t hash_bytes(const void *data, size_t len, uint64_t hash)
{
    const uint8_t *p = static_cast<const uint8_t *>(data);
    size_t i = 0;
    for (; i + 8 <= len; i += 8) {
        uint64_t w;
        std::memcpy(&w, p + i, 8);
        hash = (hash ^ w) * 0xff51afd7ed558ccdull;
        hash ^= hash >> 32;
    }
    for (; i < len; i++) {
        hash = (hash ^ p[i]) * 0x100000001b3ull;
    }
    return hash;
}

uint32_t rt_format_bytes(uint32_t f)
{
    switch (f) {
    case 0xc0: case 0xc1: case 0xc2: case 0xc3: case 0xc4: case 0xc5:
        return 16;
    case 0xc6: case 0xc7: case 0xc8: case 0xc9: case 0xca: case 0xcb: case 0xcc: case 0xcd:
    case 0xce:
        return 8;
    case 0xcf: case 0xd0: case 0xd1: case 0xd2: case 0xd5: case 0xd6: case 0xd7: case 0xd8:
    case 0xd9: case 0xda: case 0xdb: case 0xdc: case 0xdd: case 0xde: case 0xdf: case 0xe0:
    case 0xe3: case 0xe4: case 0xe5: case 0xe6: case 0xe7: case 0xf9: case 0xfa: case 0xfd:
    case 0xfe: case 0xff:
        return 4;
    case 0xe8: case 0xe9: case 0xea: case 0xeb: case 0xec: case 0xed: case 0xee: case 0xef:
    case 0xf0: case 0xf1: case 0xf2: case 0xf8: case 0xfb: case 0xfc:
        return 2;
    case 0xf3: case 0xf4: case 0xf5: case 0xf6:
        return 1;
    default:
        return 0;
    }
}

std::optional<PackedColor> pack_color(uint32_t f, const float c[4], const uint32_t raw[4])
{
    PackedColor p{};
    p.bytes_per_pixel = rt_format_bytes(f);
    if (p.bytes_per_pixel == 0) {
        return std::nullopt;
    }
    auto bytes = [&](const uint32_t order[4], uint32_t channels, auto convert, uint32_t size) {
        for (uint32_t i = 0; i < channels; i++) {
            put(p.pixel, i * size, convert(c[order[i]], raw[order[i]]));
            mask_bytes(p, order[i], i * size, size);
        }
    };
    static const uint32_t rgba[4] = { 0, 1, 2, 3 };
    static const uint32_t bgra[4] = { 2, 1, 0, 3 };
    auto u8n = [](float v, uint32_t) { return unorm8(v); };
    auto u8s = [](float v, uint32_t) { return unorm8(linear_to_srgb(v)); };
    auto u8i = [](float, uint32_t r) { return uint8_t(r); };
    auto u16n = [](float v, uint32_t) { return unorm16(v); };
    auto f16 = [](float v, uint32_t) { return to_half(v); };
    auto u16i = [](float, uint32_t r) { return uint16_t(r); };
    auto f32 = [](float v, uint32_t) { return v; };
    auto u32i = [](float, uint32_t r) { return r; };

    switch (f) {
    case 0xc0: case 0xc3: bytes(rgba, 4, f32, 4); break;        /* R32G32B32A32_FLOAT */
    case 0xc1: case 0xc2: case 0xc4: case 0xc5:
        bytes(rgba, 4, u32i, 4); break;                          /* R32G32B32A32_[SU]INT */
    case 0xc6: bytes(rgba, 4, u16n, 2); break;                   /* R16G16B16A16_UNORM */
    case 0xc8: case 0xc9: bytes(rgba, 4, u16i, 2); break;        /* R16G16B16A16_[SU]INT */
    case 0xca: case 0xce: bytes(rgba, 4, f16, 2); break;         /* R16G16B16A16_FLOAT */
    case 0xcb: bytes(rgba, 2, f32, 4); break;                    /* R32G32_FLOAT */
    case 0xcc: case 0xcd: bytes(rgba, 2, u32i, 4); break;        /* R32G32_[SU]INT */
    case 0xcf: case 0xe6: bytes(bgra, 4, u8n, 1); break;         /* A8R8G8B8_UNORM */
    case 0xd0: case 0xe7:                                        /* A8R8G8B8_SRGB */
        bytes(bgra, 3, u8s, 1);
        put(p.pixel, 3, unorm8(c[3]));
        mask_bytes(p, 3, 3, 1);
        break;
    case 0xd5: case 0xf9: bytes(rgba, 4, u8n, 1); break;         /* A8B8G8R8_UNORM */
    case 0xd6: case 0xfa:                                        /* A8B8G8R8_SRGB */
        bytes(rgba, 3, u8s, 1);
        put(p.pixel, 3, unorm8(c[3]));
        mask_bytes(p, 3, 3, 1);
        break;
    case 0xd8: case 0xd9: bytes(rgba, 4, u8i, 1); break;         /* A8B8G8R8_[SU]INT */
    case 0xda: bytes(rgba, 2, u16n, 2); break;                   /* R16G16_UNORM */
    case 0xdc: case 0xdd: bytes(rgba, 2, u16i, 2); break;        /* R16G16_[SU]INT */
    case 0xde: bytes(rgba, 2, f16, 2); break;                    /* R16G16_FLOAT */
    case 0xe3: case 0xe4: bytes(rgba, 1, u32i, 4); break;        /* R32_[SU]INT */
    case 0xe5: bytes(rgba, 1, f32, 4); break;                    /* R32_FLOAT */
    case 0xea: bytes(rgba, 2, u8n, 1); break;                    /* R8G8_UNORM */
    case 0xec: case 0xed: bytes(rgba, 2, u8i, 1); break;         /* R8G8_[SU]INT */
    case 0xee: bytes(rgba, 1, u16n, 2); break;                   /* R16_UNORM */
    case 0xf0: case 0xf1: bytes(rgba, 1, u16i, 2); break;        /* R16_[SU]INT */
    case 0xf2: bytes(rgba, 1, f16, 2); break;                    /* R16_FLOAT */
    case 0xf3: bytes(rgba, 1, u8n, 1); break;                    /* R8_UNORM */
    case 0xf5: case 0xf6: bytes(rgba, 1, u8i, 1); break;         /* R8_[SU]INT */
    case 0xd1: {                                                 /* A2B10G10R10_UNORM */
        auto u10 = [](float v) { return uint32_t(std::lround(std::clamp(v, 0.0f, 1.0f) * 1023.0f)); };
        const uint32_t a = uint32_t(std::lround(std::clamp(c[3], 0.0f, 1.0f) * 3.0f));
        put(p.pixel, 0, u10(c[0]) | (u10(c[1]) << 10) | (u10(c[2]) << 20) | (a << 30));
        for (auto &m : p.channel_mask) {
            std::fill_n(m.begin(), 4, 0xff);
        }
        break;
    }
    case 0xe0: {                                                 /* B10G11R11_FLOAT */
        /* Unsigned floats: a half's exponent, with 6 or 5 bits of its mantissa. */
        auto uf = [](float v, uint32_t drop) { return uint32_t(to_half(std::max(v, 0.0f)) >> drop); };
        put(p.pixel, 0, uf(c[0], 4) | (uf(c[1], 4) << 11) | (uf(c[2], 5) << 22));
        for (auto &m : p.channel_mask) {
            std::fill_n(m.begin(), 4, 0xff);
        }
        break;
    }
    case 0xe8: {                                                 /* R5G6B5_UNORM */
        auto un = [](float v, float max) { return uint32_t(std::lround(std::clamp(v, 0.0f, 1.0f) * max)); };
        put(p.pixel, 0, uint16_t((un(c[0], 31) << 11) | (un(c[1], 63) << 5) | un(c[2], 31)));
        for (auto &m : p.channel_mask) {
            std::fill_n(m.begin(), 2, 0xff);
        }
        break;
    }
    default:
        return std::nullopt;
    }
    return p;
}

std::optional<PackedDepth> pack_depth(uint32_t f, float depth, uint8_t stencil)
{
    PackedDepth p{};
    const uint32_t d24 = uint32_t(std::lround(std::clamp(depth, 0.0f, 1.0f) * 16777215.0f));
    auto put32 = [&](uint32_t offset, uint32_t value) {
        std::memcpy(p.pixel.data() + offset, &value, sizeof(value));
    };

    switch (f) {
    case 0x0a: /* Z32_FLOAT */
        p.bytes_per_pixel = 4;
        std::memcpy(p.pixel.data(), &depth, sizeof(depth));
        std::fill_n(p.depth_mask.begin(), 4, 0xff);
        break;
    case 0x13: { /* Z16_UNORM */
        p.bytes_per_pixel = 2;
        const uint16_t d16 = uint16_t(std::lround(std::clamp(depth, 0.0f, 1.0f) * 65535.0f));
        std::memcpy(p.pixel.data(), &d16, sizeof(d16));
        std::fill_n(p.depth_mask.begin(), 2, 0xff);
        break;
    }
    case 0x14: /* Z24_UNORM_S8_UINT: stencil in bits 0-7, depth in 8-31 */
        p.bytes_per_pixel = 4;
        put32(0, (d24 << 8) | stencil);
        p.stencil_mask[0] = 0xff;
        std::fill_n(p.depth_mask.begin() + 1, 3, 0xff);
        break;
    case 0x15: /* X8Z24_UNORM */
    case 0x16: /* S8Z24_UNORM: depth in bits 0-23, stencil in 24-31 */
        p.bytes_per_pixel = 4;
        put32(0, d24 | (uint32_t(stencil) << 24));
        std::fill_n(p.depth_mask.begin(), 3, 0xff);
        if (f == 0x16) {
            p.stencil_mask[3] = 0xff;
        }
        break;
    case 0x17: /* S8_UINT */
        p.bytes_per_pixel = 1;
        p.pixel[0] = stencil;
        p.stencil_mask[0] = 0xff;
        break;
    case 0x19: /* Z32_FLOAT_X24S8_UINT */
        p.bytes_per_pixel = 8;
        std::memcpy(p.pixel.data(), &depth, sizeof(depth));
        p.pixel[4] = stencil;
        std::fill_n(p.depth_mask.begin(), 4, 0xff);
        p.stencil_mask[4] = 0xff;
        break;
    default:
        return std::nullopt;
    }
    return p;
}

} // namespace tegra_gpu
