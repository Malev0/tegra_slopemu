/*
 * Tegra X1 GM20B GPU core: images in guest memory, kept by the renderer.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "memory.h"
#include "shader_recompiler/shader_info.h"
#include "surface.h"
#include "texture.h"

namespace tegra_gpu {

class Channel;
class Core;

constexpr uint32_t kMaxLevels = 15;

struct ImageLevel {
    uint64_t offset = 0; /* from the start of a layer */
    uint64_t size = 0;
    uint32_t width = 0, height = 0, depth = 0; /* texels */
    uint32_t blocks_x = 0, blocks_y = 0;       /* compressed blocks, or texels */
    uint32_t gobs_x = 0;
    uint32_t block_height = 0, block_depth = 0; /* log2, in GOBs */
};

/* An image as it is in guest memory: all levels of a layer, then the next layer. */
struct ImageDesc {
    uint64_t address = 0;
    HostFormat format = HostFormat::RGBA8;
    bool astc = false; /* kept decoded, as RGBA8 */
    bool is_1d = false, is_3d = false;
    bool pitch_linear = false;
    bool turing_gobs = false;
    uint32_t pitch = 0;
    uint32_t width = 1, height = 1, depth = 1, layers = 1, levels = 1;
    uint32_t block_height = 0, block_depth = 0, tile_spacing = 0; /* log2 */
    uint32_t block_bytes = 4, block_w = 1, block_h = 1;
    uint64_t layer_stride = 0;

    /* From the above, by finish(). */
    uint64_t size = 0;
    std::array<ImageLevel, kMaxLevels> level{};

    /* Compute the layout; false if it makes no sense. */
    bool finish();
    /* The bytes of level @l, layer @n. */
    uint64_t offset(uint32_t l, uint32_t n) const { return level[l].offset + n * layer_stride; }
};

/* Formats with the same class can be seen as each other. */
uint32_t format_class(HostFormat format);
bool format_is_depth(HostFormat format);
bool format_is_integer(HostFormat format);
/* The format with red and blue in the usual order, and whether they were not. */
HostFormat format_without_bgr(HostFormat format, bool &bgr);

struct ImageFormat {
    HostFormat host;
    uint32_t bytes;
};
std::optional<ImageFormat> color_target_format(uint32_t rt_format);
std::optional<ImageFormat> depth_target_format(uint32_t zeta_format);
/* As texture_format(), with what only this cache can do. */
std::optional<TextureFormat> image_texture_format(const Tic &tic);

/* Part of an image, as something the shaders or the output merger see. */
struct ImageView {
    uint64_t image = 0; /* 0: none */
    Shader::TextureType type = Shader::TextureType::Color2D;
    HostFormat format = HostFormat::RGBA8;
    uint32_t level = 0, levels = 1;
    uint32_t layer = 0, layers = 1;
    std::array<uint8_t, 4> swizzle{ 2, 3, 4, 5 }; /* as in a texture header */
    bool stencil = false;                         /* sample stencil, not depth */
    uint32_t width = 0, height = 0;               /* of its first level */

    bool operator==(const ImageView &) const = default;
};

struct BoundTexture {
    uint32_t unit = 0;
    ImageView view;
    uint32_t tsc[8] = {};
    bool compare = false; /* the shader compares depth */
    /* For texture buffers: their contents. */
    bool is_buffer = false;
    std::vector<uint8_t> buffer;
};

struct BoundImage {
    uint32_t unit = 0;
    ImageView view;
    Shader::ImageFormat format = Shader::ImageFormat::Typeless;
    bool read = false, written = false;
};

struct ImageClear {
    ImageView view;
    uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    /* Color. */
    uint32_t color_mask = 0;
    float color[4] = {};
    uint32_t raw[4] = {};
    /* Depth and stencil. */
    bool clear_depth = false, clear_stencil = false;
    float depth = 0;
    uint8_t stencil = 0, stencil_mask = 0xff;
};

/* Copy the texels of one level of a layer to another image, whose format has the same class. */
struct ImageCopy {
    uint64_t from = 0, to = 0;
    uint32_t from_level = 0, from_layer = 0, to_level = 0, to_layer = 0;
    uint32_t width = 0, height = 0, depth = 1;
};

/* Contents of an image: the bytes in memory, or if @linear tightly packed texels per level. */
struct ImageData {
    std::vector<uint8_t> bytes;
    bool linear = false;
};

/*
 * The renderer keeps images between uses, whatever they are used as: a target
 * that is then sampled never goes through guest memory. Memory is written when
 * something else may look at it, as RenderTargetCache describes (the renderers
 * without images use that one), and read again only when it was written since.
 *
 * Images overlap when guest memory is seen in more than one way. One that is
 * part of another is a view of it. Levels in the same place and layout are
 * copied between images, others share their contents through memory. That only
 * happens for reads: programs keep unrelated temporary targets in the same
 * memory, so a new target does not get what an earlier one of another shape
 * left there. All stay changed until something reads that memory, and are
 * then written in the order of the changes, which each level's tick tells.
 *
 * Whether memory changed is asked once per epoch and image: a submission that
 * races with CPU writes has no defined result.
 */
class ImageCache final : public MemoryObserver {
public:
    explicit ImageCache(Core &core);
    ~ImageCache();

    /* What an image is about to be used for. */
    enum class Use { Read, Write, Overwrite /* all of it */ };

    /*
     * The image that has @desc as levels and layers from @level and @layer on,
     * up to date. 0 if its memory cannot be read. A read with @parts only
     * uses those levels and layers of @desc; the others may be older.
     */
    struct Parts {
        uint32_t level = 0, levels = UINT32_MAX, layer = 0, layers = UINT32_MAX;
    };
    uint64_t acquire(GpuMemory &memory, const ImageDesc &desc, Use use, uint32_t &level,
                     uint32_t &layer, const Parts &parts);
    uint64_t acquire(GpuMemory &memory, const ImageDesc &desc, Use use, uint32_t &level,
                     uint32_t &layer)
    {
        return acquire(memory, desc, use, level, layer, Parts());
    }
    /* The renderer changed what @view shows. */
    void mark_dirty(const ImageView &view);

    /* A sampled texture. False if it cannot be bound, which leaves @out empty. */
    bool gather_texture(Channel &channel, const TexturePools &pools, uint32_t handle,
                        const Shader::TextureDescriptor &desc, BoundTexture &out);
    bool gather_buffer(Channel &channel, const TexturePools &pools, uint32_t handle,
                       BoundTexture &out);
    bool gather_image(Channel &channel, const TexturePools &pools, uint32_t handle,
                      const Shader::ImageDescriptor &desc, BoundImage &out);

    /*
     * What a program's descriptors bind, appended to @textures and @images,
     * whose sizes are the next units. @word reads a constant buffer, given
     * index and offset.
     */
    template <typename Word>
    void gather(Channel &channel, const TexturePools &pools, const Shader::Info &info,
                Word &&word, std::vector<BoundTexture> &textures, std::vector<BoundImage> &images)
    {
        for (const auto &desc : info.texture_buffer_descriptors) {
            for (uint32_t k = 0; k < desc.count; k++) {
                BoundTexture &t = textures.emplace_back();
                t.unit = uint32_t(textures.size() - 1);
                gather_buffer(channel, pools, texture_handle(desc, k, word), t);
            }
        }
        for (const auto &desc : info.texture_descriptors) {
            for (uint32_t k = 0; k < desc.count; k++) {
                BoundTexture &t = textures.emplace_back();
                t.unit = uint32_t(textures.size() - 1);
                gather_texture(channel, pools, texture_handle(desc, k, word), desc, t);
            }
        }
        for (const auto &desc : info.image_buffer_descriptors) {
            for (uint32_t k = 0; k < desc.count; k++) {
                images.emplace_back().unit = uint32_t(images.size() - 1);
                unsupported(channel, "image buffers");
            }
        }
        for (const auto &desc : info.image_descriptors) {
            for (uint32_t k = 0; k < desc.count; k++) {
                BoundImage &b = images.emplace_back();
                b.unit = uint32_t(images.size() - 1);
                gather_image(channel, pools,
                             word(desc.cbuf_index, desc.cbuf_offset + (k << desc.size_shift)),
                             desc, b);
            }
        }
    }

    /*
     * Grows when images went away: views gathered before may be of one of
     * them, so gather again.
     */
    uint64_t removals() const { return removals_; }

    /* Memory may have changed: look again. */
    void next_epoch();

    /* See RenderTargetCache. */
    void flush();
    /* Only what is in these ranges of host memory: pairs of address and length. */
    void flush_host(const uint64_t *runs, size_t count);
    void flush_visible();
    bool start_copy(const void *host, uint32_t row_bytes, uint32_t height,
                    uint32_t block_height_log2, uint32_t &stride);
    void reset();
    void forget(GpuMemory &memory);
    void on_access(GpuMemory &memory, uint64_t va, size_t len, bool is_write) override;
    void on_read_runs(GpuMemory &memory, const std::vector<uint64_t> &runs) override;

private:
    struct Image {
        uint64_t id = 0;
        uint64_t pdb = 0;
        GpuMemory *memory = nullptr; /* that of the cache, see spaces_ */
        ImageDesc desc;
        uint64_t begin = 0, end = 0;
        bool synced = false; /* the renderer has memory's contents as of @seq */
        uint64_t seq = 0;
        std::vector<uint64_t> runs;
        uint64_t mapping = 0; /* GpuMemory::mapping() when @runs were those of the memory */
        uint64_t epoch = 0; /* when that was checked */
        std::vector<uint8_t> dirty; /* per level and layer: the renderer's is newer */
        std::vector<uint64_t> ticks; /* per level and layer: when the contents changed */
        bool shared = false; /* a use of an overlapping image has looked at @ticks */
        uint32_t dirty_count = 0;
        bool rendered = false; /* was ever changed by the renderer */
        uint64_t last_use = 0;
    };
    /* As yuzu's GraphicsPipeline::ConfigureImpl reads it. */
    template <typename Desc, typename Word>
    static uint32_t texture_handle(const Desc &desc, uint32_t k, Word &&word)
    {
        const uint32_t at = k << desc.size_shift;
        uint32_t raw = word(desc.cbuf_index, desc.cbuf_offset + at);
        if (desc.has_secondary) {
            raw = raw << desc.shift_left |
                  word(desc.secondary_cbuf_index, desc.secondary_cbuf_offset + at)
                      << desc.secondary_shift_left;
        }
        return raw;
    }
    static void unsupported(Channel &channel, const char *what);
    struct CachedHeader {
        uint64_t epoch = 0, generation = 0;
        ImageView view;
    };

    template <typename F> void for_overlaps(uint64_t pdb, uint64_t begin, uint64_t end, F &&f);
    Image *find(uint64_t id);
    /* A level of a layer, by its index in Image::dirty. */
    static uint64_t part_begin(const Image &image, size_t part);
    static uint64_t part_size(const Image &image, size_t part);
    static bool newer(const Image &from, size_t part, const Image &to, const Parts &parts);
    static bool superseded(const Image &from, size_t part, const Image &to, const Parts &parts);
    /* The parts of @to that have the same place and layout as part @part of @from, or -1. */
    static int64_t same_part(const Image &from, size_t part, const Image &to);
    void copy_parts(Image &from, Image &to);
    void clean_part(Image &image, size_t part);
    void list_dirty(Image &image, bool dirty);
    bool maybe_dirty(uint64_t va, uint64_t len) const;
    static bool contains(const Image &image, const ImageDesc &desc, uint32_t &level,
                         uint32_t &layer);
    Image *create(GpuMemory &from, const ImageDesc &desc);
    void remove(Image *image);
    bool sync(Image &image, Use use);
    bool load(Image &image);
    /* @why and @other, the image that caused it, are for T239_GPU_IMAGE_LOG. */
    void write_back(Image &image, const char *why, const ImageDesc *other = nullptr);
    void log_transfer(const char *what, const char *why, const ImageDesc &d,
                      const ImageDesc *other = nullptr);
    bool write_back_runs(uint64_t pdb, const std::vector<uint64_t> &runs);
    void drop_dirty(Image &image);
    void evict();
    bool view_of_header(Channel &channel, const Tic &tic, Shader::TextureType type, bool storage,
                        ImageCache::Use use, ImageView &view);

    Core &core_;
    std::recursive_mutex mutex_;
    std::atomic<uint32_t> dirty_images_{ 0 };
    bool eager_ = false;
    std::unordered_map<std::string, uint32_t> transfers_; /* since @transfers_at_ */
    int64_t transfers_at_ = 0;
    std::unordered_map<uint64_t, std::unique_ptr<Image>> images_;
    /* Images by the 1 MiB pieces of address space they touch. */
    std::unordered_map<uint64_t, std::vector<Image *>> pieces_;
    std::vector<Image *> dirty_list_;
    /* How many of them touch each piece, by the low bits of its number. */
    std::array<std::atomic<uint32_t>, 4096> dirty_pieces_{};
    /*
     * Our own views of the address spaces, by page directory: channels share
     * them, and accesses through these do not recurse into on_access().
     */
    std::unordered_map<uint64_t, std::unique_ptr<GpuMemory>> spaces_;
    std::unordered_map<uint64_t, CachedHeader> headers_;
    uint64_t next_id_ = 1;
    uint64_t use_ = 0;
    uint64_t tick_ = 1;
    uint64_t epoch_ = 1;
    uint64_t generation_ = 1; /* changes when cached views may no longer hold */
    uint64_t bytes_ = 0;
    uint64_t removals_ = 0;
};

} // namespace tegra_gpu
