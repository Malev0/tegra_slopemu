/*
 * Tegra X1 GM20B GPU core: images in guest memory, kept by the renderer.
 *
 * The layout rules are those of yuzu's video_core/texture_cache/util.cpp.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#include "images.h"

#include <algorithm>
#include <cstdio>
#include <chrono>
#include <cstdlib>
#include <cstring>

#include "../../../include/t239_perf.h"
#include "channel.h"
#include "core.h"
#include "renderer.h"
#include "video_core/textures/astc.h"

namespace tegra_gpu {

namespace {

constexpr uint32_t kPieceShift = 20;
constexpr uint64_t kPage = 4096;
constexpr uint64_t kMaxImageBytes = 512ull << 20;
constexpr uint64_t kMaxBytes = 3072ull << 20;
constexpr size_t kMaxImages = 16384;
/* More than one draw or dispatch can use, so that eviction leaves those of the current one. */
constexpr uint64_t kRecentUses = 1024;

uint32_t div_ceil(uint32_t a, uint32_t b)
{
    return (a + b - 1) / b;
}

uint64_t align_up(uint64_t value, uint64_t alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

/* A block dimension (log2, of units) that is no larger than needed for @size. */
uint32_t shrink(uint32_t shift, uint32_t unit, uint32_t size)
{
    while (shift && (unit << (shift - 1)) >= size) {
        shift--;
    }
    return shift;
}

uint64_t piece_key(uint64_t pdb, uint64_t piece)
{
    return (pdb << 24) ^ piece;
}

} // namespace

bool ImageDesc::finish()
{
    if (!width || !height || !depth || !layers || !levels || !block_bytes || layers > 2048 ||
        width > 32768 || height > 32768 || depth > 16384) {
        return false;
    }
    uint32_t most = 1;
    while (most < kMaxLevels && ((width | height | depth) >> most)) {
        most++;
    }
    levels = std::min(levels, most);

    if (pitch_linear) {
        layers = levels = 1;
        ImageLevel &l = level[0];
        l = {};
        l.width = width;
        l.height = height;
        l.depth = 1;
        l.blocks_x = div_ceil(width, block_w);
        l.blocks_y = div_ceil(height, block_h);
        l.size = uint64_t(l.blocks_y - 1) * pitch + uint64_t(l.blocks_x) * block_bytes;
        size = layer_stride = l.size;
        return size && size <= kMaxImageBytes;
    }

    uint64_t total = 0;
    for (uint32_t i = 0; i < levels; i++) {
        ImageLevel &l = level[i];
        l.offset = total;
        l.width = std::max(width >> i, 1u);
        l.height = std::max(height >> i, 1u);
        l.depth = std::max(depth >> i, 1u);
        l.blocks_x = div_ceil(l.width, block_w);
        l.blocks_y = div_ceil(l.height, block_h);
        const uint32_t row = l.blocks_x * block_bytes;
        l.gobs_x = div_ceil(row, 64);
        if (row > (64u << tile_spacing) && l.blocks_y > (8u << block_height) &&
            l.depth >= (1u << block_depth)) {
            l.gobs_x = uint32_t(align_up(l.gobs_x, 1u << tile_spacing));
        }
        if (levels == 1) {
            l.block_height = block_height;
            l.block_depth = block_depth;
        } else {
            l.block_height = shrink(block_height, 8, l.blocks_y);
            l.block_depth = shrink(block_depth, 1, l.depth);
        }
        const uint32_t tiles_y = div_ceil(div_ceil(l.blocks_y, 8), 1u << l.block_height);
        const uint32_t tiles_z = div_ceil(l.depth, 1u << l.block_depth);
        l.size = (uint64_t(l.gobs_x) * tiles_y * tiles_z) << (9 + l.block_height + l.block_depth);
        total += l.size;
    }
    if (layer_stride < total) {
        uint32_t bh = block_height, bd = block_depth, shift;
        if (tile_spacing) {
            shift = 9 + tile_spacing + bh + bd;
        } else {
            const uint32_t rows = div_ceil(height, block_h) * block_h;
            bh = shrink(bh, 8, rows);
            bd = shrink(bd, 1, depth);
            shift = 9 + bh + bd;
        }
        layer_stride = align_up(total, 1ull << shift);
    }
    size = (layers - 1) * layer_stride + total;
    return size <= kMaxImageBytes;
}

HostFormat format_without_bgr(HostFormat f, bool &bgr)
{
    using H = HostFormat;
    bgr = true;
    switch (f) {
    case H::BGRA8: return H::RGBA8;
    case H::BGRA8_SRGB: return H::RGBA8_SRGB;
    case H::BGR10A2: return H::RGB10A2;
    case H::R5G6B5: return H::B5G6R5;
    case H::A1R5G5B5: return H::A1B5G5R5;
    default: bgr = false; return f;
    }
}

bool format_is_depth(HostFormat f)
{
    using H = HostFormat;
    return f == H::D16 || f == H::D24S8 || f == H::S8D24 || f == H::D32F || f == H::D32FS8 ||
           f == H::S8;
}

bool format_is_integer(HostFormat f)
{
    using H = HostFormat;
    switch (f) {
    case H::RGBA8UI: case H::R8UI: case H::RGBA32UI: case H::R32UI: case H::RGBA8I:
    case H::RGB10A2UI: case H::R8I: case H::RG8UI: case H::RG8I: case H::R16UI: case H::R16I:
    case H::RG16UI: case H::RG16I: case H::RGBA16UI: case H::RGBA16I: case H::R32I:
    case H::RG32UI: case H::RG32I: case H::RGBA32I:
        return true;
    default:
        return false;
    }
}

/* OpenGL's texture view classes; formats in none are only compatible with themselves. */
uint32_t format_class(HostFormat f)
{
    using H = HostFormat;
    bool bgr;
    f = format_without_bgr(f, bgr);
    switch (f) {
    case H::RGBA32F: case H::RGBA32UI: case H::RGBA32I:
        return 128;
    case H::RGBA16F: case H::RGBA16: case H::RGBA16_SNORM: case H::RGBA16UI: case H::RGBA16I:
    case H::RG32F: case H::RG32UI: case H::RG32I:
        return 64;
    case H::RGBA8: case H::RGBA8_SRGB: case H::RGBA8_SNORM: case H::RGBA8UI: case H::RGBA8I:
    case H::RGB10A2: case H::RGB10A2UI: case H::RG16F: case H::RG16: case H::RG16_SNORM:
    case H::RG16UI: case H::RG16I: case H::R11G11B10F: case H::RGB9E5: case H::R32F:
    case H::R32UI: case H::R32I:
        return 32;
    case H::R16F: case H::R16: case H::R16_SNORM: case H::R16UI: case H::R16I: case H::RG8:
    case H::RG8_SNORM: case H::RG8UI: case H::RG8I:
        return 16;
    case H::R8: case H::R8_SNORM: case H::R8UI: case H::R8I:
        return 8;
    case H::BC1: case H::BC1_SRGB: return 1001;
    case H::BC2: case H::BC2_SRGB: return 1002;
    case H::BC3: case H::BC3_SRGB: return 1003;
    case H::BC4: case H::BC4_SNORM: return 1004;
    case H::BC5: case H::BC5_SNORM: return 1005;
    case H::BC6H_SF16: case H::BC6H_UF16: return 1006;
    case H::BC7: case H::BC7_SRGB: return 1007;
    default:
        return 2000 + uint32_t(f);
    }
}

std::optional<ImageFormat> color_target_format(uint32_t f)
{
    using H = HostFormat;
    switch (f) {
    case 0xc0: case 0xc3: return ImageFormat{ H::RGBA32F, 16 };
    case 0xc1: case 0xc4: return ImageFormat{ H::RGBA32I, 16 };
    case 0xc2: case 0xc5: return ImageFormat{ H::RGBA32UI, 16 };
    case 0xc6: return ImageFormat{ H::RGBA16, 8 };
    case 0xc7: return ImageFormat{ H::RGBA16_SNORM, 8 };
    case 0xc8: return ImageFormat{ H::RGBA16I, 8 };
    case 0xc9: return ImageFormat{ H::RGBA16UI, 8 };
    case 0xca: case 0xce: return ImageFormat{ H::RGBA16F, 8 };
    case 0xcb: return ImageFormat{ H::RG32F, 8 };
    case 0xcc: return ImageFormat{ H::RG32I, 8 };
    case 0xcd: return ImageFormat{ H::RG32UI, 8 };
    case 0xcf: case 0xe6: return ImageFormat{ H::BGRA8, 4 };
    case 0xd0: case 0xe7: return ImageFormat{ H::BGRA8_SRGB, 4 };
    case 0xd1: return ImageFormat{ H::RGB10A2, 4 };
    case 0xd2: return ImageFormat{ H::RGB10A2UI, 4 };
    case 0xd5: case 0xf9: return ImageFormat{ H::RGBA8, 4 };
    case 0xd6: case 0xfa: return ImageFormat{ H::RGBA8_SRGB, 4 };
    case 0xd7: return ImageFormat{ H::RGBA8_SNORM, 4 };
    case 0xd8: return ImageFormat{ H::RGBA8I, 4 };
    case 0xd9: return ImageFormat{ H::RGBA8UI, 4 };
    case 0xda: return ImageFormat{ H::RG16, 4 };
    case 0xdb: return ImageFormat{ H::RG16_SNORM, 4 };
    case 0xdc: return ImageFormat{ H::RG16I, 4 };
    case 0xdd: return ImageFormat{ H::RG16UI, 4 };
    case 0xde: return ImageFormat{ H::RG16F, 4 };
    case 0xdf: return ImageFormat{ H::BGR10A2, 4 };
    case 0xe0: return ImageFormat{ H::R11G11B10F, 4 };
    case 0xe3: return ImageFormat{ H::R32I, 4 };
    case 0xe4: return ImageFormat{ H::R32UI, 4 };
    case 0xe5: return ImageFormat{ H::R32F, 4 };
    case 0xe8: return ImageFormat{ H::R5G6B5, 2 };
    case 0xe9: case 0xf8: return ImageFormat{ H::A1R5G5B5, 2 };
    case 0xea: return ImageFormat{ H::RG8, 2 };
    case 0xeb: return ImageFormat{ H::RG8_SNORM, 2 };
    case 0xec: return ImageFormat{ H::RG8I, 2 };
    case 0xed: return ImageFormat{ H::RG8UI, 2 };
    case 0xee: return ImageFormat{ H::R16, 2 };
    case 0xef: return ImageFormat{ H::R16_SNORM, 2 };
    case 0xf0: return ImageFormat{ H::R16I, 2 };
    case 0xf1: return ImageFormat{ H::R16UI, 2 };
    case 0xf2: return ImageFormat{ H::R16F, 2 };
    case 0xf3: return ImageFormat{ H::R8, 1 };
    case 0xf4: return ImageFormat{ H::R8_SNORM, 1 };
    case 0xf5: return ImageFormat{ H::R8I, 1 };
    case 0xf6: return ImageFormat{ H::R8UI, 1 };
    default: return std::nullopt;
    }
}

std::optional<ImageFormat> depth_target_format(uint32_t f)
{
    using H = HostFormat;
    switch (f) {
    case 0x0a: return ImageFormat{ H::D32F, 4 };
    case 0x13: return ImageFormat{ H::D16, 2 };
    case 0x14: return ImageFormat{ H::D24S8, 4 };
    case 0x15: case 0x16: return ImageFormat{ H::S8D24, 4 };
    case 0x17: return ImageFormat{ H::S8, 1 };
    case 0x19: return ImageFormat{ H::D32FS8, 8 };
    default: return std::nullopt;
    }
}

std::optional<TextureFormat> image_texture_format(const Tic &tic)
{
    using H = HostFormat;
    enum : uint32_t { kSnorm = 1, kUnorm = 2, kSint = 3, kUint = 4, kFloat = 7 };
    const uint32_t t = tic.r_type();
    const auto plain = [](H host, uint32_t bytes) {
        return TextureFormat{ host, 1, 1, bytes, false, false };
    };
    switch (tic.format()) {
    case 0x01:
        if (t == kSint) return plain(H::RGBA32I, 16);
        break;
    case 0x03:
        if (t == kSnorm) return plain(H::RGBA16_SNORM, 8);
        if (t == kUint) return plain(H::RGBA16UI, 8);
        if (t == kSint) return plain(H::RGBA16I, 8);
        break;
    case 0x04:
        return plain(t == kFloat ? H::RG32F : t == kSint ? H::RG32I : H::RG32UI, 8);
    case 0x07: case 0x08:
        if (t == kSint) return plain(H::RGBA8I, 4);
        break;
    case 0x09:
        if (t == kUint) return plain(H::RGB10A2UI, 4);
        break;
    case 0x0c:
        if (t == kSnorm) return plain(H::RG16_SNORM, 4);
        if (t == kUint) return plain(H::RG16UI, 4);
        if (t == kSint) return plain(H::RG16I, 4);
        break;
    case 0x0f:
        if (t == kSint) return plain(H::R32I, 4);
        break;
    case 0x10: return TextureFormat{ H::BC6H_SF16, 4, 4, 16, true, false };
    case 0x18:
        if (t == kUint) return plain(H::RG8UI, 2);
        if (t == kSint) return plain(H::RG8I, 2);
        break;
    case 0x1b:
        if (t == kSnorm) return plain(H::R16_SNORM, 2);
        if (t == kUint) return plain(H::R16UI, 2);
        if (t == kSint) return plain(H::R16I, 2);
        break;
    case 0x1d:
        if (t == kSint) return plain(H::R8I, 1);
        break;
    case 0x0e: case 0x29: return plain(H::D24S8, 4);
    case 0x0d: case 0x2a: case 0x2b: return plain(H::S8D24, 4);
    case 0x05: case 0x30: return plain(H::D32FS8, 8);
    case 0x2f: return plain(H::D32F, 4);
    case 0x3a: return plain(H::D16, 2);
    }
    return texture_format(tic);
}

ImageCache::ImageCache(Core &core) : core_(core)
{
    const char *e = std::getenv("T239_GPU_EAGER_WB");
    eager_ = e && *e && *e != '0';
}

ImageCache::~ImageCache() = default;

template <typename F>
void ImageCache::for_overlaps(uint64_t pdb, uint64_t begin, uint64_t end, F &&f)
{
    std::vector<Image *> found;
    const uint64_t last = (end - 1) >> kPieceShift;
    for (uint64_t piece = begin >> kPieceShift; piece <= last; piece++) {
        auto it = pieces_.find(piece_key(pdb, piece));
        if (it == pieces_.end()) {
            continue;
        }
        for (Image *image : it->second) {
            if (image->pdb == pdb && image->begin < end && begin < image->end &&
                std::find(found.begin(), found.end(), image) == found.end()) {
                found.push_back(image);
            }
        }
    }
    for (Image *image : found) {
        f(*image);
    }
}

ImageCache::Image *ImageCache::find(uint64_t id)
{
    auto it = images_.find(id);
    return it != images_.end() ? it->second.get() : nullptr;
}

/* Whether @desc is some of the levels and layers of @image. */
bool ImageCache::contains(const Image &image, const ImageDesc &desc, uint32_t &level,
                          uint32_t &layer)
{
    const ImageDesc &d = image.desc;
    if (desc.address < d.address || format_class(desc.format) != format_class(d.format) ||
        desc.astc != d.astc || desc.is_1d != d.is_1d || desc.is_3d != d.is_3d ||
        desc.pitch_linear != d.pitch_linear || desc.block_bytes != d.block_bytes ||
        desc.block_w != d.block_w || desc.block_h != d.block_h ||
        (!d.pitch_linear && desc.turing_gobs != d.turing_gobs)) {
        return false;
    }
    if (d.pitch_linear) {
        level = layer = 0;
        return desc.address == d.address && desc.pitch == d.pitch && desc.width == d.width &&
               desc.height == d.height;
    }
    const uint64_t diff = desc.address - d.address;
    layer = d.layers > 1 ? uint32_t(diff / d.layer_stride) : 0;
    const uint64_t rest = diff - layer * d.layer_stride;
    if (layer + desc.layers > d.layers ||
        (desc.layers > 1 && desc.layer_stride != d.layer_stride)) {
        return false;
    }
    for (level = 0; level < d.levels; level++) {
        if (d.level[level].offset == rest) {
            break;
        }
    }
    if (level + desc.levels > d.levels) {
        return false;
    }
    const ImageLevel &a = d.level[level], &b = desc.level[0];
    return a.width == b.width && a.height == b.height && a.depth == b.depth &&
           a.gobs_x == b.gobs_x &&
           (a.block_height == b.block_height || a.blocks_y <= 8) &&
           (a.block_depth == b.block_depth || a.depth == 1);
}

/* T239_GPU_IMAGE_STRICT: 1: targets get what other shapes left too, 2: through memory only. */
static uint32_t strict()
{
    static const uint32_t mode = [] {
        const char *e = std::getenv("T239_GPU_IMAGE_STRICT");
        return e ? uint32_t(std::atoi(e)) : 0;
    }();
    return mode;
}

uint64_t ImageCache::part_begin(const Image &image, size_t part)
{
    const uint32_t layers = image.desc.layers;
    return image.begin + image.desc.offset(uint32_t(part / layers), uint32_t(part % layers));
}

uint64_t ImageCache::part_size(const Image &image, size_t part)
{
    return image.desc.level[part / image.desc.layers].size;
}

/* Whether part @part of @from changed after one of @parts of @to in the same memory. */
bool ImageCache::newer(const Image &from, size_t part, const Image &to, const Parts &parts)
{
    const uint64_t begin = part_begin(from, part), end = begin + part_size(from, part);
    for (size_t i = 0; i < to.ticks.size(); i++) {
        const uint32_t level = uint32_t(i / to.desc.layers), layer = uint32_t(i % to.desc.layers);
        if (level - parts.level >= parts.levels || layer - parts.layer >= parts.layers) {
            continue;
        }
        const uint64_t at = part_begin(to, i);
        if (at < end && begin < at + part_size(to, i) && to.ticks[i] < from.ticks[part]) {
            return true;
        }
    }
    return false;
}

/*
 * Whether part @part of @from is what a temporary image left behind where @to
 * has been drawn since: the first of @parts of @to is newer. Programs make
 * mipmaps from an image whose next levels still hold something else.
 */
bool ImageCache::superseded(const Image &from, size_t part, const Image &to, const Parts &parts)
{
    const uint64_t begin = part_begin(from, part), end = begin + part_size(from, part);
    bool any = false;
    for (uint32_t n = 0; n < parts.layers; n++) {
        const size_t i = size_t(parts.level) * to.desc.layers + parts.layer + n;
        if (i >= to.ticks.size()) {
            break;
        }
        const uint64_t at = part_begin(to, i);
        if (at < end && begin < at + part_size(to, i)) {
            if (to.ticks[i] < from.ticks[part]) {
                return false;
            }
            any = true;
        }
    }
    return any;
}

int64_t ImageCache::same_part(const Image &from, size_t part, const Image &to)
{
    if (strict() & 2) {
        return -1;
    }
    const ImageDesc &a = from.desc, &b = to.desc;
    bool bgr_a, bgr_b;
    format_without_bgr(a.format, bgr_a);
    format_without_bgr(b.format, bgr_b);
    if (format_class(a.format) != format_class(b.format) || bgr_a != bgr_b || a.astc || b.astc ||
        a.is_1d || b.is_1d || a.is_3d != b.is_3d || a.pitch_linear != b.pitch_linear ||
        a.block_bytes != b.block_bytes || (a.pitch_linear && a.pitch != b.pitch) ||
        (!a.pitch_linear && a.turing_gobs != b.turing_gobs)) {
        return -1;
    }
    const uint64_t begin = part_begin(from, part);
    const ImageLevel &x = a.level[part / a.layers];
    for (size_t i = 0; i < to.ticks.size(); i++) {
        const ImageLevel &y = b.level[i / b.layers];
        if (part_begin(to, i) != begin || x.depth != y.depth) {
            continue;
        }
        if (a.block_w > 1 && (x.width != y.width || x.height != y.height)) {
            continue;
        }
        if (!a.pitch_linear &&
            (x.gobs_x != y.gobs_x || x.block_depth != y.block_depth ||
             (x.block_height != y.block_height && (x.blocks_y > 8 || y.blocks_y > 8)))) {
            continue;
        }
        return int64_t(i);
    }
    return -1;
}

/* Put an image on the list of changed ones, or take it off. */
void ImageCache::list_dirty(Image &image, bool dirty)
{
    if (dirty) {
        dirty_list_.push_back(&image);
    } else {
        std::erase(dirty_list_, &image);
    }
    for (uint64_t p = image.begin >> kPieceShift; p <= (image.end - 1) >> kPieceShift; p++) {
        dirty_pieces_[p % dirty_pieces_.size()] += dirty ? 1 : -1;
    }
    dirty_images_ = uint32_t(dirty_list_.size());
}

/* Whether a changed image may be in [va, va + len) of some address space; without the lock. */
bool ImageCache::maybe_dirty(uint64_t va, uint64_t len) const
{
    if (!dirty_images_.load(std::memory_order_relaxed)) {
        return false;
    }
    for (uint64_t p = va >> kPieceShift; p <= (va + len - 1) >> kPieceShift; p++) {
        if (dirty_pieces_[p % dirty_pieces_.size()].load(std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

void ImageCache::clean_part(Image &image, size_t part)
{
    if (image.dirty[part]) {
        image.dirty[part] = 0;
        if (!--image.dirty_count) {
            list_dirty(image, false);
        }
    }
}

/* Give @to what is newer in @from, without memory. */
void ImageCache::copy_parts(Image &from, Image &to)
{
    for (size_t i = 0; i < from.dirty.size(); i++) {
        if (!from.dirty[i]) {
            continue;
        }
        const int64_t same = same_part(from, i, to);
        if (same < 0) {
            continue;
        }
        const ImageLevel &x = from.desc.level[i / from.desc.layers];
        const ImageLevel &y = to.desc.level[same / to.desc.layers];
        if (from.ticks[i] > to.ticks[same]) {
            ImageCopy copy;
            copy.from = from.id;
            copy.from_level = uint32_t(i / from.desc.layers);
            copy.from_layer = uint32_t(i % from.desc.layers);
            copy.to = to.id;
            copy.to_level = uint32_t(same / to.desc.layers);
            copy.to_layer = uint32_t(same % to.desc.layers);
            copy.width = std::min(x.width, y.width);
            copy.height = std::min(x.height, y.height);
            copy.depth = x.depth;
            core_.copy_image(copy);
            log_transfer("copy", "same place", from.desc, &to.desc);
            to.ticks[same] = from.ticks[i];
            to.rendered = true;
            if (!to.dirty[same]) {
                to.dirty[same] = 1;
                if (!to.dirty_count++) {
                    list_dirty(to, true);
                }
            }
        }
        /* One of them writes it to memory; the other if that would lose some of it. */
        if (from.ticks[i] == to.ticks[same] && to.dirty[same] && y.width >= x.width &&
            y.height >= x.height) {
            clean_part(from, i);
        }
    }
}

ImageCache::Image *ImageCache::create(GpuMemory &from, const ImageDesc &desc)
{
    auto owned = std::make_unique<Image>();
    Image *image = owned.get();
    image->id = next_id_++;
    image->pdb = from.pdb();
    std::unique_ptr<GpuMemory> &space = spaces_[from.pdb()];
    if (!space) {
        space = std::make_unique<GpuMemory>(from.clone());
    }
    image->memory = space.get();
    image->desc = desc;
    image->begin = desc.address;
    image->end = desc.address + desc.size;
    image->dirty.assign(size_t(desc.levels) * desc.layers, 0);
    image->ticks.assign(image->dirty.size(), 0);
    image->last_use = ++use_;
    for (uint64_t p = image->begin >> kPieceShift; p <= (image->end - 1) >> kPieceShift; p++) {
        pieces_[piece_key(image->pdb, p)].push_back(image);
    }
    bytes_ += desc.size;
    images_.emplace(image->id, std::move(owned));
    core_.create_image(image->id, desc);
    generation_++;
    return image;
}

void ImageCache::drop_dirty(Image &image)
{
    if (image.dirty_count) {
        std::fill(image.dirty.begin(), image.dirty.end(), 0);
        image.dirty_count = 0;
        list_dirty(image, false);
    }
}

void ImageCache::remove(Image *image)
{
    write_back(*image, "removed");
    drop_dirty(*image);
    for (uint64_t p = image->begin >> kPieceShift; p <= (image->end - 1) >> kPieceShift; p++) {
        auto it = pieces_.find(piece_key(image->pdb, p));
        if (it != pieces_.end()) {
            std::erase(it->second, image);
            if (it->second.empty()) {
                pieces_.erase(it);
            }
        }
    }
    bytes_ -= image->desc.size;
    removals_++;
    core_.drop_image(image->id);
    generation_++;
    images_.erase(image->id);
}

uint64_t ImageCache::acquire(GpuMemory &memory, const ImageDesc &desc, Use use, uint32_t &level,
                             uint32_t &layer, const Parts &parts_used)
{
    std::lock_guard lock(mutex_);
    const uint64_t begin = desc.address, end = desc.address + desc.size;
    if (!desc.size) {
        return 0;
    }
    std::vector<Image *> overlaps;
    for_overlaps(memory.pdb(), begin, end, [&](Image &image) { overlaps.push_back(&image); });

    Image *image = nullptr;
    bool bgr = false;
    format_without_bgr(desc.format, bgr);
    for (Image *o : overlaps) {
        uint32_t l, n;
        bool other_bgr;
        format_without_bgr(o->desc.format, other_bgr);
        if (contains(*o, desc, l, n) && (use == Use::Read || bgr == other_bgr) &&
            (!image || o->desc.size > image->desc.size)) {
            image = o;
            level = l;
            layer = n;
        }
    }
    std::vector<Image *> parts;
    if (!image) {
        /* Images that are part of the new one become views of it. */
        Image probe;
        probe.desc = desc;
        for (Image *o : overlaps) {
            uint32_t l, n;
            if (contains(probe, o->desc, l, n)) {
                parts.push_back(o);
            }
        }
        image = create(memory, desc);
        level = layer = 0;
    }
    image->last_use = ++use_;
    const bool whole = desc.levels == image->desc.levels && desc.layers == image->desc.layers;
    if (use == Use::Overwrite && !whole) {
        use = Use::Write;
    }
    Parts used = parts_used; /* now of @image */
    used.levels = std::min(used.levels, desc.levels - std::min(used.level, desc.levels));
    used.layers = std::min(used.layers, desc.layers - std::min(used.layer, desc.layers));
    used.level += level;
    used.layer += layer;
    const auto sync_copies = [&] {
        if (!sync(*image, use)) {
            return false;
        }
        if (use != Use::Overwrite) {
            for (Image *o : overlaps) {
                if (o != image && o->dirty_count) {
                    copy_parts(*o, *image);
                }
            }
        }
        return true;
    };
    bool ok = sync_copies();
    if (ok && (use == Use::Read || (use == Use::Write && (strict() & 1)))) {
        /* What the renderer has in another shape has to go through memory. */
        bool again = false;
        for (Image *o : overlaps) {
            if (o == image) {
                continue;
            }
            o->shared = true;
            for (size_t i = 0; i < o->dirty.size(); i++) {
                if (o->dirty[i] && newer(*o, i, *image, used) && same_part(*o, i, *image) < 0 &&
                    !superseded(*o, i, *image, used)) {
                    write_back(*o, "overlap", &desc);
                    again = true;
                    break;
                }
            }
        }
        if (again) {
            image->epoch = 0;
            ok = sync_copies();
        }
    }
    if (!ok) {
        remove(image);
        return 0;
    }
    if (use == Use::Write) {
        for (Image *o : overlaps) {
            for (size_t i = 0; o != image && i < o->dirty.size(); i++) {
                if (o->dirty[i] && newer(*o, i, *image, used)) {
                    log_transfer("skip", "target", o->desc, &desc);
                    break;
                }
            }
        }
    }
    for (Image *o : parts) {
        remove(o);
    }
    const uint64_t id = image->id;
    evict();
    return id;
}

/* Make the renderer's contents those of memory, unless they are newer. */
bool ImageCache::sync(Image &image, Use use)
{
    if (image.synced && image.epoch == epoch_) {
        return true;
    }
    uint64_t seq;
    std::vector<uint64_t> runs;
    core_.buffers().on_access(image.pdb, image.begin, image.desc.size, false);
    if (!image.runs.empty() && image.mapping == image.memory->mapping()) {
        runs = image.runs;
        seq = image.memory->runs_seq(runs);
    } else if (!image.memory->write_seq(image.begin, image.desc.size, seq, &runs)) {
        return false;
    }
    if (dirty_images_.load(std::memory_order_relaxed)) {
        /* Another program may have drawn to the same memory. */
        if (write_back_runs(image.pdb, runs)) {
            image.memory->write_seq(image.begin, image.desc.size, seq, &runs);
        }
    }
    image.epoch = epoch_;
    if (runs == image.runs) {
        image.mapping = image.memory->mapping();
    }
    if (image.synced && seq <= image.seq && runs == image.runs) {
        return true;
    }
    if (image.dirty_count) {
        if (runs == image.runs && use != Use::Overwrite) {
            write_back(image, "memory changed"); /* all but what is newer in memory */
            if (!image.memory->write_seq(image.begin, image.desc.size, seq, &runs)) {
                return false;
            }
        } else {
            drop_dirty(image); /* that memory is something else now, or about to be */
        }
    }
    image.runs = std::move(runs);
    image.mapping = image.memory->mapping();
    image.seq = seq;
    /* Not newer than what others have changed and memory does not have yet. */
    uint64_t tick = ++tick_;
    if (dirty_images_.load(std::memory_order_relaxed)) {
        for_overlaps(image.pdb, image.begin, image.end, [&](Image &o) {
            for (size_t i = 0; &o != &image && i < o.dirty.size(); i++) {
                if (o.dirty[i]) {
                    tick = std::min(tick, o.ticks[i] - 1);
                }
            }
        });
    }
    std::fill(image.ticks.begin(), image.ticks.end(), tick);
    if (use != Use::Overwrite && !load(image)) {
        return false;
    }
    image.synced = true;
    return true;
}

bool ImageCache::load(Image &image)
{
    const ImageDesc &d = image.desc;
    log_transfer("load", image.synced ? "changed" : "new", d);
    ImageData data;
    data.bytes.resize(d.size);
    if (!image.memory->read(d.address, data.bytes.data(), d.size)) {
        return false;
    }
    if (d.astc) {
        std::vector<uint8_t> texels, blocks;
        size_t at = 0;
        for (uint32_t l = 0; l < d.levels; l++) {
            const ImageLevel &lv = d.level[l];
            const size_t layer_texels = size_t(lv.width) * lv.height * 4;
            texels.resize(at + layer_texels * d.layers);
            Surface s;
            s.width = lv.blocks_x;
            s.height = lv.blocks_y;
            s.bytes_per_pixel = d.block_bytes;
            s.block_height_log2 = lv.block_height;
            s.pitch_linear = d.pitch_linear;
            s.pitch = d.pitch;
            s.turing_color = d.turing_gobs;
            const uint32_t row = s.width * s.bytes_per_pixel;
            blocks.resize(size_t(row) * s.height);
            for (uint32_t n = 0; n < d.layers; n++) {
                const uint8_t *raw = data.bytes.data() + d.offset(l, n);
                for (uint32_t y = 0; y < s.height; y++) {
                    for (uint32_t xb = 0; xb < row; xb += d.block_bytes) {
                        std::memcpy(&blocks[size_t(y) * row + xb], raw + s.offset_bytes(xb, y),
                                    d.block_bytes);
                    }
                }
                Tegra::Texture::ASTC::Decompress(
                    blocks, lv.width, lv.height, 1, d.block_w, d.block_h,
                    std::span(texels).subspan(at, layer_texels));
                at += layer_texels;
            }
        }
        data.bytes = std::move(texels);
        data.linear = true;
    }
    core_.upload_image(image.id, std::move(data));
    return true;
}

void ImageCache::mark_dirty(const ImageView &view)
{
    std::lock_guard lock(mutex_);
    Image *image = find(view.image);
    if (!image) {
        return;
    }
    const bool first = !image->dirty_count;
    const uint32_t layers = image->desc.is_3d ? 1 : view.layers;
    const uint32_t layer = image->desc.is_3d ? 0 : view.layer;
    const uint64_t tick = ++tick_;
    for (uint32_t l = view.level; l < std::min(view.level + view.levels, image->desc.levels); l++) {
        for (uint32_t n = layer; n < std::min(layer + layers, image->desc.layers); n++) {
            const size_t part = size_t(l) * image->desc.layers + n;
            image->ticks[part] = tick;
            image->dirty_count += !image->dirty[part];
            image->dirty[part] = 1;
        }
    }
    image->rendered = true;
    if (first && image->dirty_count) {
        list_dirty(*image, true);
    }
    if (image->shared) {
        /* Views of the others that were looked up before have to be again. */
        image->shared = false;
        generation_++;
    }
}

/* T239_GPU_IMAGE_LOG=1: once a second, which images went through memory, and why. */
void ImageCache::log_transfer(const char *what, const char *why, const ImageDesc &d,
                              const ImageDesc *other)
{
    static const bool on = [] {
        const char *e = std::getenv("T239_GPU_IMAGE_LOG");
        return e && *e && *e != '0';
    }();
    if (!on) {
        return;
    }
    const auto name = [](const ImageDesc &i) {
        char s[160];
        snprintf(s, sizeof(s), "0x%llx+0x%llx %ux%ux%u fmt %u layers %u levels %u bh %u%s",
                 (unsigned long long)i.address, (unsigned long long)i.size, i.width, i.height,
                 i.depth, uint32_t(i.format), i.layers, i.levels, i.level[0].block_height,
                 i.pitch_linear ? " pitch" : "");
        return std::string(s);
    };
    transfers_[std::string(what) + " (" + why + ") " + name(d) +
               (other ? " for " + name(*other) : "")]++;
    const int64_t now = std::chrono::steady_clock::now().time_since_epoch() /
                        std::chrono::milliseconds(1);
    if (now - transfers_at_ >= 1000) {
        transfers_at_ = now;
        for (const auto &[text, count] : transfers_) {
            core_.log("gpu: image: %ux %s", count, text.c_str());
        }
        core_.log("gpu: image: ----");
        transfers_.clear();
    }
}

void ImageCache::write_back(Image &image, const char *why, const ImageDesc *other)
{
    if (!image.dirty_count) {
        return;
    }
    log_transfer("write", why, image.desc, other);
    core_.buffers().on_access(image.pdb, image.begin, image.desc.size, true);
    const ImageDesc &d = image.desc;
    const std::vector<uint8_t> dirty = image.dirty;
    drop_dirty(image);
    if (d.astc) {
        return;
    }
    /* What others changed before goes first, unless this covers it. */
    std::vector<Image *> others;
    for_overlaps(image.pdb, image.begin, image.end, [&](Image &o) {
        if (&o != &image) {
            others.push_back(&o);
        }
    });
    const auto each_older = [&](Image &o, auto &&f) {
        for (size_t i = 0; i < o.dirty.size(); i++) {
            const uint64_t begin = part_begin(o, i), end = begin + part_size(o, i);
            for (size_t j = 0; j < dirty.size(); j++) {
                const uint64_t at = part_begin(image, j), to = at + part_size(image, j);
                if (dirty[j] && begin < to && at < end && o.ticks[i] < image.ticks[j]) {
                    f(i, at <= begin && end <= to);
                }
            }
        }
    };
    for (Image *o : others) {
        if (o->dirty_count) {
            each_older(*o, [&](size_t i, bool covered) {
                if (covered) {
                    clean_part(*o, i);
                }
            });
            bool older = false;
            each_older(*o, [&](size_t i, bool) { older |= o->dirty[i] != 0; });
            if (older) {
                write_back(*o, "before another", &d);
            }
        }
    }
    /*
     * Those with contents that are as new or newer do not have to read what is
     * written now. If they also have older ones, both go to memory in order.
     */
    enum class Keep { No, Yes, Mixed };
    std::vector<std::pair<Image *, Keep>> keep;
    for (Image *o : others) {
        bool older = false;
        each_older(*o, [&](size_t, bool) { older = true; });
        uint64_t seq;
        const bool current = o->synced &&
                             o->memory->write_seq(o->begin, o->desc.size, seq) && seq <= o->seq;
        keep.emplace_back(o, !current ? Keep::No : !older ? Keep::Yes
                                      : o->dirty_count    ? Keep::Mixed : Keep::No);
    }
    core_.stats().flushes++;
    const int64_t start = t239_perf_begin();
    GpuMemory &memory = *image.memory;
    uint64_t seq = 0;
    std::vector<uint64_t> runs;
    if (!memory.write_seq(image.begin, d.size, seq, &runs) || runs != image.runs) {
        image.synced = false; /* no longer its memory */
        image.epoch = 0;
        generation_++;
        return;
    }
    /* Someone else wrote after we last looked: their pages stay as they are. */
    const bool conflict = seq > image.seq;
    bool ok = true;
    std::vector<uint8_t> raw;
    for (uint32_t l = 0; l < d.levels; l++) {
        const ImageLevel &lv = d.level[l];
        const uint32_t row = lv.blocks_x * d.block_bytes;
        const bool covers = d.pitch_linear ? d.pitch == row
                                           : row % 64 == 0 && row / 64 == lv.gobs_x &&
                                             lv.blocks_y % (8u << lv.block_height) == 0 &&
                                             lv.depth % (1u << lv.block_depth) == 0;
        for (uint32_t n = 0; n < d.layers; n++) {
            if (!dirty[size_t(l) * d.layers + n]) {
                continue;
            }
            const uint64_t at = image.begin + d.offset(l, n);
            raw.resize(lv.size);
            if ((!covers && !memory.read(at, raw.data(), raw.size())) ||
                !core_.read_image(image.id, l, n, raw)) {
                ok = false;
                continue;
            }
            if (!conflict) {
                ok &= memory.write(at, raw.data(), raw.size());
                continue;
            }
            for (uint64_t p = at; p < at + raw.size();) {
                const uint64_t next = std::min(align_up(p + 1, kPage), at + raw.size());
                uint64_t page_seq = 0;
                const bool own_page = p % kPage == 0 && next - p == kPage;
                if (!own_page || !memory.write_seq(p, next - p, page_seq) ||
                    page_seq <= image.seq) {
                    ok &= memory.write(p, raw.data() + (p - at), next - p);
                }
                p = next;
            }
        }
    }
    if (!ok) {
        core_.log_once("gpu: cannot write image at 0x%llx, %ux%u",
                       (unsigned long long)d.address, d.width, d.height);
    }
    if (conflict) {
        image.synced = false;
        image.epoch = 0;
        generation_++;
    } else {
        /* Our own writes: memory now matches. */
        memory.write_seq(image.begin, d.size, image.seq, &image.runs);
    }
    for (const auto &[o, current] : keep) {
        if (current != Keep::No) {
            o->memory->write_seq(o->begin, o->desc.size, o->seq);
        }
        if (current == Keep::Mixed) {
            write_back(*o, "after another", &d);
            o->synced = false;
        }
        if (current != Keep::Yes) {
            o->epoch = 0;
            generation_++;
        }
    }
    t239_perf_end(T239_PERF_READBACK, start);
}

void ImageCache::evict()
{
    if (bytes_ <= kMaxBytes && images_.size() <= kMaxImages) {
        return;
    }
    std::vector<Image *> old;
    for (auto &[id, image] : images_) {
        if (image->last_use + kRecentUses < use_) {
            old.push_back(image.get());
        }
    }
    std::sort(old.begin(), old.end(),
              [](const Image *a, const Image *b) { return a->last_use < b->last_use; });
    /* More than needed, so that it does not happen all the time. */
    for (Image *image : old) {
        if (bytes_ <= kMaxBytes / 4 * 3 && images_.size() <= kMaxImages / 4 * 3) {
            break;
        }
        remove(image);
    }
}

void ImageCache::flush()
{
    if (!dirty_images_.load(std::memory_order_relaxed)) {
        return;
    }
    std::lock_guard lock(mutex_);
    while (!dirty_list_.empty()) {
        write_back(*dirty_list_.back(), "flush");
    }
}

void ImageCache::flush_host(const uint64_t *runs, size_t count)
{
    if (!dirty_images_.load(std::memory_order_relaxed)) {
        return;
    }
    std::lock_guard lock(mutex_);
    const TegraGpuHost &host = core_.host();
    const std::vector<Image *> dirty = dirty_list_;
    for (Image *image : dirty) {
        bool overlaps = false;
        for (size_t j = 0; j < image->runs.size() && !overlaps; j += 2) {
            const uint64_t len = image->runs[j + 1];
            const auto begin = reinterpret_cast<uintptr_t>(
                host.phys_ram_ptr(host.opaque, image->runs[j], len, false));
            for (size_t i = 0; i < count && !overlaps; i++) {
                overlaps = !begin || (begin < runs[2 * i] + runs[2 * i + 1] &&
                                      runs[2 * i] < begin + len);
            }
        }
        if (overlaps) {
            write_back(*image, "other device");
        }
    }
}

void ImageCache::flush_visible()
{
    if (!dirty_images_.load(std::memory_order_relaxed)) {
        return;
    }
    std::lock_guard lock(mutex_);
    const std::vector<Image *> dirty = dirty_list_;
    for (Image *image : dirty) {
        if (eager_ || image->desc.pitch_linear) {
            write_back(*image, "visible");
        }
    }
}

bool ImageCache::start_copy(const void *host, uint32_t row_bytes, uint32_t height,
                            uint32_t block_height_log2, uint32_t &stride)
{
    std::lock_guard lock(mutex_);
    const auto age = [](const Image &image) {
        return *std::max_element(image.ticks.begin(), image.ticks.end());
    };
    /* The changed ones first: another program's view of the same buffer is older. */
    for (const bool dirty : { true, false }) {
        const Image *best = nullptr;
        for (auto &[id, owned] : images_) {
            Image &image = *owned;
            const ImageDesc &d = image.desc;
            if (!image.rendered || (image.dirty_count != 0) != dirty || d.pitch_linear || d.is_3d ||
                d.block_bytes != 4 || format_is_depth(d.format) ||
                d.level[0].block_height != block_height_log2 || d.width * 4 < row_bytes ||
                (d.width * 4 + 63) / 64 != (row_bytes + 63) / 64 || d.height < height) {
                continue;
            }
            GpuMemory &memory = *image.memory;
            if (memory.host_ptr(image.begin, 1, false) != host) {
                continue;
            }
            if (!dirty) {
                write_back_runs(image.pdb, image.runs);
                uint64_t seq;
                if (!image.synced || !memory.write_seq(image.begin, d.size, seq) ||
                    seq > image.seq) {
                    continue;
                }
            }
            if (!best || age(image) > age(*best)) {
                best = &image;
            }
        }
        if (best) {
            stride = best->desc.width * 4;
            return core_.start_image_copy(best->id);
        }
    }
    return false;
}

void ImageCache::reset()
{
    std::lock_guard lock(mutex_);
    while (!dirty_list_.empty()) {
        list_dirty(*dirty_list_.back(), false);
    }
    for (auto &[id, image] : images_) {
        core_.drop_image(id);
    }
    images_.clear();
    pieces_.clear();
    headers_.clear();
    dirty_images_ = 0;
    bytes_ = 0;
    generation_++;
}

void ImageCache::forget(GpuMemory &memory)
{
    std::lock_guard lock(mutex_);
    std::vector<Image *> gone;
    for (auto &[id, image] : images_) {
        if (image->pdb == memory.pdb()) {
            gone.push_back(image.get());
        }
    }
    for (Image *image : gone) {
        remove(image);
    }
    spaces_.erase(memory.pdb());
}

void ImageCache::next_epoch()
{
    std::lock_guard lock(mutex_);
    epoch_++;
    for (auto &[pdb, memory] : spaces_) {
        memory->flush_tlb();
    }
}

void ImageCache::on_access(GpuMemory &memory, uint64_t va, size_t len, bool is_write)
{
    if (!len || (!is_write && !maybe_dirty(va, len))) {
        return;
    }
    std::lock_guard lock(mutex_);
    if (!is_write) {
        for (size_t i = 0; i < dirty_list_.size();) { /* write_back() can clean others too */
            Image &image = *dirty_list_[i];
            if (image.pdb == memory.pdb() && va < image.end && va + len > image.begin) {
                write_back(image, "read");
                i = 0;
                continue;
            }
            i++;
        }
        return;
    }
    for_overlaps(memory.pdb(), va, va + len, [&](Image &image) {
        write_back(image, "written over");
        image.epoch = 0;
        generation_++;
    });
}

void ImageCache::on_read_runs(GpuMemory &memory, const std::vector<uint64_t> &runs)
{
    if (!dirty_images_.load(std::memory_order_relaxed)) {
        return;
    }
    std::lock_guard lock(mutex_);
    write_back_runs(memory.pdb(), runs);
}

/* Write what other address spaces than @pdb changed in physical memory; whether there was any. */
bool ImageCache::write_back_runs(uint64_t pdb, const std::vector<uint64_t> &runs)
{
    bool any = false;
    const std::vector<Image *> dirty = dirty_list_;
    for (Image *image : dirty) {
        if (image->pdb == pdb) {
            continue;
        }
        bool overlaps = false;
        for (size_t i = 0; i < runs.size() && !overlaps; i += 2) {
            for (size_t j = 0; j < image->runs.size() && !overlaps; j += 2) {
                overlaps = runs[i] < image->runs[j] + image->runs[j + 1] &&
                           image->runs[j] < runs[i] + runs[i + 1];
            }
        }
        if (overlaps) {
            write_back(*image, "other address space");
            any = true;
        }
    }
    return any;
}

void ImageCache::unsupported(Channel &channel, const char *what)
{
    channel.log_unimp("%s", what);
}

namespace {

bool read_header(GpuMemory &memory, const TexturePools &pools, uint32_t index, Tic &tic)
{
    return index <= pools.header_limit &&
           memory.read(pools.headers + index * 32ull, tic.raw, sizeof(tic.raw));
}

} // namespace

bool ImageCache::view_of_header(Channel &channel, const Tic &tic, Shader::TextureType type,
                                bool storage, Use use, ImageView &view)
{
    using T = Shader::TextureType;
    GpuMemory &memory = channel.memory();
    const auto format = image_texture_format(tic);
    if (!format) {
        if (tic.format()) {
            channel.log_unimp("texture format 0x%x, type %u", tic.format(), tic.r_type());
        }
        return false;
    }
    enum : uint32_t { k1D = 0, k2D = 1, k3D = 2, kCube = 3, k1DArray = 4, k2DArray = 5,
                      k2DNoMipmap = 7, kCubeArray = 8 };
    const uint32_t kind = tic.type();
    ImageDesc d;
    d.address = tic.address();
    d.format = format->host;
    d.astc = format->astc;
    d.block_bytes = format->block_bytes;
    d.block_w = format->block_width;
    d.block_h = format->block_height;
    d.width = tic.width();
    d.is_1d = kind == k1D || kind == k1DArray;
    d.is_3d = kind == k3D;
    d.height = d.is_1d ? 1 : tic.height();
    d.depth = d.is_3d ? tic.depth() : 1;
    d.levels = kind == k2DNoMipmap ? 1 : tic.levels();
    d.pitch_linear = tic.pitch_linear();
    d.pitch = tic.pitch();
    uint32_t layers = 1;
    if (kind == kCube || kind == kCubeArray) {
        layers = tic.depth() * 6;
    } else if (!d.is_3d) {
        layers = tic.depth();
    }
    d.layers = d.is_3d ? 1 : tic.base_layer() + layers;
    if (!d.pitch_linear) {
        d.block_height = tic.block_height_log2();
        d.block_depth = tic.block_depth_log2();
        d.tile_spacing = tic.tile_width_spacing();
        d.turing_gobs = channel.turing_color(d.address) && !tic.maxwell_gobs();
    }

    const bool shader_3d = type == T::Color3D;
    const bool shader_1d = type == T::Color1D || type == T::ColorArray1D;
    if (shader_3d != d.is_3d || shader_1d != d.is_1d) {
        channel.log_unimp("texture type %u used as %u", kind, uint32_t(type));
        return false;
    }
    if (!d.finish()) {
        channel.log_unimp("texture %ux%ux%u, %u layers, %u levels", d.width, d.height, d.depth,
                          d.layers, d.levels);
        return false;
    }
    uint32_t level = 0, layer = 0;
    Parts parts;
    parts.level = std::min(tic.min_level(), d.levels - 1);
    parts.levels = storage ? 1 : std::clamp(tic.max_level(), parts.level, d.levels - 1) -
                                     parts.level + 1;
    parts.layer = d.is_3d ? 0 : tic.base_layer();
    view.image = acquire(memory, d, use, level, layer, parts);
    if (!view.image) {
        channel.log_unimp("cannot read texture at 0x%llx, %llu bytes",
                          (unsigned long long)d.address, (unsigned long long)d.size);
        return false;
    }
    view.type = type == T::Color2DRect ? T::Color2D : type;
    view.format = format->host;
    const uint32_t min_level = std::min(tic.min_level(), d.levels - 1);
    const uint32_t max_level = std::clamp(tic.max_level(), min_level, d.levels - 1);
    view.level = level + min_level;
    view.levels = storage ? 1 : max_level - min_level + 1;
    view.layer = layer + (d.is_3d ? 0 : tic.base_layer());
    switch (type) {
    case T::ColorCube: view.layers = 6; break;
    case T::ColorArrayCube: view.layers = layers / 6 * 6; break;
    case T::ColorArray1D:
    case T::ColorArray2D: view.layers = layers; break;
    default: view.layers = 1; break;
    }
    const ImageLevel &l = d.level[min_level];
    view.width = l.width;
    view.height = l.height;
    if (view.layers == 0 || ((type == T::ColorCube || type == T::ColorArrayCube) &&
                             (layers < 6 || d.width != d.height))) {
        channel.log_unimp("cube texture of %u layers", layers);
        view.image = 0;
        return false;
    }

    for (uint32_t c = 0; c < 4; c++) {
        view.swizzle[c] = uint8_t(tic.swizzle(c));
    }
    if (format_is_depth(view.format)) {
        /* Depth and stencil are the first two components, in the order of the format. */
        const bool stencil_first = view.format == HostFormat::D24S8;
        for (uint32_t c = 0; c < 4; c++) {
            if (view.swizzle[c] == 2 || view.swizzle[c] == 3) {
                view.stencil = (view.swizzle[c] == 2) == stencil_first;
                break;
            }
        }
        if (view.format == HostFormat::D32F || view.format == HostFormat::D16) {
            view.stencil = false;
        }
        for (uint8_t &s : view.swizzle) {
            s = s == 3 ? 2 : s == 4 || s == 5 ? 0 : s;
        }
    } else {
        bool bgr = false;
        std::lock_guard lock(mutex_);
        if (const Image *image = find(view.image)) {
            format_without_bgr(image->desc.format, bgr);
        }
        if (bgr) {
            for (uint8_t &s : view.swizzle) {
                s = s == 2 ? 4 : s == 4 ? 2 : s;
            }
        }
    }
    return true;
}

bool ImageCache::gather_texture(Channel &channel, const TexturePools &pools, uint32_t handle,
                                const Shader::TextureDescriptor &desc, BoundTexture &out)
{
    GpuMemory &memory = channel.memory();
    const uint32_t header = pools.via_header ? handle : handle & 0xfffff;
    const uint32_t sampler = pools.via_header ? handle : handle >> 20;
    Tic tic;
    if (!read_header(memory, pools, header, tic)) {
        return false;
    }
    if (sampler <= pools.sampler_limit) {
        memory.read(pools.samplers + sampler * 32ull, out.tsc, sizeof(out.tsc));
    }
    if (tic.is_buffer()) {
        return false;
    }
    std::lock_guard lock(mutex_);
    const uint64_t key = hash_bytes(tic.raw, sizeof(tic.raw),
                                    memory.pdb() * 16 + uint32_t(desc.type));
    if (headers_.size() > 65536) {
        headers_.clear();
    }
    CachedHeader &cached = headers_[key];
    if (cached.epoch != epoch_ || cached.generation != generation_) {
        cached.view = {};
        view_of_header(channel, tic, desc.type, false, Use::Read, cached.view);
        cached.epoch = epoch_;
        cached.generation = generation_;
    } else if (Image *image = find(cached.view.image)) {
        image->last_use = ++use_;
    }
    out.view = cached.view;
    out.compare = desc.is_depth;
    if (desc.is_depth && !format_is_depth(out.view.format)) {
        channel.log_unimp("depth comparison with texture format 0x%x", tic.format());
    }
    return out.view.image != 0;
}

bool ImageCache::gather_buffer(Channel &channel, const TexturePools &pools, uint32_t handle,
                               BoundTexture &out)
{
    GpuMemory &memory = channel.memory();
    out.is_buffer = true;
    Tic tic;
    if (!read_header(memory, pools, pools.via_header ? handle : handle & 0xfffff, tic) ||
        !tic.is_buffer()) {
        return false;
    }
    const auto format = image_texture_format(tic);
    const uint64_t size = format ? uint64_t(tic.buffer_elements()) * format->block_bytes : 0;
    if (!size || format->compressed || format->astc) {
        channel.log_unimp("texture buffer format 0x%x", tic.format());
        return false;
    }
    out.view.format = format->host;
    out.buffer.resize(std::min<uint64_t>(size, 64u << 20));
    return memory.read_partial(tic.address(), out.buffer.data(), out.buffer.size()) != 0;
}

bool ImageCache::gather_image(Channel &channel, const TexturePools &pools, uint32_t handle,
                              const Shader::ImageDescriptor &desc, BoundImage &out)
{
    Tic tic;
    out.format = desc.format;
    out.read = desc.is_read;
    out.written = desc.is_written;
    if (!read_header(channel.memory(), pools, handle & 0xfffff, tic) || tic.is_buffer()) {
        return false;
    }
    std::lock_guard lock(mutex_);
    if (!view_of_header(channel, tic, desc.type, true, desc.is_written ? Use::Write : Use::Read,
                        out.view)) {
        out.view = {};
        return false;
    }
    const Image *image = find(out.view.image);
    if (!image || image->desc.astc || image->desc.block_w > 1 || format_is_depth(out.view.format)) {
        channel.log_unimp("image with format 0x%x", tic.format());
        out.view = {};
        return false;
    }
    return true;
}

} // namespace tegra_gpu
