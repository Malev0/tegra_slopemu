/*
 * Tegra X1 GM20B GPU core: interface to the host renderer.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "buffers.h"
#include "draw.h"
#include "engine.h"
#include "images.h"
#include "shader.h"
#include "surface.h"
#include "texture.h"

namespace tegra_gpu {

class DiskCache;

constexpr uint32_t kNumRenderTargets = 8;
constexpr uint32_t kNumVertexStreams = 32;
constexpr uint32_t kUniformBufferSize = 0x10000;

/*
 * Whether draw inputs are sized to what the shaders use and uploaded through
 * persistent ring buffers. T239_GPU_NO_RING=1 restores whole 64 KiB constant
 * buffers, whole vertex streams and one glNamedBufferData per buffer.
 */
inline bool buffer_opts_enabled()
{
    static const bool on = [] {
        const char *e = std::getenv("T239_GPU_NO_RING");
        return !(e && *e && *e != '0');
    }();
    return on;
}

/* The bytes of the uniform block a shader declares for a constant buffer used up to @used. */
inline uint32_t uniform_block_bytes(const Shader::Info &info, uint32_t used)
{
    if (!buffer_opts_enabled() || info.uses_global_memory) {
        return kUniformBufferSize;
    }
    return std::clamp<uint32_t>((used + 15) & ~15u, 16, kUniformBufferSize);
}

/* A render target the renderer keeps, see RenderTargetCache. */
struct RenderTargetData {
    uint64_t id = 0; /* 0: no target */
    uint32_t height = 0;
};

/* A depth/stencil target, keyed by (address, pdb). */
struct DepthTargetData {
    uint64_t key = 0; /* 0: disabled */
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t format = 0;
};

struct DepthClear {
    uint64_t key = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t format = 0;
    bool clear_depth = false;
    bool clear_stencil = false;
    float depth = 1.0f;
    uint8_t stencil = 0;
    uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
};

/* A piece of a buffer to read back. */
struct BufferRead {
    uint64_t id = 0;
    uint64_t offset = 0;
    std::vector<uint8_t> data; /* as long as the piece */
};

struct VertexStreamData {
    bool enabled = false;
    uint32_t stride = 0;
    uint32_t divisor = 0; /* 0: per vertex */
    /* @data holds the stream's bytes from @base on; those before it are not read by the draw. */
    uint64_t base = 0;
    std::vector<uint8_t> data;
    BufferRef ref; /* the stream from its start, instead of the two above */
};

/* A texture and its sampler, bound to one texture unit. */
struct TextureData {
    uint32_t unit = 0;
    /* Identifies header and address space; 0 if nothing can be bound. */
    uint64_t key = 0;
    /* The write_seq of its memory: a cached copy older than this is stale. */
    uint64_t seq = 0;
    Tic tic{};
    uint32_t tsc[8] = {};
    TextureFormat format{};
    bool array = false;
    uint32_t layers = 1;
    /*
     * Level 0 of each layer: unless @linear, the bytes of @layout in memory,
     * @layer_bytes per layer; else RGBA8 texels in tightly packed rows (for
     * ASTC, decoded beforehand). Empty if the renderer has @key as of @seq.
     */
    std::vector<uint8_t> data;
    bool linear = false;
    Surface layout;
    size_t layer_bytes = 0;
};

/* A global memory buffer the shaders access as a storage buffer. */
struct StorageBufferData {
    uint64_t address = 0;
    bool written = false;
    std::vector<uint8_t> data; /* written back if @written */
    BufferRef ref;             /* instead of @data; the buffer cache writes it back */
    uint64_t size = 0;         /* of @ref */
    uint32_t lead = 0;         /* bytes of it that are before the buffer */
};

/* Those of @buffers that a program writes and the buffer cache has. */
inline std::vector<StorageBufferData> kept_buffers_written(
    const std::vector<StorageBufferData> &buffers)
{
    std::vector<StorageBufferData> out;
    for (const StorageBufferData &b : buffers) {
        if (b.written && b.ref) {
            out.push_back(b);
        }
    }
    return out;
}

/* Everything a draw reads from guest memory, gathered by the caller. */
struct DrawInput {
    const GraphicsPipeline *pipeline = nullptr;
    /* Keeps @pipeline alive while the draw is queued. */
    std::shared_ptr<const GraphicsPipeline> pipeline_owner;
    RegsSnapshot regs;
    DrawCall call;
    /* Indices from the first one drawn, in call.index_format. */
    std::vector<uint8_t> indices;
    BufferRef index_ref; /* instead of @indices */
    std::array<VertexStreamData, kNumVertexStreams> streams;
    /* The uniform block size of each (see uniform_block_bytes), in binding order. */
    std::vector<std::vector<uint8_t>> uniform_buffers;
    std::vector<TextureData> textures;
    /* In binding order. */
    std::vector<StorageBufferData> storage_buffers;
    std::array<RenderTargetData, kNumRenderTargets> targets;
    DepthTargetData depth_target;
    /* For renderers that support images, instead of the three above. */
    bool uses_images = false;
    std::array<ImageView, kNumRenderTargets> color_views;
    ImageView depth_view;
    std::vector<BoundTexture> bound_textures;
    std::vector<BoundImage> bound_images;
};

/* Everything a compute dispatch reads from guest memory, gathered by the caller. */
struct ComputeInput {
    const ComputePipeline *pipeline = nullptr;
    std::shared_ptr<const ComputePipeline> pipeline_owner;
    std::array<uint32_t, 3> grid{};
    /* kUniformBufferSize bytes each, in binding order. */
    std::vector<std::vector<uint8_t>> uniform_buffers;
    /* In binding order. */
    std::vector<StorageBufferData> storage_buffers;
    std::vector<BoundTexture> bound_textures;
    std::vector<BoundImage> bound_images;
};

/* Clear values for a render target, as the 3D engine holds them. */
struct TargetClear {
    uint32_t x0, y0, x1, y1; /* rows count from the start of memory */
    uint32_t color_mask; /* R, G, B, A in bits 0-3 */
    float color[4];
    uint32_t raw[4]; /* for integer formats */
};

class Renderer {
public:
    virtual ~Renderer() = default;
    /* Returns false if nothing was drawn, so the targets did not change. */
    virtual bool draw(DrawInput &input) = 0;
    /* Run a compute grid; false if it did not run. */
    virtual bool dispatch(ComputeInput &) { return false; }
    /* The host GPU and driver, if its programs can be kept in a disk cache, else empty. */
    virtual std::string driver_identity() { return {}; }
    virtual void set_disk_cache(DiskCache *) {}

    /*
     * Whether it keeps images for ImageCache, which then replaces targets and
     * textures: only the functions named after images are called.
     */
    virtual bool supports_images() const { return false; }
    virtual void create_image(uint64_t, const ImageDesc &) {}
    virtual void upload_image(uint64_t, const ImageData &) {}
    virtual bool read_image(uint64_t, uint32_t /* level */, uint32_t /* layer */,
                            std::vector<uint8_t> &)
    {
        return false;
    }
    virtual void clear_image(const ImageClear &) {}
    virtual void copy_image(const ImageCopy &) {}
    virtual void start_image_copy(uint64_t) {} /* then finish_copy() */
    virtual void drop_image(uint64_t) {}

    /* Whether the buffer functions below work and draws can use a BufferRef. */
    virtual bool supports_buffers() const { return false; }
    /* A sparse buffer, whose pieces hold nothing until commit_buffer(). */
    virtual void create_buffer(uint64_t, uint64_t /* size */) {}
    virtual void commit_buffer(uint64_t, uint64_t /* offset */, uint64_t /* size */) {}
    virtual void upload_buffer(uint64_t, uint64_t /* offset */, const std::vector<uint8_t> &) {}
    virtual bool read_buffers(std::vector<BufferRead> &) { return false; }
    virtual void drop_buffer(uint64_t) {}

    /* Whether it can render to the render target @format. */
    virtual bool supports_target(uint32_t format) const = 0;
    /*
     * Create or resize target @id for @surface, and fill it from @raw, the
     * bytes of @surface in memory, unless nullptr.
     */
    virtual void upload_target(uint64_t id, uint32_t format, const Surface &surface,
                               const std::vector<uint8_t> *raw) = 0;
    /*
     * Store target @id into @raw, the bytes of @surface in memory; those
     * that are not part of a pixel keep their value.
     */
    virtual bool read_target(uint64_t id, const Surface &surface, std::vector<uint8_t> &raw) = 0;
    /*
     * Start to copy target @id to a buffer the CPU can read, as rows of pixels
     * without padding. finish_copy() returns it, or nullptr if it failed or,
     * with @pending set, is not done.
     */
    virtual void start_copy(uint64_t) {}
    virtual const uint8_t *finish_copy(bool &pending)
    {
        pending = false;
        return nullptr;
    }
    virtual void clear_target(uint64_t id, const TargetClear &clear) = 0;
    virtual bool clear_depth_target(const DepthClear &clear) { return false; }
    /* Whether clear_depth_target() can succeed, so callers need not ask. */
    virtual bool supports_depth_clear() const { return false; }
    virtual void drop_target(uint64_t id) = 0;

    /* Whether texture @key is cached as of @seq, so its data need not be read. */
    virtual bool has_texture(uint64_t key, uint64_t seq) const = 0;
    /* Submit any batched host GPU work. */
    virtual void flush() {}
    /* A graphics debugger capture is open; end it after the submission. */
    virtual bool capturing() const { return false; }
    virtual void end_capture() {}
};

} // namespace tegra_gpu
