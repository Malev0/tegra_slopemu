/*
 * Tegra X1 GM20B GPU core: block linear and pitch surfaces converted on
 * the host GPU.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include <epoxy/gl.h>

#include "../surface.h"

namespace tegra_gpu {
class Core;
}

namespace tegra_gpu::gl {

/*
 * Maxwell's block linear layout is not the host GPU's, so surfaces are
 * converted, by a compute shader, between their bytes in guest memory
 * ("raw") and tightly packed rows of pixels or blocks ("linear") in a
 * buffer that texture uploads and downloads use as pixel buffer.
 */
class Detiler {
public:
    explicit Detiler(Core &core);
    ~Detiler();
    Detiler(const Detiler &) = delete;
    Detiler &operator=(const Detiler &) = delete;

    /*
     * Convert @layers layers of @surface, each @layer_bytes of @raw, and
     * bind the result as GL_PIXEL_UNPACK_BUFFER. Returns its size.
     */
    size_t to_linear(const Surface &surface, uint32_t layers, const uint8_t *raw,
                     size_t layer_bytes);
    /* The buffer to download linear pixels into with GL_PIXEL_PACK_BUFFER. */
    GLuint linear_buffer(size_t size);
    /*
     * Convert what was downloaded into the linear buffer into @raw, the
     * bytes of @surface; bytes that are not part of a pixel keep their value.
     */
    void to_raw(const Surface &surface, std::vector<uint8_t> &raw);

    /* One level of an image, of one or all layers. */
    struct Level {
        uint32_t row = 0;    /* bytes of blocks per row */
        uint32_t rows = 0;
        uint32_t slices = 1; /* of depth if @is_3d, else layers */
        bool is_3d = false;
        uint32_t pitch = 0;  /* 0: block linear */
        uint32_t gobs_x = 0;
        uint32_t block_height = 0, block_depth = 0; /* log2 */
        bool turing_gobs = false;
        /* 32-bit pixels with their lowest byte last: rotate them left by 8 bits. */
        bool rotate = false;
        size_t raw_offset = 0, layer_stride = 0, raw_size = 0;
        size_t linear_offset = 0; /* a multiple of 4 */

        size_t linear_size() const { return size_t(row) * rows * slices; }
    };
    /*
     * Convert levels of the image in @raw; the linear buffer has @linear_size
     * bytes in all, and is left bound as GL_PIXEL_UNPACK_BUFFER.
     */
    void levels_to_linear(const std::vector<Level> &levels, const std::vector<uint8_t> &raw,
                          size_t linear_size);
    /*
     * Convert one level (of one layer) in the linear buffer to @raw. Bytes that
     * are not part of a pixel keep their value if @keep.
     */
    void level_to_raw(const Level &level, std::vector<uint8_t> &raw, bool keep);

private:
    void dispatch_level(const Level &level, uint32_t mode, size_t bytes);
    void dispatch(const Surface &surface, uint32_t mode, size_t bytes, size_t raw_size,
                  size_t layer_bytes);
    void read_buffer(GLuint buffer, uint8_t *out, size_t size);
    static void reserve(GLuint buffer, size_t &capacity, size_t size);

    GLuint program_ = 0;
    GLuint raw_ = 0;
    GLuint linear_ = 0;
    size_t raw_capacity_ = 0;
    size_t linear_capacity_ = 0;
    GLuint staging_ = 0; /* in system memory, for reads */
    const uint8_t *staging_map_ = nullptr;
    size_t staging_capacity_ = 0;
};

} // namespace tegra_gpu::gl
