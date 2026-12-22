/*
 * Tegra X1 GM20B GPU core: the textures behind ImageCache, in OpenGL.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#pragma once

#include <array>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include <epoxy/gl.h>

#include "../images.h"
#include "detiler.h"

namespace tegra_gpu::gl {

struct GlFormat {
    GLenum internal;
    GLenum format;
    GLenum type;
};
GlFormat host_gl_format(HostFormat format);

class ImageStore {
public:
    ImageStore(Core &core, Detiler &detiler) : core_(core), detiler_(detiler) {}
    ~ImageStore();
    ImageStore(const ImageStore &) = delete;
    ImageStore &operator=(const ImageStore &) = delete;

    void create(uint64_t id, const ImageDesc &desc);
    void upload(uint64_t id, const ImageData &data);
    /* The bytes in memory of level @level of layer @layer. */
    bool read(uint64_t id, uint32_t level, uint32_t layer, std::vector<uint8_t> &raw);
    void drop(uint64_t id);
    void copy_part(const ImageCopy &copy);

    /* Have the first level of layer 0 written to the bound GL_PIXEL_PACK_BUFFER. */
    size_t copy_size(uint64_t id) const;
    bool copy(uint64_t id, size_t size);

    void bind_texture(const BoundTexture &texture);
    void bind_image(const BoundImage &image);

    /* Bind the framebuffer with these targets; false if there is none. */
    bool bind_targets(const std::array<ImageView, 8> &color, const ImageView &depth);
    /* Clear part of a target; changes scissor and mask state. */
    void clear(const ImageClear &clear);

private:
    struct View {
        ImageView view;
        bool storage;
        GLuint texture;
    };
    struct Image {
        ImageDesc desc;
        GLuint texture = 0;
        GLenum target = 0;
        std::vector<View> views;
    };
    struct Framebuffer {
        GLuint name = 0;
        bool complete = false;
        std::vector<uint64_t> images;
    };

    Image *find(uint64_t id);
    Detiler::Level level_layout(const ImageDesc &desc, uint32_t level) const;
    GLuint view(Image &image, const ImageView &view, bool storage);
    void attach(GLuint framebuffer, GLenum attachment, const ImageView &view);
    Framebuffer *framebuffer(const std::array<ImageView, 8> &color, const ImageView &depth);
    GLuint sampler(const uint32_t tsc[8], bool nearest, bool compare);

    Core &core_;
    Detiler &detiler_;
    std::unordered_map<uint64_t, Image> images_;
    std::unordered_map<uint64_t, Framebuffer> framebuffers_;
    std::unordered_map<uint64_t, GLuint> samplers_;
    /* Texture buffers, by unit. */
    struct Buffer {
        GLuint buffer = 0, texture = 0;
    };
    std::unordered_map<uint32_t, Buffer> buffers_;
};

} // namespace tegra_gpu::gl
