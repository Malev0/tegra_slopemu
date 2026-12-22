/*
 * Tegra X1 GM20B GPU core: OpenGL renderer.
 *
 * State translation follows yuzu's video_core/renderer_opengl
 * (gl_rasterizer.cpp, maxwell_to_gl.h; Copyright 2018 yuzu Emulator
 * Project, GPL-2.0-or-later).
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#include "renderer.h"

#include <cinttypes>
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

#ifdef _WIN32
#else
#include <dlfcn.h>
#endif
#include <epoxy/gl.h>

#include "../../../../include/t239_perf.h"
#include "../core.h"
#include "../disk_cache.h"
#include "../shader_store.h"
#include "detiler.h"
#include "image_store.h"

namespace tegra_gpu::gl {

namespace {

/* Word offsets of 3D engine registers. */
enum : uint32_t {
    kRenderTarget0 = 0x200,
    kViewportTransform0 = 0x280, /* 8 words each */
    kDepthMode = 0x35f,
    kPolygonOffsetPoint = 0x370, /* then line, fill */
    kPatchVertices = 0x373,
    kStencilBackRef = 0x3d5, /* then mask, function mask */
    kDepthBounds = 0x3e7,
    kDepthWrite = 0x4ba,
    kAlphaTestEnable = 0x4bb,
    kDepthFunc = 0x4c3,
    kStencilEnable = 0x4e0,
    kStencilFrontOp = 0x4e1, /* fail, depth fail, pass, function */
    kStencilFrontRef = 0x4e5, /* then function mask, mask */
    kPointSize = 0x546,
    kSlopeScaleBias = 0x55b,
    kStencilTwoSide = 0x565,
    kStencilBackOp = 0x566,
    kDepthBias = 0x56f,
    kDepthBiasClamp = 0x61f,
    kViewportClipControl = 0x64f,
    kDepthBoundsEnable = 0x66f,
    kRasterizeEnable = 0xdf,
    kScissor0 = 0x380, /* 4 words each */
    kSurfaceClip = 0x3fd,
    kColorMaskCommon = 0x3e4,
    kVertexAttribFormat0 = 0x458,
    kDepthTestEnable = 0x4b3,
    kBlendPerTargetEnabled = 0x4b9,
    kBlendColor = 0x4c7,
    kBlend = 0x4cf,
    kBlendEnable0 = 0x4d8,
    kWindowOrigin = 0x4eb,
    kZetaEnable = 0x54e,
    kFramebufferSrgb = 0x56e,
    kPrimitiveRestartEnable = 0x591,
    kPrimitiveRestartIndex = 0x592,
    kVertexStreamInstanced0 = 0x620,
    kCullEnable = 0x646,
    kFrontFace = 0x647,
    kCullFace = 0x648,
    kViewportScaleOffsetEnabled = 0x64b,
    kColorMask0 = 0x680,
    kVertexStream0 = 0x700, /* 4 words each */
    kBlendPerTarget0 = 0x780, /* 8 words each */
};

float reg_float(const EngineRegs &regs, uint32_t method)
{
    float f;
    std::memcpy(&f, &regs[method], sizeof(f));
    return f;
}

std::optional<GlFormat> render_target_format(uint32_t format)
{
    switch (format) {
    case 0xc0: return GlFormat{ GL_RGBA32F, GL_RGBA, GL_FLOAT };
    case 0xc2: return GlFormat{ GL_RGBA32UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT };
    case 0xc6: return GlFormat{ GL_RGBA16, GL_RGBA, GL_UNSIGNED_SHORT };
    case 0xca: return GlFormat{ GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT };
    case 0xcb: return GlFormat{ GL_RG32F, GL_RG, GL_FLOAT };
    case 0xcf: return GlFormat{ GL_RGBA8, GL_BGRA, GL_UNSIGNED_BYTE };
    case 0xd0: return GlFormat{ GL_SRGB8_ALPHA8, GL_BGRA, GL_UNSIGNED_BYTE };
    case 0xd1: return GlFormat{ GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV };
    case 0xd5: return GlFormat{ GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE };
    case 0xd6: return GlFormat{ GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE };
    case 0xd7: return GlFormat{ GL_RGBA8_SNORM, GL_RGBA, GL_BYTE };
    case 0xd9: return GlFormat{ GL_RGBA8UI, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE };
    case 0xda: return GlFormat{ GL_RG16, GL_RG, GL_UNSIGNED_SHORT };
    case 0xde: return GlFormat{ GL_RG16F, GL_RG, GL_HALF_FLOAT };
    case 0xe0: return GlFormat{ GL_R11F_G11F_B10F, GL_RGB, GL_UNSIGNED_INT_10F_11F_11F_REV };
    case 0xe4: return GlFormat{ GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT };
    case 0xe5: return GlFormat{ GL_R32F, GL_RED, GL_FLOAT };
    case 0xe8: return GlFormat{ GL_RGB565, GL_RGB, GL_UNSIGNED_SHORT_5_6_5 };
    case 0xea: return GlFormat{ GL_RG8, GL_RG, GL_UNSIGNED_BYTE };
    case 0xee: return GlFormat{ GL_R16, GL_RED, GL_UNSIGNED_SHORT };
    case 0xf2: return GlFormat{ GL_R16F, GL_RED, GL_HALF_FLOAT };
    case 0xf3: return GlFormat{ GL_R8, GL_RED, GL_UNSIGNED_BYTE };
    default: return std::nullopt;
    }
}

GlFormat texture_gl_format(HostFormat f)
{
    using H = HostFormat;
    switch (f) {
    case H::RGBA8: return { GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE };
    case H::RGBA8_SRGB: return { GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE };
    case H::RGBA8_SNORM: return { GL_RGBA8_SNORM, GL_RGBA, GL_BYTE };
    case H::RGBA8UI: return { GL_RGBA8UI, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE };
    case H::B5G6R5: return { GL_RGB565, GL_RGB, GL_UNSIGNED_SHORT_5_6_5_REV };
    case H::A1B5G5R5: return { GL_RGB5_A1, GL_RGBA, GL_UNSIGNED_SHORT_1_5_5_5_REV };
    case H::A5B5G5R1: return { GL_RGB5_A1, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1 };
    case H::A4B4G4R4: return { GL_RGBA4, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4_REV };
    case H::RGB10A2: return { GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV };
    case H::R8: return { GL_R8, GL_RED, GL_UNSIGNED_BYTE };
    case H::R8_SNORM: return { GL_R8_SNORM, GL_RED, GL_BYTE };
    case H::R8UI: return { GL_R8UI, GL_RED_INTEGER, GL_UNSIGNED_BYTE };
    case H::RG8: return { GL_RG8, GL_RG, GL_UNSIGNED_BYTE };
    case H::RG8_SNORM: return { GL_RG8_SNORM, GL_RG, GL_BYTE };
    case H::RGBA16F: return { GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT };
    case H::RGBA16: return { GL_RGBA16, GL_RGBA, GL_UNSIGNED_SHORT };
    case H::R16F: return { GL_R16F, GL_RED, GL_HALF_FLOAT };
    case H::R16: return { GL_R16, GL_RED, GL_UNSIGNED_SHORT };
    case H::RG16F: return { GL_RG16F, GL_RG, GL_HALF_FLOAT };
    case H::RG16: return { GL_RG16, GL_RG, GL_UNSIGNED_SHORT };
    case H::R11G11B10F: return { GL_R11F_G11F_B10F, GL_RGB, GL_UNSIGNED_INT_10F_11F_11F_REV };
    case H::RGB9E5: return { GL_RGB9_E5, GL_RGB, GL_UNSIGNED_INT_5_9_9_9_REV };
    case H::RGBA32F: return { GL_RGBA32F, GL_RGBA, GL_FLOAT };
    case H::RGBA32UI: return { GL_RGBA32UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT };
    case H::R32F: return { GL_R32F, GL_RED, GL_FLOAT };
    case H::R32UI: return { GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT };
    case H::BC1: return { GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, 0, 0 };
    case H::BC1_SRGB: return { GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT, 0, 0 };
    case H::BC2: return { GL_COMPRESSED_RGBA_S3TC_DXT3_EXT, 0, 0 };
    case H::BC2_SRGB: return { GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT, 0, 0 };
    case H::BC3: return { GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, 0, 0 };
    case H::BC3_SRGB: return { GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT, 0, 0 };
    case H::BC4: return { GL_COMPRESSED_RED_RGTC1, 0, 0 };
    case H::BC4_SNORM: return { GL_COMPRESSED_SIGNED_RED_RGTC1, 0, 0 };
    case H::BC5: return { GL_COMPRESSED_RG_RGTC2, 0, 0 };
    case H::BC5_SNORM: return { GL_COMPRESSED_SIGNED_RG_RGTC2, 0, 0 };
    case H::BC6H_UF16: return { GL_COMPRESSED_RGB_BPTC_UNSIGNED_FLOAT, 0, 0 };
    case H::BC7: return { GL_COMPRESSED_RGBA_BPTC_UNORM, 0, 0 };
    case H::BC7_SRGB: return { GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM, 0, 0 };
    }
    return { GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE };
}

GLint swizzle_source(uint32_t source)
{
    switch (source) {
    case 0: return GL_ZERO;
    case 2: return GL_RED;
    case 3: return GL_GREEN;
    case 4: return GL_BLUE;
    case 5: return GL_ALPHA;
    default: return GL_ONE;
    }
}

GLint wrap_mode(uint32_t mode)
{
    switch (mode) {
    case 0: return GL_REPEAT;
    case 1: return GL_MIRRORED_REPEAT;
    case 3: case 6: return GL_CLAMP_TO_BORDER;
    case 5: case 7: return GL_MIRROR_CLAMP_TO_EDGE;
    default: return GL_CLAMP_TO_EDGE;
    }
}

GLenum compare_func(uint32_t f)
{
    if (f >= 1 && f <= 8) {
        return GL_NEVER + f - 1;
    }
    return f >= GL_NEVER && f <= GL_ALWAYS ? f : GL_ALWAYS;
}

GLenum stencil_op(uint32_t op)
{
    static const GLenum kOps[] = { GL_KEEP, GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR,
                                   GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP };
    if (op >= 1 && op <= 8) {
        return kOps[op];
    }
    return op; /* those of OpenGL are used as they are */
}

/* Of topologies that OpenGL does not have. */
constexpr GLenum kNoMode = ~0u;

GLenum primitive_mode(Topology topology)
{
    switch (topology) {
    case Topology::Points: return GL_POINTS;
    case Topology::Lines: return GL_LINES;
    case Topology::LineLoop: return GL_LINE_LOOP;
    case Topology::LineStrip: return GL_LINE_STRIP;
    case Topology::Triangles: return GL_TRIANGLES;
    case Topology::TriangleStrip: return GL_TRIANGLE_STRIP;
    case Topology::TriangleFan: return GL_TRIANGLE_FAN;
    case Topology::QuadStrip: return GL_TRIANGLE_STRIP;
    case Topology::Polygon: return GL_TRIANGLE_FAN;
    case Topology::LinesAdjacency: return GL_LINES_ADJACENCY;
    case Topology::LineStripAdjacency: return GL_LINE_STRIP_ADJACENCY;
    case Topology::TrianglesAdjacency: return GL_TRIANGLES_ADJACENCY;
    case Topology::TriangleStripAdjacency: return GL_TRIANGLE_STRIP_ADJACENCY;
    case Topology::Patches: return GL_PATCHES;
    default: return kNoMode;
    }
}

GLenum blend_equation(uint32_t eq)
{
    switch (eq) {
    case 2: case 0x800a: return GL_FUNC_SUBTRACT;
    case 3: case 0x800b: return GL_FUNC_REVERSE_SUBTRACT;
    case 4: case 0x8007: return GL_MIN;
    case 5: case 0x8008: return GL_MAX;
    default: return GL_FUNC_ADD;
    }
}

GLenum blend_factor(uint32_t f)
{
    switch (f) {
    case 0x1: case 0x4000: return GL_ZERO;
    case 0x2: case 0x4001: return GL_ONE;
    case 0x3: case 0x4300: return GL_SRC_COLOR;
    case 0x4: case 0x4301: return GL_ONE_MINUS_SRC_COLOR;
    case 0x5: case 0x4302: return GL_SRC_ALPHA;
    case 0x6: case 0x4303: return GL_ONE_MINUS_SRC_ALPHA;
    case 0x7: case 0x4304: return GL_DST_ALPHA;
    case 0x8: case 0x4305: return GL_ONE_MINUS_DST_ALPHA;
    case 0x9: case 0x4306: return GL_DST_COLOR;
    case 0xa: case 0x4307: return GL_ONE_MINUS_DST_COLOR;
    case 0xb: case 0x4308: return GL_SRC_ALPHA_SATURATE;
    case 0xe: case 0xc001: return GL_CONSTANT_COLOR;
    case 0xf: case 0xc002: return GL_ONE_MINUS_CONSTANT_COLOR;
    case 0xc003: return GL_CONSTANT_ALPHA;
    case 0xc004: return GL_ONE_MINUS_CONSTANT_ALPHA;
    case 0x10: case 0xc900: return GL_SRC1_COLOR;
    case 0x11: case 0xc901: return GL_ONE_MINUS_SRC1_COLOR;
    case 0x12: case 0xc902: return GL_SRC1_ALPHA;
    case 0x13: case 0xc903: return GL_ONE_MINUS_SRC1_ALPHA;
    default: return GL_ONE;
    }
}

/* A vertex attribute format: components, GL type, normalized, integer. */
struct AttribFormat {
    GLint size;
    GLenum type;
    bool normalized;
    bool integer;
};

std::optional<AttribFormat> attrib_format(uint32_t format)
{
    const uint32_t size = (format >> 21) & 0x3f;
    const uint32_t type = (format >> 27) & 7;
    const bool bgra = format >> 31;
    const bool is_signed = type == 1 || type == 3 || type == 6;
    const bool is_float = type == 7;

    AttribFormat f{};
    f.normalized = type == 1 || type == 2;
    f.integer = type == 3 || type == 4;
    switch (size) {
    case 0x01: case 0x02: case 0x04: case 0x12: /* 32-bit components */
        f.size = size == 0x01 ? 4 : size == 0x02 ? 3 : size == 0x04 ? 2 : 1;
        f.type = is_float ? GL_FLOAT : is_signed ? GL_INT : GL_UNSIGNED_INT;
        break;
    case 0x03: case 0x05: case 0x0f: case 0x1b: /* 16-bit */
        f.size = size == 0x03 ? 4 : size == 0x05 ? 3 : size == 0x0f ? 2 : 1;
        f.type = is_float ? GL_HALF_FLOAT : is_signed ? GL_SHORT : GL_UNSIGNED_SHORT;
        break;
    case 0x0a: case 0x13: case 0x18: case 0x1d: case 0x33: case 0x34: /* 8-bit */
        f.size = (size == 0x0a || size == 0x33) ? 4 : size == 0x13 ? 3 : size == 0x18 ? 2 : 1;
        f.type = is_signed ? GL_BYTE : GL_UNSIGNED_BYTE;
        break;
    case 0x30:
        f.size = 4;
        f.type = is_signed ? GL_INT_2_10_10_10_REV : GL_UNSIGNED_INT_2_10_10_10_REV;
        break;
    case 0x31:
        f.size = 3;
        f.type = GL_UNSIGNED_INT_10F_11F_11F_REV;
        break;
    default:
        return std::nullopt;
    }
    if (bgra && f.size == 4 && f.type == GL_UNSIGNED_BYTE && !f.integer) {
        f.size = GL_BGRA;
        f.normalized = true;
    }
    return f;
}

/*
 * RenderDoc's in-app API (renderdoc_app.h, MIT), when librenderdoc.so is
 * preloaded. Nothing is presented, so each GPFIFO submission that draws is
 * captured as a frame.
 */
class RenderDoc {
public:
    static std::unique_ptr<RenderDoc> load()
    {
#ifdef _WIN32
        return nullptr;
#else
        void *lib = dlopen("librenderdoc.so", RTLD_NOW | RTLD_NOLOAD);
        if (!lib) {
            return nullptr;
        }
        using GetApi = int (*)(int version, void **api);
        auto get_api = reinterpret_cast<GetApi>(dlsym(lib, "RENDERDOC_GetAPI"));
        void **api = nullptr;
        if (!get_api || !get_api(kVersion_1_1_2, reinterpret_cast<void **>(&api)) || !api) {
            return nullptr;
        }
        return std::unique_ptr<RenderDoc>(new RenderDoc(api));
#endif
    }

    bool capturing() const { return capturing_; }

    void start()
    {
        if (!capturing_ && captures_left_ > 0) {
            reinterpret_cast<void (*)(void *, void *)>(api_[kStartFrameCapture])(nullptr,
                                                                                 nullptr);
            capturing_ = true;
            captures_left_--;
        }
    }

    void end()
    {
        if (capturing_) {
            reinterpret_cast<uint32_t (*)(void *, void *)>(api_[kEndFrameCapture])(nullptr,
                                                                                  nullptr);
            capturing_ = false;
        }
    }

private:
    /* Indices of the entry points in RENDERDOC_API_1_1_2. */
    enum { kVersion_1_1_2 = 10102, kStartFrameCapture = 19, kEndFrameCapture = 21 };

    explicit RenderDoc(void **api) : api_(api) {}

    void **api_;
    bool capturing_ = false;
    int captures_left_ = 30;
};

/*
 * A persistently mapped buffer that draw inputs are written to in turn. A
 * region is reused once the fence after the last draw that read it has
 * signaled, so a draw never waits for the previous one's data to be copied
 * and nothing is reallocated per draw. Positions grow without bound; the
 * offset in the buffer is the position modulo the capacity.
 */
class UploadRing {
public:
    static constexpr size_t kCapacity = 64u << 20;
    static constexpr size_t kAlign = 256; /* >= every GL offset alignment we accept */

    ~UploadRing()
    {
        for (Fence &f : fences_) {
            glDeleteSync(f.sync);
        }
        if (buffer_) {
            glUnmapNamedBuffer(buffer_);
            glDeleteBuffers(1, &buffer_);
        }
    }

    bool init()
    {
        if (!epoxy_has_gl_extension("GL_ARB_buffer_storage") && epoxy_gl_version() < 44) {
            return false;
        }
        GLint ubo_align = 0, ssbo_align = 0;
        glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &ubo_align);
        glGetIntegerv(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT, &ssbo_align);
        if (ubo_align > GLint(kAlign) || ssbo_align > GLint(kAlign)) {
            return false;
        }
        const GLbitfield flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
        glCreateBuffers(1, &buffer_);
        glNamedBufferStorage(buffer_, kCapacity, nullptr, flags);
        map_ = static_cast<uint8_t *>(glMapNamedBufferRange(buffer_, 0, kCapacity, flags));
        if (!map_ || glGetError() != GL_NO_ERROR) {
            glDeleteBuffers(1, &buffer_);
            buffer_ = 0;
            map_ = nullptr;
            return false;
        }
        return true;
    }

    bool usable() const { return buffer_ != 0; }
    GLuint buffer() const { return buffer_; }
    uint64_t head() const { return pos_; }

    /* The most a single draw may take, so that it never overwrites its own data. */
    static bool fits(size_t bytes) { return bytes <= kCapacity / 4; }

    struct Alloc {
        size_t offset; /* in the buffer */
        uint8_t *ptr;
        uint64_t pos;
    };

    Alloc alloc(size_t size, Core &core)
    {
        uint64_t start = (pos_ + kAlign - 1) & ~uint64_t(kAlign - 1);
        if (start % kCapacity + size > kCapacity) {
            start = (start / kCapacity + 1) * kCapacity;
        }
        /* Overwrites positions below start + size - capacity: wait until those are done. */
        const uint64_t need = start + size > kCapacity ? start + size - kCapacity : 0;
        while (retired_ < need && !fences_.empty()) {
            Fence f = fences_.front();
            fences_.pop_front();
            core.stats().gl_waits++;
            glClientWaitSync(f.sync, GL_SYNC_FLUSH_COMMANDS_BIT, UINT64_MAX / 2);
            glDeleteSync(f.sync);
            retired_ = f.pos;
        }
        pos_ = start + size;
        return { size_t(start % kCapacity), map_ + start % kCapacity, start };
    }

    /* Whether the data at @pos, @size bytes, is still intact after @upcoming more bytes. */
    bool still_valid(uint64_t pos, size_t upcoming) const
    {
        return pos + kCapacity > pos_ + upcoming + kAlign;
    }

    /* After the commands that read this draw's allocations. */
    void end_draw()
    {
        /* A fence costs as much as a draw. This leaves less than a draw's limit without one. */
        if (pos_ < fenced_ + kFenceBytes) {
            return;
        }
        fenced_ = pos_;
        fences_.push_back({ glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0), pos_ });
        while (!fences_.empty()) {
            const GLenum r = glClientWaitSync(fences_.front().sync, 0, 0);
            if (r != GL_ALREADY_SIGNALED && r != GL_CONDITION_SATISFIED) {
                break;
            }
            glDeleteSync(fences_.front().sync);
            retired_ = fences_.front().pos;
            fences_.pop_front();
        }
    }

private:
    struct Fence {
        GLsync sync;
        uint64_t pos;
    };
    GLuint buffer_ = 0;
    uint8_t *map_ = nullptr;
    uint64_t pos_ = 0;
    uint64_t retired_ = 0;
    static constexpr uint64_t kFenceBytes = 1u << 20;
    uint64_t fenced_ = 0; /* the position of the last fence */
    std::deque<Fence> fences_;
};

class GlRenderer final : public Renderer {
public:
    explicit GlRenderer(Core &core) : core_(core), detiler_(core), images_(core, detiler_)
    {
        glCreateVertexArrays(1, &vao_);
        glCreateFramebuffers(1, &fbo_);
        glCreateFramebuffers(1, &clear_fbo_);
        glCreateBuffers(1, &index_buffer_);
        glCreateBuffers(kNumVertexStreams, stream_buffers_);
        glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &max_attribs_);
        glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &max_texture_units_);
        glGetIntegerv(GL_MAX_IMAGE_UNITS, &max_image_units_);
        glGetIntegerv(GL_MAX_VERTEX_ATTRIB_BINDINGS, &max_bindings_);
        max_attribs_ = std::min<GLint>(max_attribs_, 32);
        max_bindings_ = std::min<GLint>(max_bindings_, kNumVertexStreams);
        if (buffer_opts_enabled() && ring_.init()) {
            core_.log("gpu: gl: uploading draw inputs through a %zu MiB persistent ring",
                      UploadRing::kCapacity >> 20);
        }
        renderdoc_ = RenderDoc::load();
        if (renderdoc_) {
            core_.log("gpu: gl: RenderDoc loaded, capturing GPFIFO submissions that draw");
        }
    }

    ~GlRenderer() override
    {
        for (auto &[id, program] : programs_) {
            glDeleteProgram(program);
        }
        {
            std::lock_guard lock(texture_mutex_);
            for (auto &[key, cached] : textures_) {
                glDeleteTextures(1, &cached.texture);
            }
        }
        for (auto &[key, sampler] : samplers_) {
            glDeleteSamplers(1, &sampler);
        }
        for (auto &[id, target] : targets_) {
            glDeleteTextures(1, &target.texture);
        }
        glDeleteBuffers(ubos_.size(), ubos_.data());
        glDeleteBuffers(ssbos_.size(), ssbos_.data());
        glDeleteBuffers(kNumVertexStreams, stream_buffers_);
        glDeleteBuffers(1, &index_buffer_);
        glDeleteBuffers(1, &read_buffer_);
        for (auto &[id, buffer] : kept_buffers_) {
            glDeleteBuffers(1, &buffer);
        }
        glDeleteFramebuffers(1, &fbo_);
        glDeleteFramebuffers(1, &clear_fbo_);
        glDeleteVertexArrays(1, &vao_);
    }

    std::string driver_identity() override
    {
        GLint formats = 0;
        glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &formats);
        if (formats <= 0) {
            return {};
        }
        std::string id;
        for (const GLenum name : { GL_VENDOR, GL_RENDERER, GL_VERSION }) {
            const char *value = reinterpret_cast<const char *>(glGetString(name));
            id += value ? value : "?";
            id += '\n';
        }
        return id;
    }

    void set_disk_cache(DiskCache *disk) override { disk_ = disk; }

    bool draw(DrawInput &in) override
    {
        /* Release the pins has_texture() took for this draw, whatever happens. */
        struct Unpin {
            GlRenderer &r;
            const DrawInput &in;
            ~Unpin() { r.unpin_textures(in); }
        } unpin{ *this, in };
        const GLenum mode = primitive_mode(in.call.topology);
        if (mode == kNoMode) {
            core_.log_once("gpu: gl: unimplemented: topology %u", uint32_t(in.call.topology));
            return false;
        }
        const GLuint program = get_program(*in.pipeline);
        if (!program || !(in.uses_images ? images_.bind_targets(in.color_views, in.depth_view)
                                         : bind_targets(in))) {
            return false;
        }
        if (renderdoc_) {
            renderdoc_->start();
        }
        glUseProgram(program);
        set_state(in.regs, !in.uses_images         ? in.targets[0].height
                           : in.color_views[0].image ? in.color_views[0].height
                                                     : in.depth_view.height);
        use_ring_ = ring_.usable() && UploadRing::fits(ring_bytes(in));
        bind_vertex_input(in);
        for (size_t i = 0; i < in.uniform_buffers.size(); i++) {
            bind_uniform_buffer(i, in.uniform_buffers[i], ring_bytes(in));
        }

        if (in.uses_images) {
            bind_images(in.bound_textures, in.bound_images);
            if (samples_a_target(in)) {
                glTextureBarrier();
            }
        } else {
            bind_textures(in);
        }
        bool wrote_kept = false;
        for (size_t i = 0; i < in.storage_buffers.size(); i++) {
            const StorageBufferData &b = in.storage_buffers[i];
            if (b.ref) {
                bind_kept_storage(i, b);
                wrote_kept |= b.written;
                continue;
            }
            if (use_ring_ && !b.written) {
                const auto a = ring_.alloc(b.data.size(), core_);
                std::memcpy(a.ptr, b.data.data(), b.data.size());
                core_.stats().bytes_uploaded += b.data.size();
                glBindBufferRange(GL_SHADER_STORAGE_BUFFER, i, ring_.buffer(), a.offset,
                                  b.data.size());
                continue;
            }
            while (i >= ssbos_.size()) {
                ssbos_.push_back(0);
                glCreateBuffers(1, &ssbos_.back());
            }
            glNamedBufferData(ssbos_[i], b.data.size(), b.data.data(), GL_STREAM_DRAW);
            core_.stats().bytes_uploaded += b.data.size();
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER, i, ssbos_[i]);
        }

        const DrawCall &call = in.call;
        GLuint queries[3] = {};
        const bool logged = frame_log_begin(in, queries);
        if (call.indexed) {
            static const GLenum kTypes[] = { GL_UNSIGNED_BYTE, GL_UNSIGNED_SHORT,
                                             GL_UNSIGNED_INT };
            size_t index_offset = 0;
            GLuint index_buffer = index_buffer_;
            if (in.index_ref) {
                index_offset = in.index_ref.offset;
                index_buffer = kept_buffer(in.index_ref.id);
            } else if (use_ring_) {
                const auto a = ring_.alloc(in.indices.size(), core_);
                std::memcpy(a.ptr, in.indices.data(), in.indices.size());
                index_offset = a.offset;
                index_buffer = ring_.buffer();
            } else {
                glNamedBufferData(index_buffer_, in.indices.size(), in.indices.data(),
                                  GL_STREAM_DRAW);
            }
            core_.stats().bytes_uploaded += in.indices.size();
            glVertexArrayElementBuffer(vao_, index_buffer);
            glDrawElementsInstancedBaseVertexBaseInstance(
                mode, call.count, kTypes[std::min(call.index_format, 2u)],
                reinterpret_cast<const void *>(index_offset), call.instance_count,
                call.base_vertex, call.base_instance);
        } else {
            glDrawArraysInstancedBaseInstance(mode, call.first, call.count, call.instance_count,
                                              call.base_instance);
        }

        if (writes_images(in.bound_images) || wrote_kept) {
            glMemoryBarrier((writes_images(in.bound_images) ? kImageBarriers : 0) |
                            (wrote_kept ? kBufferBarriers : 0));
        }
        if (logged) {
            frame_log_end(in, queries);
        }
        for (size_t i = 0; i < in.storage_buffers.size(); i++) {
            StorageBufferData &b = in.storage_buffers[i];
            if (b.written && !b.ref) {
                glGetNamedBufferSubData(ssbos_[i], 0, b.data.size(), b.data.data());
            }
        }
        if (use_ring_) {
            ring_.end_draw();
        }
        check_errors_after("a draw");
        evict_textures(in);
        return true;
    }

    /*
     * Debug: T239_GPU_DRAW_LOG=<dir>: when <dir>/go exists, it is removed and
     * the next draws are written to <dir>/draws.txt with the number of samples
     * that pass, with a picture of every colour target when the next one is bound.
     */
    static constexpr GLenum kLogQueries[3] = { GL_SAMPLES_PASSED, GL_CLIPPING_OUTPUT_PRIMITIVES,
                                               GL_CLIPPING_INPUT_PRIMITIVES };

    bool frame_log_begin(const DrawInput &in, GLuint *queries)
    {
        static const char *dir = std::getenv("T239_GPU_DRAW_LOG");
        if (!dir) {
            return false;
        }
        const std::string base = dir;
        if (!log_file_) {
            if (++log_poll_ % 256 || std::remove((base + "/go").c_str())) {
                return false;
            }
            log_file_ = fopen((base + "/draws.txt").c_str(), "w");
            if (!log_file_) {
                return false;
            }
            log_draws_ = 0;
        }
        glCreateQueries(kLogQueries[0], 1, &queries[0]);
        glCreateQueries(kLogQueries[1], 1, &queries[1]);
        glCreateQueries(kLogQueries[2], 1, &queries[2]);
        for (int i = 0; i < 3; i++) {
            glBeginQuery(kLogQueries[i], queries[i]);
        }
        return true;
    }

    void frame_log_end(const DrawInput &in, GLuint *queries)
    {
        GLuint n[3] = {};
        for (int i = 0; i < 3; i++) {
            glEndQuery(kLogQueries[i]);
        }
        for (int i = 0; i < 3; i++) {
            glGetQueryObjectuiv(queries[i], GL_QUERY_RESULT, &n[i]);
        }
        glDeleteQueries(3, queries);
        GLfloat vp[4] = {};
        GLint sc[4] = {}, func = 0, cull = 0;
        glGetFloati_v(GL_VIEWPORT, 0, vp);
        glGetIntegeri_v(GL_SCISSOR_BOX, 0, sc);
        glGetIntegerv(GL_DEPTH_FUNC, &func);
        glGetIntegerv(GL_CULL_FACE_MODE, &cull);
        const ImageView &cv = in.color_views[0], &dv = in.depth_view;
        fprintf(log_file_,
                "%u %016llx count %u inst %u samples %u in %u out %u vp %g,%g %gx%g sc %d "
                "%d,%d %dx%d depth %d %x cull %d %x stencil %d color %llx %ux%u z %llx %ux%u\n",
                log_draws_, (unsigned long long)in.pipeline->id, in.call.count,
                in.call.instance_count, n[0], n[2], n[1], vp[0], vp[1], vp[2], vp[3],
                glIsEnabledi(GL_SCISSOR_TEST, 0), sc[0], sc[1], sc[2], sc[3],
                glIsEnabled(GL_DEPTH_TEST), func, glIsEnabled(GL_CULL_FACE), cull,
                glIsEnabled(GL_STENCIL_TEST), (unsigned long long)cv.image, cv.width, cv.height,
                (unsigned long long)dv.image, dv.width, dv.height);
        /* A picture after every 16th draw of a pass and of every small pass. */
        if (cv.image && cv.width >= 400 && (log_draws_ % 16 == 0 || in.call.count <= 6)) {
            std::vector<uint8_t> rgb(size_t(cv.width) * cv.height * 3);
            GLint pack = 4;
            glGetIntegerv(GL_PACK_ALIGNMENT, &pack);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            GLint read_fbo = 0, draw_fbo = 0, pack_buffer = 0;
            glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_fbo);
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_fbo);
            glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack_buffer);
            glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, draw_fbo);
            glReadBuffer(GL_COLOR_ATTACHMENT0);
            glReadPixels(0, 0, cv.width, cv.height, GL_RGB, GL_UNSIGNED_BYTE, rgb.data());
            glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
            glBindBuffer(GL_PIXEL_PACK_BUFFER, pack_buffer);
            glPixelStorei(GL_PACK_ALIGNMENT, pack);
            while (glGetError() != GL_NO_ERROR) {
            }
            char name[600];
            snprintf(name, sizeof(name), "%s/%04u.ppm", std::getenv("T239_GPU_DRAW_LOG"),
                     log_draws_);
            if (FILE *f = fopen(name, "wb")) {
                fprintf(f, "P6 %u %u 255\n", cv.width, cv.height);
                fwrite(rgb.data(), 1, rgb.size(), f);
                fclose(f);
            }
        }
        if (++log_draws_ >= 2200) {
            fclose(log_file_);
            log_file_ = nullptr;
        }
    }

    /*
     * Called on the thread that queues draws while this one runs earlier
     * ones. A texture reported present is pinned until the draw that relies
     * on it has run, so that eviction by a draw queued before it keeps it.
     */
    bool has_texture(uint64_t key, uint64_t seq) const override
    {
        std::lock_guard lock(texture_mutex_);
        auto it = textures_.find(key);
        if (it == textures_.end() || it->second.seq < seq) {
            return false;
        }
        pins_[key]++;
        return true;
    }

    void unpin_textures(const DrawInput &in)
    {
        std::lock_guard lock(texture_mutex_);
        for (const TextureData &t : in.textures) {
            if (t.key && t.data.empty()) {
                auto it = pins_.find(t.key);
                if (it != pins_.end() && --it->second == 0) {
                    pins_.erase(it);
                }
            }
        }
    }

    bool supports_target(uint32_t format) const override
    {
        return render_target_format(format).has_value();
    }

    void upload_target(uint64_t id, uint32_t format, const Surface &surface,
                       const std::vector<uint8_t> *raw) override
    {
        const GlFormat f = *render_target_format(format);
        const uint32_t width = surface.width, height = surface.height;
        Target &t = targets_[id];
        if (!t.texture || t.format != format || t.width != width || t.height != height) {
            /* Immutable storage cannot be resized, so replace the texture. */
            glDeleteTextures(1, &t.texture);
            glCreateTextures(GL_TEXTURE_2D, 1, &t.texture);
            glTextureStorage2D(t.texture, 1, f.internal, width, height);
            t.format = format;
            t.width = width;
            t.height = height;
            t.serial = ++target_serial_;
        }
        if (raw) {
            detiler_.to_linear(surface, 1, raw->data(), raw->size());
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glTextureSubImage2D(t.texture, 0, 0, 0, width, height, f.format, f.type, nullptr);
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        }
    }

    bool read_target(uint64_t id, const Surface &surface, std::vector<uint8_t> &raw) override
    {
        auto it = targets_.find(id);
        if (it == targets_.end()) {
            return false;
        }
        const Target &t = it->second;
        const GlFormat f = *render_target_format(t.format);
        const size_t size = size_t(t.width) * t.height * rt_format_bytes(t.format);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, detiler_.linear_buffer(size));
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glGetTextureImage(t.texture, 0, f.format, f.type, size, nullptr);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        detiler_.to_raw(surface, raw);
        return true;
    }

    void start_copy(uint64_t id) override
    {
        auto it = targets_.find(id);
        glDeleteSync(copy_fence_);
        copy_fence_ = nullptr;
        if (it == targets_.end()) {
            return;
        }
        const Target &t = it->second;
        const GlFormat f = *render_target_format(t.format);
        const size_t size = size_t(t.width) * t.height * rt_format_bytes(t.format);
        if (!reserve_copy(size)) {
            return;
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, copy_);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glGetTextureImage(t.texture, 0, f.format, f.type, size, nullptr);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        copy_fence_ = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        glFlush();
    }

    const uint8_t *finish_copy(bool &pending) override
    {
        pending = false;
        if (!copy_fence_) {
            return nullptr;
        }
        const GLenum status = glClientWaitSync(copy_fence_, 0, 0);
        if (status == GL_TIMEOUT_EXPIRED) {
            pending = true;
            return nullptr;
        }
        glDeleteSync(copy_fence_);
        copy_fence_ = nullptr;
        return status == GL_WAIT_FAILED ? nullptr : copy_map_;
    }

    bool supports_images() const override { return true; }
    void create_image(uint64_t id, const ImageDesc &desc) override { images_.create(id, desc); }
    void upload_image(uint64_t id, const ImageData &data) override
    {
        if (log_file_) {
            fprintf(log_file_, "# upload %llx\n", (unsigned long long)id);
        }
        images_.upload(id, data);
    }
    bool read_image(uint64_t id, uint32_t level, uint32_t layer,
                    std::vector<uint8_t> &raw) override
    {
        return images_.read(id, level, layer, raw);
    }
    void clear_image(const ImageClear &clear) override
    {
        state_valid_ = false;
        if (log_file_) {
            fprintf(log_file_, "# clear %llx mask %x %g %g %g %g depth %d %g stencil %d %u,%u-%u,%u\n",
                    (unsigned long long)clear.view.image, clear.color_mask, clear.color[0],
                    clear.color[1], clear.color[2], clear.color[3], clear.clear_depth, clear.depth,
                    clear.clear_stencil, clear.x0, clear.y0, clear.x1, clear.y1);
        }
        images_.clear(clear);
    }
    bool supports_buffers() const override
    {
        GLint page = 0;
        if (epoxy_has_gl_extension("GL_ARB_sparse_buffer")) {
            glGetIntegerv(GL_SPARSE_BUFFER_PAGE_SIZE_ARB, &page);
        }
        return page > 0 && BufferCache::kBlock % page == 0;
    }
    void create_buffer(uint64_t id, uint64_t size) override
    {
        GLuint &buffer = kept_buffers_[id];
        glCreateBuffers(1, &buffer);
        glNamedBufferStorage(buffer, size, nullptr,
                             GL_SPARSE_STORAGE_BIT_ARB | GL_DYNAMIC_STORAGE_BIT);
    }
    void commit_buffer(uint64_t id, uint64_t offset, uint64_t size) override
    {
        glNamedBufferPageCommitmentARB(kept_buffer(id), offset, size, GL_TRUE);
    }
    void upload_buffer(uint64_t id, uint64_t offset, const std::vector<uint8_t> &data) override
    {
        glNamedBufferSubData(kept_buffer(id), offset, data.size(), data.data());
    }
    bool read_buffers(std::vector<BufferRead> &reads) override
    {
        /* Gather them, to wait for the GPU once. */
        size_t total = 0;
        for (const BufferRead &r : reads) {
            total += r.data.size();
        }
        if (!read_buffer_) {
            glCreateBuffers(1, &read_buffer_);
        }
        if (read_size_ < total) {
            read_size_ = total;
            glNamedBufferData(read_buffer_, total, nullptr, GL_STREAM_READ);
        }
        size_t at = 0;
        for (const BufferRead &r : reads) {
            glCopyNamedBufferSubData(kept_buffer(r.id), read_buffer_, r.offset, at, r.data.size());
            at += r.data.size();
        }
        std::vector<uint8_t> all(total);
        glGetNamedBufferSubData(read_buffer_, 0, total, all.data());
        at = 0;
        for (BufferRead &r : reads) {
            std::memcpy(r.data.data(), all.data() + at, r.data.size());
            at += r.data.size();
        }
        return true;
    }
    void drop_buffer(uint64_t id) override
    {
        glDeleteBuffers(1, &kept_buffers_[id]);
        kept_buffers_.erase(id);
    }

    void copy_image(const ImageCopy &copy) override
    {
        if (log_file_) {
            fprintf(log_file_, "# copy %llx -> %llx\n", (unsigned long long)copy.from,
                    (unsigned long long)copy.to);
        }
        images_.copy_part(copy);
    }
    void drop_image(uint64_t id) override { images_.drop(id); }

    void start_image_copy(uint64_t id) override
    {
        glDeleteSync(copy_fence_);
        copy_fence_ = nullptr;
        const size_t size = images_.copy_size(id);
        if (!size || !reserve_copy(size)) {
            return;
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, copy_);
        const bool ok = images_.copy(id, size);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        if (ok) {
            copy_fence_ = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        }
        glFlush();
    }

    /* Have copy_map_ hold @size bytes. */
    bool reserve_copy(size_t size)
    {
        if (size > copy_capacity_) {
            const GLbitfield flags = GL_MAP_READ_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
            glDeleteBuffers(1, &copy_);
            glCreateBuffers(1, &copy_);
            glNamedBufferStorage(copy_, size, nullptr, flags | GL_CLIENT_STORAGE_BIT);
            copy_map_ = static_cast<const uint8_t *>(glMapNamedBufferRange(copy_, 0, size, flags));
            copy_capacity_ = copy_map_ ? size : 0;
        }
        return copy_map_ != nullptr;
    }

    void clear_target(uint64_t id, const TargetClear &c) override
    {
        auto it = targets_.find(id);
        if (it == targets_.end()) {
            return;
        }
        const Target &t = it->second;
        glNamedFramebufferTexture(clear_fbo_, GL_COLOR_ATTACHMENT0, t.texture, 0);
        glNamedFramebufferDrawBuffer(clear_fbo_, GL_COLOR_ATTACHMENT0);
        /* The next draw sets all of this state again. */
        state_valid_ = false;
        glDisable(GL_RASTERIZER_DISCARD);
        glEnablei(GL_SCISSOR_TEST, 0);
        glScissorIndexed(0, c.x0, c.y0, c.x1 - c.x0, c.y1 - c.y0);
        glColorMaski(0, c.color_mask & 1, (c.color_mask >> 1) & 1, (c.color_mask >> 2) & 1,
                     (c.color_mask >> 3) & 1);
        /* The 3D engine encodes sRGB clear colors whatever the framebuffer setting. */
        glEnable(GL_FRAMEBUFFER_SRGB);
        const GlFormat f = *render_target_format(t.format);
        if (f.format == GL_RGBA_INTEGER || f.format == GL_RED_INTEGER) {
            glClearNamedFramebufferuiv(clear_fbo_, GL_COLOR, 0, c.raw);
        } else {
            glClearNamedFramebufferfv(clear_fbo_, GL_COLOR, 0, c.color);
        }
    }

    void drop_target(uint64_t id) override
    {
        auto it = targets_.find(id);
        if (it != targets_.end()) {
            glDeleteTextures(1, &it->second.texture);
            targets_.erase(it);
        }
    }

    void flush() override
    {
        if (errors_unchecked_) {
            log_errors("in a submission");
        }
    }

    bool capturing() const override { return renderdoc_ && renderdoc_->capturing(); }
    void end_capture() override
    {
        if (renderdoc_) {
            renderdoc_->end();
        }
    }

private:
    /* What may use an image after a shader stored to it. */
    static constexpr GLbitfield kImageBarriers =
        GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT |
        GL_FRAMEBUFFER_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT | GL_PIXEL_BUFFER_BARRIER_BIT;

    static bool writes_images(const std::vector<BoundImage> &images)
    {
        return std::any_of(images.begin(), images.end(),
                           [](const BoundImage &b) { return b.written && b.view.image; });
    }

    /* Whether the draw reads what earlier ones drew to the same framebuffer. */
    static bool samples_a_target(const DrawInput &in)
    {
        for (const BoundTexture &t : in.bound_textures) {
            const uint64_t image = t.view.image;
            if (image && (image == in.depth_view.image ||
                          std::any_of(in.color_views.begin(), in.color_views.end(),
                                      [&](const ImageView &v) { return v.image == image; }))) {
                return true;
            }
        }
        return false;
    }

    void bind_images(const std::vector<BoundTexture> &textures,
                     const std::vector<BoundImage> &images)
    {
        for (const BoundTexture &t : textures) {
            if (t.unit < GLuint(max_texture_units_)) {
                images_.bind_texture(t);
            } else {
                core_.log_once("gpu: gl: unimplemented: texture unit %u", t.unit);
            }
        }
        for (const BoundImage &b : images) {
            if (b.unit < GLuint(max_image_units_)) {
                images_.bind_image(b);
            } else {
                core_.log_once("gpu: gl: unimplemented: image unit %u", b.unit);
            }
        }
    }

    void set_stencil_face(GLenum face, const EngineRegs &r, uint32_t op, uint32_t ref,
                          uint32_t func_mask, uint32_t mask)
    {
        glStencilFuncSeparate(face, compare_func(r[op + 3]), ref & 0xff, func_mask);
        glStencilOpSeparate(face, stencil_op(r[op]), stencil_op(r[op + 1]), stencil_op(r[op + 2]));
        glStencilMaskSeparate(face, mask);
    }

    void set_depth_stencil(const EngineRegs &r)
    {
        const auto enable = [](GLenum what, bool on) { on ? glEnable(what) : glDisable(what); };
        const bool zeta = r[kZetaEnable];
        enable(GL_DEPTH_TEST, zeta && r[kDepthTestEnable]);
        glDepthMask(r[kDepthWrite] ? GL_TRUE : GL_FALSE);
        glDepthFunc(compare_func(r[kDepthFunc]));
        /* As yuzu's SyncDepthClamp. */
        const uint32_t clip = (r[kViewportClipControl] >> 11) & 7;
        enable(GL_DEPTH_CLAMP, clip != 1 && clip != 3 && clip != 5);

        enable(GL_STENCIL_TEST, zeta && r[kStencilEnable]);
        set_stencil_face(GL_FRONT, r, kStencilFrontOp, r[kStencilFrontRef],
                         r[kStencilFrontRef + 1], r[kStencilFrontRef + 2]);
        if (r[kStencilTwoSide]) {
            set_stencil_face(GL_BACK, r, kStencilBackOp, r[kStencilBackRef],
                             r[kStencilBackRef + 2], r[kStencilBackRef + 1]);
        } else {
            set_stencil_face(GL_BACK, r, kStencilFrontOp, r[kStencilFrontRef],
                             r[kStencilFrontRef + 1], r[kStencilFrontRef + 2]);
        }

        enable(GL_POLYGON_OFFSET_POINT, r[kPolygonOffsetPoint]);
        enable(GL_POLYGON_OFFSET_LINE, r[kPolygonOffsetPoint + 1]);
        enable(GL_POLYGON_OFFSET_FILL, r[kPolygonOffsetPoint + 2]);
        /* The hardware's units are half of OpenGL's. */
        glPolygonOffsetClamp(reg_float(r, kSlopeScaleBias), reg_float(r, kDepthBias) / 2.0f,
                             reg_float(r, kDepthBiasClamp));
        if (r[kDepthBoundsEnable]) {
            core_.log_once("gpu: gl: unimplemented: depth bounds test");
        }
        if (r[kAlphaTestEnable]) {
            core_.log_once("gpu: gl: unimplemented: alpha test");
        }
        glEnable(GL_PROGRAM_POINT_SIZE);
        const float point_size = reg_float(r, kPointSize);
        glPointSize(point_size > 0.0f ? point_size : 1.0f);
        if (r[kPatchVertices]) {
            glPatchParameteri(GL_PATCH_VERTICES, r[kPatchVertices]);
        }
    }

    bool dispatch(ComputeInput &in) override
    {
        if (log_file_) {
            fprintf(log_file_, "# dispatch %016llx %ux%ux%u:", (unsigned long long)in.pipeline->id,
                    in.grid[0], in.grid[1], in.grid[2]);
            for (const BoundImage &b : in.bound_images) {
                fprintf(log_file_, " %s%llx", b.written ? "w" : "r",
                        (unsigned long long)b.view.image);
            }
            fprintf(log_file_, "\n");
        }
        const GLuint program = get_compute_program(*in.pipeline);
        if (!program) {
            return false;
        }
        glUseProgram(program);
        for (size_t i = 0; i < in.uniform_buffers.size(); i++) {
            if (i == ubos_.size()) {
                ubos_.push_back(0);
                glCreateBuffers(1, &ubos_.back());
            }
            glNamedBufferData(ubos_[i], kUniformBufferSize, in.uniform_buffers[i].data(),
                              GL_STREAM_DRAW);
            glBindBufferBase(GL_UNIFORM_BUFFER, i, ubos_[i]);
        }
        bool wrote_kept = false;
        for (size_t i = 0; i < in.storage_buffers.size(); i++) {
            while (i >= ssbos_.size()) {
                ssbos_.push_back(0);
                glCreateBuffers(1, &ssbos_.back());
            }
            const StorageBufferData &b = in.storage_buffers[i];
            if (b.ref) {
                bind_kept_storage(i, b);
                wrote_kept |= b.written;
                continue;
            }
            glNamedBufferData(ssbos_[i], b.data.size(), b.data.data(), GL_STREAM_DRAW);
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER, i, ssbos_[i]);
        }
        bind_images(in.bound_textures, in.bound_images);
        glDispatchCompute(in.grid[0], in.grid[1], in.grid[2]);
        glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT |
                        (writes_images(in.bound_images) ? kImageBarriers : 0) |
                        (wrote_kept ? kBufferBarriers : 0));
        for (size_t i = 0; i < in.storage_buffers.size(); i++) {
            StorageBufferData &b = in.storage_buffers[i];
            if (b.written && !b.ref) {
                glGetNamedBufferSubData(ssbos_[i], 0, b.data.size(), b.data.data());
            }
        }
        check_errors_after("a dispatch");
        return true;
    }

    /*
     * glGetError can wait for the driver's thread: once per submission,
     * unless T239_GPU_GL_CHECK=1 asks which draw or dispatch failed.
     */
    void check_errors_after(const char *what)
    {
        static const bool each = [] {
            const char *e = std::getenv("T239_GPU_GL_CHECK");
            return e && *e && *e != '0';
        }();
        if (!each) {
            errors_unchecked_ = true;
            return;
        }
        const std::string when = std::string("after ") + what;
        log_errors(when.c_str());
    }

    void log_errors(const char *when)
    {
        errors_unchecked_ = false;
        /* One flag per kind of error; the bound is for a lost context. */
        for (int i = 0; i < 16; i++) {
            const GLenum error = glGetError();
            if (error == GL_NO_ERROR) {
                break;
            }
            core_.log_once("gpu: gl: error 0x%x %s", error, when);
        }
    }

    GLuint get_compute_program(const ComputePipeline &pipeline)
    {
        auto it = programs_.find(pipeline.id);
        if (it != programs_.end()) {
            return it->second;
        }
        const uint64_t check = disk_ ? disk_hash(pipeline.glsl.data(), pipeline.glsl.size()) : 0;
        if (const GLuint cached = load_program(pipeline.id, check)) {
            programs_[pipeline.id] = cached;
            return cached;
        }
        const int64_t begin = t239_perf_begin();
        GLuint program = create_program();
        const GLuint shader = glCreateShader(GL_COMPUTE_SHADER);
        const char *src = pipeline.glsl.c_str();
        glShaderSource(shader, 1, &src, nullptr);
        glCompileShader(shader);
        GLint status = 0;
        glGetShaderiv(shader, GL_COMPILE_STATUS, &status);
        bool ok = status != 0;
        if (!ok) {
            log_info(pipeline.id, "compile", shader, false);
        } else {
            glAttachShader(program, shader);
            glLinkProgram(program);
            glGetProgramiv(program, GL_LINK_STATUS, &status);
            ok = status != 0;
            if (!ok) {
                log_info(pipeline.id, "link", program, true);
            }
        }
        glDeleteShader(shader);
        if (!ok) {
            glDeleteProgram(program);
            program = 0;
        } else {
            t239_perf_end(T239_PERF_PROGRAM_LINK, begin);
            store_program(pipeline.id, check, program);
        }
        programs_[pipeline.id] = program;
        return program;
    }

    GLuint get_program(const GraphicsPipeline &pipeline)
    {
        auto it = programs_.find(pipeline.id);
        if (it != programs_.end()) {
            return it->second;
        }
        static const GLenum kStages[kNumHostStages] = {
            GL_VERTEX_SHADER, GL_TESS_CONTROL_SHADER, GL_TESS_EVALUATION_SHADER,
            GL_GEOMETRY_SHADER, GL_FRAGMENT_SHADER,
        };
        uint64_t check = 0;
        if (disk_) {
            for (uint32_t s = 0; s < kNumHostStages; s++) {
                check = disk_hash(pipeline.glsl[s].data(), pipeline.glsl[s].size(), check + s);
            }
        }
        for (uint32_t s = 0; s < kNumHostStages; s++) {
            if (pipeline.present[s] && pipeline.info[s].uses_render_area) {
                core_.log_once("gpu: gl: unimplemented: render area uniform");
            }
        }
        if (const GLuint cached = load_program(pipeline.id, check)) {
            programs_[pipeline.id] = cached;
            return cached;
        }
        const int64_t begin = t239_perf_begin();
        GLuint program = create_program();
        GLuint shaders[kNumHostStages] = {};
        bool ok = true;
        for (uint32_t s = 0; s < kNumHostStages && ok; s++) {
            if (!pipeline.present[s]) {
                continue;
            }
            shaders[s] = glCreateShader(kStages[s]);
            const char *src = pipeline.glsl[s].c_str();
            glShaderSource(shaders[s], 1, &src, nullptr);
            glCompileShader(shaders[s]);
            GLint status;
            glGetShaderiv(shaders[s], GL_COMPILE_STATUS, &status);
            if (!status) {
                log_info(pipeline.id, "compile", shaders[s], false);
                ok = false;
            }
            glAttachShader(program, shaders[s]);
        }
        if (ok) {
            glLinkProgram(program);
            GLint status;
            glGetProgramiv(program, GL_LINK_STATUS, &status);
            if (!status) {
                log_info(pipeline.id, "link", program, true);
                ok = false;
            }
        }
        for (GLuint shader : shaders) {
            if (shader) {
                glDeleteShader(shader);
            }
        }
        if (!ok) {
            glDeleteProgram(program);
            program = 0;
        } else {
            t239_perf_end(T239_PERF_PROGRAM_LINK, begin);
            store_program(pipeline.id, check, program);
        }
        programs_[pipeline.id] = program;
        return program;
    }

    /* A program whose binary can be read back, for the disk cache. */
    GLuint create_program()
    {
        const GLuint program = glCreateProgram();
        if (disk_) {
            glProgramParameteri(program, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
        }
        return program;
    }

    /* The cached program of pipeline @id, or 0 if there is none the driver takes. */
    GLuint load_program(uint64_t id, uint64_t check)
    {
        if (!disk_) {
            return 0;
        }
        const int64_t begin = t239_perf_begin();
        GLuint program = 0;
        disk_->find(kRecordProgram, id, [&](const std::vector<uint8_t> &record) {
            uint32_t format = 0;
            std::vector<uint8_t> binary;
            if (!load_program_record(record, id, check, format, binary)) {
                return false;
            }
            /* An error left by earlier work is not this binary's: report it first. */
            if (errors_unchecked_) {
                log_errors("in a submission");
            }
            program = glCreateProgram();
            glProgramBinary(program, format, binary.data(), GLsizei(binary.size()));
            GLint status = 0;
            glGetProgramiv(program, GL_LINK_STATUS, &status);
            const bool ok = glGetError() == GL_NO_ERROR && status;
            if (!ok) {
                core_.log_once("gpu: gl: the driver refused a cached program, compiling again");
                t239_perf_end(T239_PERF_PROGRAM_REJECT, t239_perf_begin());
                glDeleteProgram(program);
                program = 0;
            }
            return true; /* older records of this program are no better */
        });
        if (program) {
            t239_perf_end(T239_PERF_PROGRAM_BINARY, begin);
        }
        return program;
    }

    void store_program(uint64_t id, uint64_t check, GLuint program)
    {
        if (!disk_) {
            return;
        }
        GLint length = 0;
        glGetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &length);
        if (length <= 0) {
            return;
        }
        std::vector<uint8_t> binary(length);
        GLenum format = 0;
        GLsizei written = 0;
        glGetProgramBinary(program, length, &written, &format, binary.data());
        if (written <= 0) {
            return;
        }
        binary.resize(written);
        disk_->store(kRecordProgram, id, save_program_record(id, check, format, binary));
    }

    void log_info(uint64_t id, const char *what, GLuint object, bool is_program)
    {
        char log[512] = "";
        if (is_program) {
            glGetProgramInfoLog(object, sizeof(log), nullptr, log);
        } else {
            glGetShaderInfoLog(object, sizeof(log), nullptr, log);
        }
        core_.log_once("gpu: gl: pipeline %" PRIu64 " failed to %s: %s", id, what, log);
    }

    bool bind_targets(DrawInput &in)
    {
        GLenum buffers[kNumRenderTargets];
        bool any = false, changed = false;
        for (uint32_t i = 0; i < kNumRenderTargets; i++) {
            auto it = in.targets[i].id ? targets_.find(in.targets[i].id) : targets_.end();
            const bool present = it != targets_.end();
            /*
             * A new texture has a new serial, even if it reuses a name: what
             * is attached is only replaced when that differs.
             */
            const uint64_t serial = present ? it->second.serial : 0;
            if (serial != attached_[i]) {
                glNamedFramebufferTexture(fbo_, GL_COLOR_ATTACHMENT0 + i,
                                          present ? it->second.texture : 0, 0);
                attached_[i] = serial;
                changed = true;
            }
            buffers[i] = present ? GL_COLOR_ATTACHMENT0 + i : GL_NONE;
            any |= present;
        }
        if (changed) {
            fbo_status_ = 0;
        }
        if (!any) {
            return false;
        }
        if (!fbo_status_) {
            glNamedFramebufferDrawBuffers(fbo_, kNumRenderTargets, buffers);
            fbo_status_ = glCheckNamedFramebufferStatus(fbo_, GL_FRAMEBUFFER);
        }
        if (fbo_status_ != GL_FRAMEBUFFER_COMPLETE) {
            core_.log_once("gpu: gl: framebuffer incomplete: 0x%x", fbo_status_);
            return false;
        }
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo_);
        return true;
    }

    /* Every register set_state() reads, as (first, count). */
    static constexpr std::pair<uint32_t, uint32_t> kStateRegs[] = {
        { kRasterizeEnable, 1 },     { kViewportTransform0, 6 },
        { kDepthMode, 1 },           { kScissor0, 3 },
        { kColorMaskCommon, 1 },     { kSurfaceClip, 2 },
        { kDepthTestEnable, 1 },     { kBlendPerTargetEnabled, 1 },
        { kPolygonOffsetPoint, 4 },  { kStencilBackRef, 3 },
        { kDepthWrite, 2 },          { kDepthFunc, 1 },
        { kStencilEnable, 8 },       { kPointSize, 1 },
        { kSlopeScaleBias, 1 },      { kStencilTwoSide, 5 },
        { kDepthBias, 1 },           { kDepthBiasClamp, 1 },
        { kViewportClipControl, 1 }, { kDepthBoundsEnable, 1 },
        { kBlendColor, 4 },          { kBlend, 8 },
        { kBlendEnable0, kNumRenderTargets },
        { kWindowOrigin, 1 },        { kZetaEnable, 1 },
        { kFramebufferSrgb, 1 },     { kPrimitiveRestartEnable, 1 },
        { kPrimitiveRestartIndex, 1 },
        { kViewportScaleOffsetEnabled, 1 },
        { kCullEnable, 1 },          { kFrontFace, 1 },
        { kCullFace, 1 },            { kColorMask0, kNumRenderTargets },
        { kBlendPerTarget0, 8 * kNumRenderTargets },
    };
    static constexpr size_t kStateWords = [] {
        size_t n = 1; /* the target height */
        for (const auto &range : kStateRegs) {
            n += range.second;
        }
        return n;
    }();

    void set_state(const EngineRegs &r, uint32_t target_height)
    {
        /*
         * Draws mostly leave this state alone: compare what it is made from.
         * clear_target() and the draw log change it, and say so.
         */
        std::array<uint32_t, kStateWords> state;
        size_t n = 0;
        state[n++] = target_height;
        for (const auto &[first, count] : kStateRegs) {
            std::copy_n(r.begin() + first, count, state.begin() + n);
            n += count;
        }
        if (state_valid_ && state == state_) {
            return;
        }
        state_ = state;
        state_valid_ = true;

        if (r[kRasterizeEnable]) {
            glDisable(GL_RASTERIZER_DISCARD);
        } else {
            glEnable(GL_RASTERIZER_DISCARD);
        }

        /* Viewport and clip control, as yuzu's SyncViewport. */
        const uint32_t vt = kViewportTransform0;
        const float scale_y = reg_float(r, vt + 1);
        const bool lower_left = r[kWindowOrigin] & 1;
        bool flip_y = scale_y < 0.0f;
        if (lower_left) {
            flip_y = !flip_y;
        }
        const bool zero_to_one = r[kDepthMode] == 1;
        glClipControl(flip_y ? GL_UPPER_LEFT : GL_LOWER_LEFT,
                      zero_to_one ? GL_ZERO_TO_ONE : GL_NEGATIVE_ONE_TO_ONE);

        GLenum front = r[kFrontFace] == GL_CW ? GL_CW : GL_CCW;
        bool flip_faces = true;
        if (r[kWindowOrigin] & (1u << 4)) {
            flip_faces = !flip_faces;
        }
        if (scale_y < 0.0f) {
            flip_faces = !flip_faces;
        }
        if (flip_faces) {
            front = front == GL_CW ? GL_CCW : GL_CW;
        }
        glFrontFace(front);
        if (r[kCullEnable]) {
            glEnable(GL_CULL_FACE);
            glCullFace(r[kCullFace]);
        } else {
            glDisable(GL_CULL_FACE);
        }

        if (r[kViewportScaleOffsetEnabled]) {
            const float scale_x = reg_float(r, vt);
            float x = reg_float(r, vt + 3) - scale_x;
            float y = reg_float(r, vt + 4) - scale_y;
            float width = scale_x * 2.0f;
            float height = scale_y * 2.0f;
            if (height < 0) {
                y += height;
                height = -height;
            }
            glViewportIndexedf(0, x, y, width != 0.0f ? width : 1.0f,
                               height != 0.0f ? height : 1.0f);
            const double reduce_z = zero_to_one ? 0.0 : 1.0;
            const double scale_z = reg_float(r, vt + 2);
            const double translate_z = reg_float(r, vt + 5);
            glDepthRangeIndexed(0, translate_z - scale_z * reduce_z, translate_z + scale_z);
        } else {
            const uint32_t h = r[kSurfaceClip], v = r[kSurfaceClip + 1];
            const float width = h >> 16, height = v >> 16;
            glViewportIndexedf(0, h & 0xffff, v & 0xffff, width ? width : 1.0f,
                               height ? height : 1.0f);
        }

        if (r[kScissor0] & 1) {
            const uint32_t h = r[kScissor0 + 1], v = r[kScissor0 + 2];
            const int32_t x0 = h & 0xffff, x1 = h >> 16;
            int32_t y0 = v & 0xffff, y1 = v >> 16;
            if (lower_left) {
                const int32_t t = y0;
                y0 = int32_t(target_height) - y1;
                y1 = int32_t(target_height) - t;
            }
            glEnablei(GL_SCISSOR_TEST, 0);
            glScissorIndexed(0, x0, y0, std::max(x1 - x0, 0), std::max(y1 - y0, 0));
        } else {
            glDisablei(GL_SCISSOR_TEST, 0);
        }

        set_depth_stencil(r);

        if (r[kPrimitiveRestartEnable]) {
            glEnable(GL_PRIMITIVE_RESTART);
            glPrimitiveRestartIndex(r[kPrimitiveRestartIndex]);
        } else {
            glDisable(GL_PRIMITIVE_RESTART);
        }
        if (r[kFramebufferSrgb]) {
            glEnable(GL_FRAMEBUFFER_SRGB);
        } else {
            glDisable(GL_FRAMEBUFFER_SRGB);
        }

        glBlendColor(reg_float(r, kBlendColor), reg_float(r, kBlendColor + 1),
                     reg_float(r, kBlendColor + 2), reg_float(r, kBlendColor + 3));
        const bool per_target = r[kBlendPerTargetEnabled];
        for (uint32_t i = 0; i < kNumRenderTargets; i++) {
            const uint32_t m = r[kColorMaskCommon] ? r[kColorMask0] : r[kColorMask0 + i];
            glColorMaski(i, m & 1, (m >> 4) & 1, (m >> 8) & 1, (m >> 12) & 1);
            if (!r[kBlendEnable0 + i]) {
                glDisablei(GL_BLEND, i);
                continue;
            }
            glEnablei(GL_BLEND, i);
            /* separate_alpha, color op/src/dst, alpha op/src, then alpha dst. */
            uint32_t b[7];
            if (per_target) {
                for (uint32_t k = 0; k < 7; k++) {
                    b[k] = r[kBlendPerTarget0 + 8 * i + k];
                }
            } else {
                for (uint32_t k = 0; k < 6; k++) {
                    b[k] = r[kBlend + k];
                }
                b[6] = r[kBlend + 7];
            }
            /*
             * NVN leaves separate_alpha clear and still relies on the alpha
             * factors, e.g. for an alpha-only pass with color Zero/One, so
             * they always apply, as in yuzu and Ryujinx.
             */
            glBlendEquationSeparatei(i, blend_equation(b[1]), blend_equation(b[4]));
            glBlendFuncSeparatei(i, blend_factor(b[2]), blend_factor(b[3]),
                                 blend_factor(b[5]), blend_factor(b[6]));
        }
    }

    void bind_textures(const DrawInput &in)
    {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        for (const TextureData &t : in.textures) {
            GLuint tex = 0;
            if (t.key) {
                auto it = textures_.find(t.key);
                if (!t.data.empty()) {
                    /* New, or newer contents. */
                    const GLuint created = create_texture(t);
                    std::lock_guard lock(texture_mutex_);
                    if (it == textures_.end()) {
                        it = textures_.emplace(t.key, CachedTexture{}).first;
                    }
                    glDeleteTextures(1, &it->second.texture);
                    it->second = { created, t.seq };
                }
                tex = it != textures_.end() ? it->second.texture : 0;
            }
            glBindTextureUnit(t.unit, tex);
            glBindSampler(t.unit, tex ? get_sampler(t.tsc) : 0);
        }
    }

    GLuint create_texture(const TextureData &t)
    {
        const GlFormat f = texture_gl_format(t.format.host);
        const GLsizei w = t.tic.width(), h = t.tic.height();
        const void *data = t.data.data();
        size_t size = t.data.size();
        if (!t.linear) {
            size = detiler_.to_linear(t.layout, t.layers, t.data.data(), t.layer_bytes);
            data = nullptr; /* from the start of the pixel unpack buffer */
        }
        GLuint tex;
        if (t.array) {
            glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &tex);
            glTextureStorage3D(tex, 1, f.internal, w, h, t.layers);
            if (t.format.compressed) {
                glCompressedTextureSubImage3D(tex, 0, 0, 0, 0, w, h, t.layers, f.internal, size,
                                              data);
            } else {
                glTextureSubImage3D(tex, 0, 0, 0, 0, w, h, t.layers, f.format, f.type, data);
            }
        } else {
            glCreateTextures(GL_TEXTURE_2D, 1, &tex);
            glTextureStorage2D(tex, 1, f.internal, w, h);
            if (t.format.compressed) {
                glCompressedTextureSubImage2D(tex, 0, 0, 0, w, h, f.internal, size, data);
            } else {
                glTextureSubImage2D(tex, 0, 0, 0, w, h, f.format, f.type, data);
            }
        }
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        const GLint swizzle[4] = {
            swizzle_source(t.tic.swizzle(0)), swizzle_source(t.tic.swizzle(1)),
            swizzle_source(t.tic.swizzle(2)), swizzle_source(t.tic.swizzle(3)),
        };
        glTextureParameteriv(tex, GL_TEXTURE_SWIZZLE_RGBA, swizzle);
        glTextureParameteri(tex, GL_TEXTURE_MAX_LEVEL, 0);
        return tex;
    }

    GLuint get_sampler(const uint32_t tsc[8])
    {
        uint64_t key = 0xcbf29ce484222325ull;
        for (uint32_t i = 0; i < 8; i++) {
            key = (key ^ tsc[i]) * 0x100000001b3ull;
        }
        GLuint &sampler = samplers_[key];
        if (sampler) {
            return sampler;
        }
        glCreateSamplers(1, &sampler);
        glSamplerParameteri(sampler, GL_TEXTURE_WRAP_S, wrap_mode(tsc[0] & 7));
        glSamplerParameteri(sampler, GL_TEXTURE_WRAP_T, wrap_mode((tsc[0] >> 3) & 7));
        glSamplerParameteri(sampler, GL_TEXTURE_WRAP_R, wrap_mode((tsc[0] >> 6) & 7));
        /* Only level 0 is uploaded, so mipmap filtering does not apply. */
        glSamplerParameteri(sampler, GL_TEXTURE_MAG_FILTER,
                            (tsc[1] & 3) == 2 ? GL_LINEAR : GL_NEAREST);
        glSamplerParameteri(sampler, GL_TEXTURE_MIN_FILTER,
                            ((tsc[1] >> 4) & 3) == 2 ? GL_LINEAR : GL_NEAREST);
        float border[4];
        std::memcpy(border, &tsc[4], sizeof(border));
        glSamplerParameterfv(sampler, GL_TEXTURE_BORDER_COLOR, border);
        return sampler;
    }

    /* Bound the cache; keep what this draw uses, since the caller checked for it. */
    void evict_textures(const DrawInput &in)
    {
        constexpr size_t kMaxTextures = 1024;
        std::lock_guard lock(texture_mutex_);
        if (textures_.size() <= kMaxTextures) {
            return;
        }
        std::unordered_map<uint64_t, CachedTexture> keep;
        for (const TextureData &t : in.textures) {
            auto it = textures_.find(t.key);
            if (it != textures_.end()) {
                keep.insert(*it);
                textures_.erase(it);
            }
        }
        /* Textures that queued draws rely on must stay. */
        for (const auto &[key, count] : pins_) {
            auto it = textures_.find(key);
            if (it != textures_.end()) {
                keep.insert(*it);
                textures_.erase(it);
            }
        }
        for (auto &[key, cached] : textures_) {
            glDeleteTextures(1, &cached.texture);
        }
        textures_ = std::move(keep);
    }

    GLuint kept_buffer(uint64_t id) const
    {
        const auto it = kept_buffers_.find(id);
        return it == kept_buffers_.end() ? 0 : it->second;
    }

    void bind_kept_storage(size_t i, const StorageBufferData &b)
    {
        glBindBufferRange(GL_SHADER_STORAGE_BUFFER, i, kept_buffer(b.ref.id), b.ref.offset,
                          b.size);
    }

    /* Upper bound of what a draw writes to the ring. */
    static size_t ring_bytes(const DrawInput &in)
    {
        size_t n = in.indices.size() + UploadRing::kAlign;
        for (const auto &s : in.streams) {
            n += s.enabled && !s.ref ? s.base + s.data.size() + UploadRing::kAlign : 0;
        }
        for (const auto &u : in.uniform_buffers) {
            n += u.size() + UploadRing::kAlign;
        }
        for (const auto &b : in.storage_buffers) {
            n += b.data.size() + UploadRing::kAlign;
        }
        return n;
    }

    /*
     * Constant buffers change rarely: if slot @i holds the same bytes as when
     * it was last written to the ring, and that region is intact, bind it again.
     */
    void bind_uniform_buffer(size_t i, const std::vector<uint8_t> &data, size_t upcoming)
    {
        if (use_ring_) {
            if (i >= ubo_slots_.size()) {
                ubo_slots_.resize(i + 1);
            }
            UboSlot &slot = ubo_slots_[i];
            if (!slot.data.empty() && slot.data == data && ring_.still_valid(slot.pos, upcoming)) {
                glBindBufferRange(GL_UNIFORM_BUFFER, i, ring_.buffer(), slot.offset, data.size());
                return;
            }
            const auto a = ring_.alloc(data.size(), core_);
            std::memcpy(a.ptr, data.data(), data.size());
            core_.stats().bytes_uploaded += data.size();
            slot = { data, a.pos, a.offset };
            glBindBufferRange(GL_UNIFORM_BUFFER, i, ring_.buffer(), a.offset, data.size());
            return;
        }
        if (i == ubos_.size()) {
            ubos_.push_back(0);
            glCreateBuffers(1, &ubos_.back());
        }
        glNamedBufferData(ubos_[i], data.size(), data.data(), GL_STREAM_DRAW);
        core_.stats().bytes_uploaded += data.size();
        glBindBufferBase(GL_UNIFORM_BUFFER, i, ubos_[i]);
    }

    void bind_vertex_input(const DrawInput &in)
    {
        glBindVertexArray(vao_);
        /* GL has fewer binding slots than Maxwell has streams; give them out in use order. */
        int binding_of[kNumVertexStreams];
        std::fill(std::begin(binding_of), std::end(binding_of), -1);
        GLuint next_binding = 0;
        for (uint32_t i = 0; i < 32; i++) {
            const uint32_t format = in.regs[kVertexAttribFormat0 + i];
            const uint32_t stream = format & 0x1f;
            const auto f = attrib_format(format);
            const bool used = !(format & (1u << 6)) && f && in.streams[stream].enabled;
            if (i >= GLuint(max_attribs_)) {
                if (used) {
                    core_.log_once("gpu: gl: unimplemented: vertex attribute %u", i);
                }
                continue;
            }
            if (used && binding_of[stream] < 0 && next_binding < GLuint(max_bindings_)) {
                const VertexStreamData &d = in.streams[stream];
                const GLuint b = next_binding++;
                binding_of[stream] = b;
                core_.stats().bytes_uploaded += d.data.size();
                if (d.ref) {
                    glVertexArrayVertexBuffer(vao_, b, kept_buffer(d.ref.id), d.ref.offset,
                                              d.stride);
                } else if (use_ring_) {
                    /* Vertex 0 is at @base bytes before the data; skipped bytes are never read. */
                    const auto a = ring_.alloc(d.base + d.data.size(), core_);
                    std::memcpy(a.ptr + d.base, d.data.data(), d.data.size());
                    glVertexArrayVertexBuffer(vao_, b, ring_.buffer(), a.offset, d.stride);
                } else if (d.base) {
                    glNamedBufferData(stream_buffers_[b], d.base + d.data.size(), nullptr,
                                      GL_STREAM_DRAW);
                    glNamedBufferSubData(stream_buffers_[b], d.base, d.data.size(),
                                         d.data.data());
                    glVertexArrayVertexBuffer(vao_, b, stream_buffers_[b], 0, d.stride);
                } else {
                    glNamedBufferData(stream_buffers_[b], d.data.size(), d.data.data(),
                                      GL_STREAM_DRAW);
                    glVertexArrayVertexBuffer(vao_, b, stream_buffers_[b], 0, d.stride);
                }
                glVertexArrayBindingDivisor(vao_, b, d.divisor);
            }
            if (!used || binding_of[stream] < 0) {
                glDisableVertexArrayAttrib(vao_, i);
                glVertexAttrib4f(i, 0.0f, 0.0f, 0.0f, 0.0f);
                continue;
            }
            const uint32_t offset = (format >> 7) & 0x3fff;
            if (f->integer) {
                glVertexArrayAttribIFormat(vao_, i, f->size, f->type, offset);
            } else {
                glVertexArrayAttribFormat(vao_, i, f->size, f->type, f->normalized, offset);
            }
            glVertexArrayAttribBinding(vao_, i, binding_of[stream]);
            glEnableVertexArrayAttrib(vao_, i);
        }
    }

    /* What a program wrote to a buffer that the buffer cache keeps can be used as anything. */
    static constexpr GLbitfield kBufferBarriers =
        GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT |
        GL_VERTEX_ATTRIB_ARRAY_BARRIER_BIT | GL_ELEMENT_ARRAY_BARRIER_BIT;
    std::unordered_map<uint64_t, GLuint> kept_buffers_;
    GLuint read_buffer_ = 0;
    size_t read_size_ = 0;

    struct CachedTexture {
        GLuint texture = 0;
        uint64_t seq = 0;
    };

    struct Target {
        uint64_t serial = 0; /* of @texture, never reused */
        GLuint texture = 0;
        uint32_t format = 0;
        uint32_t width = 0;
        uint32_t height = 0;
    };

    Core &core_;
    DiskCache *disk_ = nullptr;
    Detiler detiler_;
    ImageStore images_;
    GLint max_texture_units_ = 0, max_image_units_ = 0;
    /* For start_copy(), in system memory. */
    GLuint copy_ = 0;
    const uint8_t *copy_map_ = nullptr;
    size_t copy_capacity_ = 0;
    GLsync copy_fence_ = nullptr;
    std::unique_ptr<RenderDoc> renderdoc_;
    GLint max_attribs_ = 16;
    GLint max_bindings_ = 16;
    FILE *log_file_ = nullptr;
    uint32_t log_draws_ = 0, log_poll_ = 0;
    GLuint vao_ = 0;
    GLuint fbo_ = 0;
    GLuint clear_fbo_ = 0;
    /* What fbo_ has attached (target serials), and its status, 0 if not checked. */
    uint64_t attached_[kNumRenderTargets] = {};
    GLenum fbo_status_ = 0;
    uint64_t target_serial_ = 0;
    std::array<uint32_t, kStateWords> state_{};
    bool state_valid_ = false; /* the GL state is that of state_ */
    bool errors_unchecked_ = false;
    GLuint index_buffer_ = 0;
    GLuint stream_buffers_[kNumVertexStreams] = {};
    struct UboSlot {
        std::vector<uint8_t> data;
        uint64_t pos = 0;
        size_t offset = 0;
    };
    UploadRing ring_;
    bool use_ring_ = false; /* for the draw being set up */
    std::vector<UboSlot> ubo_slots_;
    std::unordered_map<uint64_t, Target> targets_;
    std::vector<GLuint> ubos_;
    std::vector<GLuint> ssbos_;
    std::unordered_map<uint64_t, GLuint> programs_;
    mutable std::mutex texture_mutex_; /* textures_ and pins_ against has_texture() */
    mutable std::unordered_map<uint64_t, uint32_t> pins_;
    std::unordered_map<uint64_t, CachedTexture> textures_;
    std::unordered_map<uint64_t, GLuint> samplers_;
};

} // namespace

std::unique_ptr<Renderer> make_renderer(Core &core)
{
    return std::make_unique<GlRenderer>(core);
}

} // namespace tegra_gpu::gl
