/*
 * Tegra X1 GM20B GPU core: texture headers (TIC) and formats.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#pragma once

#include <cstdint>
#include <optional>

namespace tegra_gpu {

/* Host formats textures are uploaded as; the renderer maps them. */
enum class HostFormat : uint32_t {
    RGBA8, RGBA8_SRGB, RGBA8_SNORM, RGBA8UI,
    B5G6R5, A1B5G5R5, A5B5G5R1, A4B4G4R4, RGB10A2,
    R8, R8_SNORM, R8UI, RG8, RG8_SNORM,
    RGBA16F, RGBA16, R16F, R16, RG16F, RG16,
    R11G11B10F, RGB9E5, RGBA32F, RGBA32UI, R32F, R32UI,
    BC1, BC1_SRGB, BC2, BC2_SRGB, BC3, BC3_SRGB,
    BC4, BC4_SNORM, BC5, BC5_SNORM, BC6H_UF16, BC7, BC7_SRGB,
    /* From here on only the image cache uses them (images.h). */
    BC6H_SF16,
    RGBA8I, RGB10A2UI, R8I, RG8UI, RG8I, R16_SNORM, R16UI, R16I, RG16_SNORM, RG16UI, RG16I,
    RGBA16_SNORM, RGBA16UI, RGBA16I, R32I, RG32F, RG32UI, RG32I, RGBA32I,
    /* Render target formats with red and blue swapped. */
    BGRA8, BGRA8_SRGB, BGR10A2, R5G6B5, A1R5G5B5,
    /* D24S8: depth in the high bits, S8D24: in the low ones. */
    D16, D24S8, S8D24, D32F, D32FS8, S8,
};

struct TextureFormat {
    HostFormat host;
    uint32_t block_width;  /* texels per block, 1 if uncompressed */
    uint32_t block_height;
    uint32_t block_bytes;
    bool compressed; /* uploaded as compressed blocks */
    bool astc;       /* decoded to RGBA8 before upload */
};

/* A decoded texture header. */
struct Tic {
    uint32_t raw[8];

    uint32_t format() const { return raw[0] & 0x7f; }
    uint32_t r_type() const { return (raw[0] >> 7) & 7; }
    /* Swizzle source of component @c (0..3). */
    uint32_t swizzle(uint32_t c) const { return (raw[0] >> (19 + 3 * c)) & 7; }
    uint64_t address() const { return raw[1] | (uint64_t(raw[2] & 0xffff) << 32); }
    uint32_t header_version() const { return (raw[2] >> 21) & 7; }
    bool pitch_linear() const { return header_version() == 1 || header_version() == 2; }
    /* The load/store hint. The Switch 1 driver of Switch 2 sets it on textures in the
     * GOB layout of Maxwell, which games write with the CPU. */
    bool maxwell_gobs() const { return (raw[2] >> 24) & 1; }
    uint32_t pitch() const { return (raw[3] & 0xffff) << 5; }
    uint32_t block_height_log2() const { return (raw[3] >> 3) & 7; }
    uint32_t block_depth_log2() const { return (raw[3] >> 6) & 7; }
    uint32_t tile_width_spacing() const { return (raw[3] >> 10) & 7; }
    uint32_t levels() const { return pitch_linear() ? 1 : ((raw[3] >> 28) & 0xf) + 1; }
    uint32_t width() const { return (raw[4] & 0xffff) + 1; }
    bool srgb() const { return (raw[4] >> 22) & 1; }
    uint32_t type() const { return (raw[4] >> 23) & 0xf; }
    uint32_t height() const { return (raw[5] & 0xffff) + 1; }
    uint32_t depth() const { return ((raw[5] >> 16) & 0x3fff) + 1; }
    uint32_t base_layer() const
    {
        return ((raw[4] >> 16) & 7) | (((raw[2] >> 16) & 0x1f) << 3) | ((raw[2] >> 29) << 8);
    }
    uint32_t min_level() const { return raw[7] & 0xf; }
    uint32_t max_level() const { return (raw[7] >> 4) & 0xf; }
    bool is_buffer() const { return header_version() == 0; }
    uint32_t buffer_elements() const
    {
        return (((raw[3] & 0xffff) << 16) | (raw[4] & 0xffff)) + 1;
    }
};

std::optional<TextureFormat> texture_format(const Tic &tic);

/*
 * Block height (log2, in GOBs) of level @level of a block linear texture:
 * levels of mipmapped textures use less than the header's when small.
 */
uint32_t texture_level_block_height(const Tic &tic, const TextureFormat &format, uint32_t level);

/* Bytes from one layer of a block linear texture to the next. */
uint64_t texture_layer_stride(const Tic &tic, const TextureFormat &format);

/* Where shaders find texture headers and samplers. */
struct TexturePools {
    uint64_t headers = 0, samplers = 0;
    uint32_t header_limit = 0, sampler_limit = 0;
    bool via_header = false;
};

} // namespace tegra_gpu
