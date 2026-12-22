/*
 * Tegra X1 GM20B GPU core: the textures behind ImageCache, in OpenGL.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#include "image_store.h"

#include <algorithm>
#include <cstring>

#include "../core.h"

#ifndef GL_TEXTURE_REDUCTION_MODE_ARB
#define GL_TEXTURE_REDUCTION_MODE_ARB 0x9366
#endif

namespace tegra_gpu::gl {

namespace {

using T = Shader::TextureType;

const void *buffer_offset(size_t offset)
{
    return reinterpret_cast<const void *>(offset);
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

GLenum view_target(T type)
{
    switch (type) {
    case T::Color1D: return GL_TEXTURE_1D;
    case T::ColorArray1D: return GL_TEXTURE_1D_ARRAY;
    case T::ColorArray2D: return GL_TEXTURE_2D_ARRAY;
    case T::Color3D: return GL_TEXTURE_3D;
    case T::ColorCube: return GL_TEXTURE_CUBE_MAP;
    case T::ColorArrayCube: return GL_TEXTURE_CUBE_MAP_ARRAY;
    default: return GL_TEXTURE_2D;
    }
}

GLenum without_srgb(GLenum internal)
{
    return internal == GL_SRGB8_ALPHA8 ? GL_RGBA8 : internal;
}

GLenum depth_attachment(HostFormat f)
{
    switch (f) {
    case HostFormat::D24S8: case HostFormat::S8D24: case HostFormat::D32FS8:
        return GL_DEPTH_STENCIL_ATTACHMENT;
    case HostFormat::S8:
        return GL_STENCIL_ATTACHMENT;
    default:
        return GL_DEPTH_ATTACHMENT;
    }
}

} // namespace

GlFormat host_gl_format(HostFormat f)
{
    using H = HostFormat;
    switch (f) {
    case H::RGBA8: return { GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE };
    case H::RGBA8_SRGB: return { GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE };
    case H::RGBA8_SNORM: return { GL_RGBA8_SNORM, GL_RGBA, GL_BYTE };
    case H::RGBA8UI: return { GL_RGBA8UI, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE };
    case H::RGBA8I: return { GL_RGBA8I, GL_RGBA_INTEGER, GL_BYTE };
    case H::BGRA8: return { GL_RGBA8, GL_BGRA, GL_UNSIGNED_BYTE };
    case H::BGRA8_SRGB: return { GL_SRGB8_ALPHA8, GL_BGRA, GL_UNSIGNED_BYTE };
    case H::B5G6R5: return { GL_RGB565, GL_RGB, GL_UNSIGNED_SHORT_5_6_5_REV };
    case H::R5G6B5: return { GL_RGB565, GL_RGB, GL_UNSIGNED_SHORT_5_6_5 };
    case H::A1B5G5R5: return { GL_RGB5_A1, GL_RGBA, GL_UNSIGNED_SHORT_1_5_5_5_REV };
    case H::A1R5G5B5: return { GL_RGB5_A1, GL_BGRA, GL_UNSIGNED_SHORT_1_5_5_5_REV };
    case H::A5B5G5R1: return { GL_RGB5_A1, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1 };
    case H::A4B4G4R4: return { GL_RGBA4, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4_REV };
    case H::RGB10A2: return { GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV };
    case H::BGR10A2: return { GL_RGB10_A2, GL_BGRA, GL_UNSIGNED_INT_2_10_10_10_REV };
    case H::RGB10A2UI: return { GL_RGB10_A2UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT_2_10_10_10_REV };
    case H::R8: return { GL_R8, GL_RED, GL_UNSIGNED_BYTE };
    case H::R8_SNORM: return { GL_R8_SNORM, GL_RED, GL_BYTE };
    case H::R8UI: return { GL_R8UI, GL_RED_INTEGER, GL_UNSIGNED_BYTE };
    case H::R8I: return { GL_R8I, GL_RED_INTEGER, GL_BYTE };
    case H::RG8: return { GL_RG8, GL_RG, GL_UNSIGNED_BYTE };
    case H::RG8_SNORM: return { GL_RG8_SNORM, GL_RG, GL_BYTE };
    case H::RG8UI: return { GL_RG8UI, GL_RG_INTEGER, GL_UNSIGNED_BYTE };
    case H::RG8I: return { GL_RG8I, GL_RG_INTEGER, GL_BYTE };
    case H::R16F: return { GL_R16F, GL_RED, GL_HALF_FLOAT };
    case H::R16: return { GL_R16, GL_RED, GL_UNSIGNED_SHORT };
    case H::R16_SNORM: return { GL_R16_SNORM, GL_RED, GL_SHORT };
    case H::R16UI: return { GL_R16UI, GL_RED_INTEGER, GL_UNSIGNED_SHORT };
    case H::R16I: return { GL_R16I, GL_RED_INTEGER, GL_SHORT };
    case H::RG16F: return { GL_RG16F, GL_RG, GL_HALF_FLOAT };
    case H::RG16: return { GL_RG16, GL_RG, GL_UNSIGNED_SHORT };
    case H::RG16_SNORM: return { GL_RG16_SNORM, GL_RG, GL_SHORT };
    case H::RG16UI: return { GL_RG16UI, GL_RG_INTEGER, GL_UNSIGNED_SHORT };
    case H::RG16I: return { GL_RG16I, GL_RG_INTEGER, GL_SHORT };
    case H::RGBA16F: return { GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT };
    case H::RGBA16: return { GL_RGBA16, GL_RGBA, GL_UNSIGNED_SHORT };
    case H::RGBA16_SNORM: return { GL_RGBA16_SNORM, GL_RGBA, GL_SHORT };
    case H::RGBA16UI: return { GL_RGBA16UI, GL_RGBA_INTEGER, GL_UNSIGNED_SHORT };
    case H::RGBA16I: return { GL_RGBA16I, GL_RGBA_INTEGER, GL_SHORT };
    case H::R11G11B10F: return { GL_R11F_G11F_B10F, GL_RGB, GL_UNSIGNED_INT_10F_11F_11F_REV };
    case H::RGB9E5: return { GL_RGB9_E5, GL_RGB, GL_UNSIGNED_INT_5_9_9_9_REV };
    case H::R32F: return { GL_R32F, GL_RED, GL_FLOAT };
    case H::R32UI: return { GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT };
    case H::R32I: return { GL_R32I, GL_RED_INTEGER, GL_INT };
    case H::RG32F: return { GL_RG32F, GL_RG, GL_FLOAT };
    case H::RG32UI: return { GL_RG32UI, GL_RG_INTEGER, GL_UNSIGNED_INT };
    case H::RG32I: return { GL_RG32I, GL_RG_INTEGER, GL_INT };
    case H::RGBA32F: return { GL_RGBA32F, GL_RGBA, GL_FLOAT };
    case H::RGBA32UI: return { GL_RGBA32UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT };
    case H::RGBA32I: return { GL_RGBA32I, GL_RGBA_INTEGER, GL_INT };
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
    case H::BC6H_SF16: return { GL_COMPRESSED_RGB_BPTC_SIGNED_FLOAT, 0, 0 };
    case H::BC7: return { GL_COMPRESSED_RGBA_BPTC_UNORM, 0, 0 };
    case H::BC7_SRGB: return { GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM, 0, 0 };
    case H::D16: return { GL_DEPTH_COMPONENT16, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT };
    case H::D24S8:
    case H::S8D24: return { GL_DEPTH24_STENCIL8, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8 };
    case H::D32F: return { GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, GL_FLOAT };
    case H::D32FS8:
        return { GL_DEPTH32F_STENCIL8, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV };
    case H::S8: return { GL_STENCIL_INDEX8, GL_STENCIL_INDEX, GL_UNSIGNED_BYTE };
    }
    return { GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE };
}

ImageStore::~ImageStore()
{
    while (!images_.empty()) {
        drop(images_.begin()->first);
    }
    for (auto &[key, sampler] : samplers_) {
        glDeleteSamplers(1, &sampler);
    }
    for (auto &[unit, b] : buffers_) {
        glDeleteTextures(1, &b.texture);
        glDeleteBuffers(1, &b.buffer);
    }
}

ImageStore::Image *ImageStore::find(uint64_t id)
{
    auto it = images_.find(id);
    return it != images_.end() ? &it->second : nullptr;
}

void ImageStore::create(uint64_t id, const ImageDesc &d)
{
    Image &image = images_[id];
    image.desc = d;
    const GLenum internal = host_gl_format(d.format).internal;
    if (d.is_3d) {
        image.target = GL_TEXTURE_3D;
        glCreateTextures(image.target, 1, &image.texture);
        glTextureStorage3D(image.texture, d.levels, internal, d.width, d.height, d.depth);
    } else if (d.is_1d) {
        image.target = GL_TEXTURE_1D_ARRAY;
        glCreateTextures(image.target, 1, &image.texture);
        glTextureStorage2D(image.texture, d.levels, internal, d.width, d.layers);
    } else {
        image.target = GL_TEXTURE_2D_ARRAY;
        glCreateTextures(image.target, 1, &image.texture);
        glTextureStorage3D(image.texture, d.levels, internal, d.width, d.height, d.layers);
    }
}

Detiler::Level ImageStore::level_layout(const ImageDesc &d, uint32_t level) const
{
    const ImageLevel &lv = d.level[level];
    Detiler::Level l;
    l.row = lv.blocks_x * d.block_bytes;
    l.rows = lv.blocks_y;
    l.is_3d = d.is_3d;
    l.slices = d.is_3d ? lv.depth : d.layers;
    l.pitch = d.pitch_linear ? d.pitch : 0;
    l.gobs_x = lv.gobs_x;
    l.block_height = lv.block_height;
    l.block_depth = lv.block_depth;
    l.turing_gobs = d.turing_gobs;
    l.rotate = d.format == HostFormat::S8D24;
    l.raw_offset = lv.offset;
    l.layer_stride = d.layer_stride;
    l.raw_size = d.size;
    return l;
}

void ImageStore::upload(uint64_t id, const ImageData &data)
{
    Image *image = find(id);
    if (!image) {
        return;
    }
    const ImageDesc &d = image->desc;
    const GlFormat f = host_gl_format(d.format);
    std::vector<size_t> offsets(d.levels), sizes(d.levels);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (data.linear) {
        size_t at = 0;
        for (uint32_t l = 0; l < d.levels; l++) {
            offsets[l] = at;
            sizes[l] = size_t(d.level[l].width) * d.level[l].height * 4 * d.layers;
            at += sizes[l];
        }
    } else {
        std::vector<Detiler::Level> levels(d.levels);
        size_t total = 0;
        for (uint32_t l = 0; l < d.levels; l++) {
            levels[l] = level_layout(d, l);
            levels[l].linear_offset = offsets[l] = total;
            sizes[l] = levels[l].linear_size();
            total += (sizes[l] + 15) & ~size_t(15);
        }
        detiler_.levels_to_linear(levels, data.bytes, total);
    }
    for (uint32_t l = 0; l < d.levels; l++) {
        const ImageLevel &lv = d.level[l];
        const void *p = data.linear ? data.bytes.data() + offsets[l] : buffer_offset(offsets[l]);
        const GLsizei planes = d.is_3d ? lv.depth : d.layers;
        if (d.is_1d) {
            if (f.format) {
                glTextureSubImage2D(image->texture, l, 0, 0, lv.width, d.layers, f.format, f.type, p);
            }
        } else if (f.format) {
            glTextureSubImage3D(image->texture, l, 0, 0, 0, lv.width, lv.height, planes, f.format,
                                f.type, p);
        } else {
            glCompressedTextureSubImage3D(image->texture, l, 0, 0, 0, lv.width, lv.height, planes,
                                          f.internal, sizes[l], p);
        }
    }
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
}

bool ImageStore::read(uint64_t id, uint32_t level, uint32_t layer, std::vector<uint8_t> &raw)
{
    Image *image = find(id);
    if (!image || image->desc.astc) {
        return false;
    }
    const ImageDesc &d = image->desc;
    const ImageLevel &lv = d.level[level];
    const GlFormat f = host_gl_format(d.format);
    Detiler::Level l = level_layout(d, level);
    l.raw_offset = 0;
    l.raw_size = raw.size();
    l.slices = d.is_3d ? lv.depth : 1;
    const size_t size = l.linear_size();
    glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, detiler_.linear_buffer(size));
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    const GLint y = d.is_1d ? layer : 0, z = d.is_1d || d.is_3d ? 0 : layer;
    if (f.format) {
        glGetTextureSubImage(image->texture, level, 0, y, z, lv.width, lv.height, l.slices,
                             f.format, f.type, size, nullptr);
    } else {
        glGetCompressedTextureSubImage(image->texture, level, 0, y, z, lv.width, lv.height,
                                       l.slices, size, nullptr);
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    detiler_.level_to_raw(l, raw, true);
    return true;
}

void ImageStore::copy_part(const ImageCopy &c)
{
    const Image *from = find(c.from), *to = find(c.to);
    if (from && to) {
        glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
        glCopyImageSubData(from->texture, from->target, c.from_level, 0, 0, c.from_layer,
                           to->texture, to->target, c.to_level, 0, 0, c.to_layer, c.width,
                           c.height, c.depth);
    }
}

void ImageStore::drop(uint64_t id)
{
    auto it = images_.find(id);
    if (it == images_.end()) {
        return;
    }
    for (auto f = framebuffers_.begin(); f != framebuffers_.end();) {
        const auto &used = f->second.images;
        if (std::find(used.begin(), used.end(), id) != used.end()) {
            glDeleteFramebuffers(1, &f->second.name);
            f = framebuffers_.erase(f);
        } else {
            ++f;
        }
    }
    for (View &v : it->second.views) {
        glDeleteTextures(1, &v.texture);
    }
    glDeleteTextures(1, &it->second.texture);
    images_.erase(it);
}

size_t ImageStore::copy_size(uint64_t id) const
{
    auto it = images_.find(id);
    if (it == images_.end()) {
        return 0;
    }
    const ImageDesc &d = it->second.desc;
    return size_t(d.width) * d.height * d.block_bytes;
}

bool ImageStore::copy(uint64_t id, size_t size)
{
    Image *image = find(id);
    if (!image) {
        return false;
    }
    const ImageDesc &d = image->desc;
    const GlFormat f = host_gl_format(d.format);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glGetTextureSubImage(image->texture, 0, 0, 0, 0, d.width, d.height, 1, f.format, f.type, size,
                         nullptr);
    return true;
}

/* A texture that shows @v of @image, made once. */
GLuint ImageStore::view(Image &image, const ImageView &v, bool storage)
{
    for (const View &known : image.views) {
        if (known.storage == storage && known.view == v) {
            return known.texture;
        }
    }
    GLenum internal = host_gl_format(v.format).internal;
    if (storage) {
        internal = without_srgb(internal);
    }
    GLuint texture = 0;
    glGenTextures(1, &texture);
    glTextureView(texture, view_target(v.type), image.texture, internal, v.level, v.levels,
                  image.desc.is_3d ? 0 : v.layer, image.desc.is_3d ? 1 : v.layers);
    if (!storage) {
        const GLint swizzle[4] = { swizzle_source(v.swizzle[0]), swizzle_source(v.swizzle[1]),
                                   swizzle_source(v.swizzle[2]), swizzle_source(v.swizzle[3]) };
        glTextureParameteriv(texture, GL_TEXTURE_SWIZZLE_RGBA, swizzle);
        if (v.format == HostFormat::D24S8 || v.format == HostFormat::S8D24 ||
            v.format == HostFormat::D32FS8) {
            glTextureParameteri(texture, GL_DEPTH_STENCIL_TEXTURE_MODE,
                                v.stencil ? GL_STENCIL_INDEX : GL_DEPTH_COMPONENT);
        }
    }
    image.views.push_back({ v, storage, texture });
    return texture;
}

GLuint ImageStore::sampler(const uint32_t tsc[8], bool nearest, bool compare)
{
    uint64_t key = hash_bytes(tsc, 32, nearest * 2 + compare);
    GLuint &s = samplers_[key];
    if (s) {
        return s;
    }
    glCreateSamplers(1, &s);
    glSamplerParameteri(s, GL_TEXTURE_WRAP_S, wrap_mode(tsc[0] & 7));
    glSamplerParameteri(s, GL_TEXTURE_WRAP_T, wrap_mode((tsc[0] >> 3) & 7));
    glSamplerParameteri(s, GL_TEXTURE_WRAP_R, wrap_mode((tsc[0] >> 6) & 7));
    const bool mag = (tsc[1] & 3) == 2 && !nearest;
    const bool min = ((tsc[1] >> 4) & 3) == 2 && !nearest;
    const uint32_t mip = (tsc[1] >> 6) & 3; /* 1 none, 2 nearest, 3 linear */
    GLint min_filter = min ? GL_LINEAR : GL_NEAREST;
    if (mip == 2 || (mip == 3 && nearest)) {
        min_filter = min ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST;
    } else if (mip == 3) {
        min_filter = min ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR;
    }
    glSamplerParameteri(s, GL_TEXTURE_MAG_FILTER, mag ? GL_LINEAR : GL_NEAREST);
    glSamplerParameteri(s, GL_TEXTURE_MIN_FILTER, min_filter);
    glSamplerParameterf(s, GL_TEXTURE_MIN_LOD, (tsc[2] & 0xfff) / 256.0f);
    glSamplerParameterf(s, GL_TEXTURE_MAX_LOD, ((tsc[2] >> 12) & 0xfff) / 256.0f);
    const int32_t bias = int32_t(tsc[1] << 7) >> 19; /* bits 12-24, signed */
    glSamplerParameterf(s, GL_TEXTURE_LOD_BIAS, bias / 256.0f);
    if (!nearest) {
        glSamplerParameterf(s, GL_TEXTURE_MAX_ANISOTROPY,
                            float(1u << std::min((tsc[0] >> 20) & 7, 4u)));
    }
    if (compare) {
        glSamplerParameteri(s, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        glSamplerParameteri(s, GL_TEXTURE_COMPARE_FUNC, GL_NEVER + ((tsc[0] >> 10) & 7));
    }
    const uint32_t reduction = (tsc[1] >> 10) & 3;
    static const bool minmax = epoxy_has_gl_extension("GL_ARB_texture_filter_minmax") ||
                               epoxy_has_gl_extension("GL_EXT_texture_filter_minmax");
    if (reduction && minmax) {
        glSamplerParameteri(s, GL_TEXTURE_REDUCTION_MODE_ARB, reduction == 1 ? GL_MIN : GL_MAX);
    }
    float border[4];
    std::memcpy(border, &tsc[4], sizeof(border));
    glSamplerParameterfv(s, GL_TEXTURE_BORDER_COLOR, border);
    return s;
}

void ImageStore::bind_texture(const BoundTexture &t)
{
    if (t.is_buffer) {
        Buffer &b = buffers_[t.unit];
        if (!b.buffer) {
            glCreateBuffers(1, &b.buffer);
            glCreateTextures(GL_TEXTURE_BUFFER, 1, &b.texture);
        }
        static const uint32_t zero[4] = {};
        glNamedBufferData(b.buffer, t.buffer.empty() ? sizeof(zero) : t.buffer.size(),
                          t.buffer.empty() ? static_cast<const void *>(zero) : t.buffer.data(),
                          GL_STREAM_DRAW);
        glTextureBuffer(b.texture, host_gl_format(t.view.format).internal, b.buffer);
        glBindTextureUnit(t.unit, b.texture);
        glBindSampler(t.unit, 0);
        return;
    }
    Image *image = t.view.image ? find(t.view.image) : nullptr;
    if (!image) {
        glBindTextureUnit(t.unit, 0);
        glBindSampler(t.unit, 0);
        return;
    }
    glBindTextureUnit(t.unit, view(*image, t.view, false));
    const bool nearest = format_is_integer(t.view.format) || t.view.stencil;
    glBindSampler(t.unit, sampler(t.tsc, nearest,
                                  t.compare && format_is_depth(t.view.format) && !t.view.stencil));
}

void ImageStore::bind_image(const BoundImage &b)
{
    Image *image = b.view.image ? find(b.view.image) : nullptr;
    if (!image) {
        glBindImageTexture(b.unit, 0, 0, GL_FALSE, 0, GL_READ_ONLY, GL_RGBA8);
        return;
    }
    GLenum format = without_srgb(host_gl_format(b.view.format).internal);
    switch (b.format) {
    case Shader::ImageFormat::R8_UINT: format = GL_R8UI; break;
    case Shader::ImageFormat::R8_SINT: format = GL_R8I; break;
    case Shader::ImageFormat::R16_UINT: format = GL_R16UI; break;
    case Shader::ImageFormat::R16_SINT: format = GL_R16I; break;
    case Shader::ImageFormat::R32_UINT: format = GL_R32UI; break;
    case Shader::ImageFormat::R32G32_UINT: format = GL_RG32UI; break;
    case Shader::ImageFormat::R32G32B32A32_UINT: format = GL_RGBA32UI; break;
    default: break;
    }
    const bool layered = b.view.type != T::Color2D && b.view.type != T::Color1D;
    glBindImageTexture(b.unit, view(*image, b.view, true), 0, layered, 0,
                       !b.written ? GL_READ_ONLY : b.read ? GL_READ_WRITE : GL_WRITE_ONLY, format);
}

void ImageStore::attach(GLuint framebuffer, GLenum attachment, const ImageView &v)
{
    Image *image = find(v.image);
    if (!image) {
        return;
    }
    GLuint texture = image->texture;
    GLint level = v.level, layer = v.layer;
    if (host_gl_format(v.format).internal != host_gl_format(image->desc.format).internal ||
        (v.layers > 1 && !image->desc.is_3d &&
         (v.layer != 0 || v.layers != image->desc.layers))) {
        ImageView whole = v;
        whole.type = image->desc.is_3d ? T::Color3D : T::ColorArray2D;
        whole.levels = 1;
        texture = view(*image, whole, false);
        level = 0;
        layer = image->desc.is_3d ? v.layer : 0;
    }
    if (v.layers > 1) {
        glNamedFramebufferTexture(framebuffer, attachment, texture, level);
    } else {
        glNamedFramebufferTextureLayer(framebuffer, attachment, texture, level, layer);
    }
}

ImageStore::Framebuffer *ImageStore::framebuffer(const std::array<ImageView, 8> &color,
                                                 const ImageView &depth)
{
    uint64_t key = 0;
    bool any = false;
    const auto add = [&](const ImageView &v) {
        const uint64_t words[4] = { v.image, uint64_t(v.format) | uint64_t(v.level) << 32,
                                    v.layer | uint64_t(v.layers) << 32, 0 };
        key = hash_bytes(words, sizeof(words), key);
        any |= v.image != 0;
    };
    for (const ImageView &v : color) {
        add(v);
    }
    add(depth);
    if (!any) {
        return nullptr;
    }
    auto [it, added] = framebuffers_.try_emplace(key);
    Framebuffer &f = it->second;
    if (!added) {
        return f.complete ? &f : nullptr;
    }
    glCreateFramebuffers(1, &f.name);
    GLenum buffers[8];
    for (uint32_t i = 0; i < 8; i++) {
        buffers[i] = GL_NONE;
        if (color[i].image) {
            attach(f.name, GL_COLOR_ATTACHMENT0 + i, color[i]);
            buffers[i] = GL_COLOR_ATTACHMENT0 + i;
            f.images.push_back(color[i].image);
        }
    }
    glNamedFramebufferDrawBuffers(f.name, 8, buffers);
    if (depth.image) {
        attach(f.name, depth_attachment(depth.format), depth);
        f.images.push_back(depth.image);
    }
    const GLenum status = glCheckNamedFramebufferStatus(f.name, GL_FRAMEBUFFER);
    f.complete = status == GL_FRAMEBUFFER_COMPLETE;
    if (!f.complete) {
        core_.log_once("gpu: gl: framebuffer incomplete: 0x%x (color format %u, %u layers, "
                       "depth format %u, %u layers)",
                       status, uint32_t(color[0].format), color[0].layers, uint32_t(depth.format),
                       depth.layers);
        return nullptr;
    }
    return &f;
}

bool ImageStore::bind_targets(const std::array<ImageView, 8> &color, const ImageView &depth)
{
    const Framebuffer *f = framebuffer(color, depth);
    if (!f) {
        return false;
    }
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, f->name);
    return true;
}

void ImageStore::clear(const ImageClear &c)
{
    std::array<ImageView, 8> color{};
    ImageView depth;
    const bool is_depth = c.clear_depth || c.clear_stencil;
    (is_depth ? depth : color[0]) = c.view;
    const Framebuffer *f = framebuffer(color, depth);
    if (!f) {
        return;
    }
    glDisable(GL_RASTERIZER_DISCARD);
    glEnablei(GL_SCISSOR_TEST, 0);
    glScissorIndexed(0, c.x0, c.y0, c.x1 - c.x0, c.y1 - c.y0);
    if (is_depth) {
        glDepthMask(GL_TRUE);
        glStencilMask(c.stencil_mask);
        const GLint stencil = c.stencil;
        if (c.clear_depth && c.clear_stencil && depth_attachment(c.view.format) ==
                                                    GL_DEPTH_STENCIL_ATTACHMENT) {
            glClearNamedFramebufferfi(f->name, GL_DEPTH_STENCIL, 0, c.depth, stencil);
        } else {
            if (c.clear_depth) {
                glClearNamedFramebufferfv(f->name, GL_DEPTH, 0, &c.depth);
            }
            if (c.clear_stencil) {
                glClearNamedFramebufferiv(f->name, GL_STENCIL, 0, &stencil);
            }
        }
        return;
    }
    glColorMaski(0, c.color_mask & 1, (c.color_mask >> 1) & 1, (c.color_mask >> 2) & 1,
                 (c.color_mask >> 3) & 1);
    /* The 3D engine encodes sRGB clear colors whatever the framebuffer setting. */
    glEnable(GL_FRAMEBUFFER_SRGB);
    if (format_is_integer(c.view.format)) {
        const GLenum type = host_gl_format(c.view.format).type;
        if (type == GL_BYTE || type == GL_SHORT || type == GL_INT) {
            glClearNamedFramebufferiv(f->name, GL_COLOR, 0,
                                      reinterpret_cast<const GLint *>(c.raw));
        } else {
            glClearNamedFramebufferuiv(f->name, GL_COLOR, 0, c.raw);
        }
    } else {
        glClearNamedFramebufferfv(f->name, GL_COLOR, 0, c.color);
    }
}

} // namespace tegra_gpu::gl
