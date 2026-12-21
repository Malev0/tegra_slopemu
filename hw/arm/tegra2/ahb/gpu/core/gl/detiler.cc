/*
 * Tegra X1 GM20B GPU core: block linear and pitch surfaces converted on
 * the host GPU.
 *
 * Block linear layout as in yuzu's video_core/textures/decoders.cpp
 * (Copyright 2018 yuzu Emulator Project, GPL-2.0-or-later).
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#include "detiler.h"

#include <algorithm>
#include <cstring>

#include "../core.h"

namespace tegra_gpu::gl {

namespace {

constexpr uint32_t kLocalSize = 64;
constexpr uint32_t kMaxGroupsX = 32768;

enum : uint32_t {
    kToLinear = 0,
    kToRaw = 1,
};

/*
 * One invocation per 32-bit word of the output, byte by byte, so that any
 * bytes per pixel, row length and layer size work. A GOB is 64 bytes by
 * 8 rows; within it, byte x of row y is at
 *   Maxwell: x[3:0] | y[0] << 4 | x[4] << 5 | y[2:1] << 6 | x[5] << 8.
 *   Turing:  x[3:0] | y[1:0] << 4 | x[4] << 6 | y[2] << 7 | x[5] << 8.
 */
const char kSource[] = R"(#version 430
layout(local_size_x = 64) in;
layout(std430, binding = 0) buffer Raw { uint raw[]; };
layout(std430, binding = 1) buffer Linear { uint lin[]; };
layout(location = 0) uniform uint mode;       /* 0: raw to linear, 1: linear to raw */
layout(location = 1) uniform uint row;        /* bytes of pixels per row */
layout(location = 2) uniform uint height;
layout(location = 3) uniform uint pitch;      /* 0: block linear */
layout(location = 4) uniform uint gobs_x;
layout(location = 5) uniform uint bh;         /* block height, log2 of GOBs */
layout(location = 6) uniform uint bytes;      /* output bytes */
layout(location = 7) uniform uint raw_size;
layout(location = 8) uniform uint layer_bytes; /* raw bytes per layer */
layout(location = 9) uniform uint turing_color;

uint raw_offset(uint x, uint y)
{
    if (pitch != 0u) {
        return y * pitch + x;
    }
    uint shift = 9u + bh;
    uint gob = (x & 15u) | ((x & 32u) << 3);
    if (turing_color != 0u) {
        gob |= ((y & 3u) << 4) | ((x & 16u) << 2) | ((y & 4u) << 5);
    } else {
        gob |= ((y & 1u) << 4) | ((x & 16u) << 1) | ((y & 6u) << 5);
    }
    return (y >> (3u + bh)) * (gobs_x << shift) + ((x >> 6) << shift) +
           (((y >> 3) & ((1u << bh) - 1u)) << 9) + gob;
}

void raw_position(uint off, out uint x, out uint y)
{
    if (pitch != 0u) {
        y = off / pitch;
        x = off % pitch;
        return;
    }
    uint shift = 9u + bh;
    uint block_size = gobs_x << shift;
    uint rem = off % block_size;
    uint in_block = rem & ((1u << shift) - 1u);
    uint gob = in_block & 511u;
    x = ((rem >> shift) << 6) | (gob & 15u) | ((gob >> 3) & 32u);
    y = ((off / block_size) << (3u + bh)) + ((in_block >> 9) << 3);
    if (turing_color != 0u) {
        x |= (gob >> 2) & 16u;
        y |= ((gob >> 4) & 3u) | ((gob >> 5) & 4u);
    } else {
        x |= (gob >> 1) & 16u;
        y |= ((gob >> 4) & 1u) | ((gob >> 5) & 6u);
    }
}

uint byte_at(uint index, bool from_raw)
{
    uint word = from_raw ? raw[index >> 2] : lin[index >> 2];
    return (word >> ((index & 3u) * 8u)) & 0xffu;
}

void main()
{
    uint w = (gl_WorkGroupID.y * gl_NumWorkGroups.x + gl_WorkGroupID.x) * 64u +
             gl_LocalInvocationID.x;
    if (w * 4u >= bytes) {
        return;
    }
    uint value = mode == 0u ? 0u : raw[w];
    for (uint k = 0u; k < 4u; k++) {
        uint i = w * 4u + k;
        if (i >= bytes) {
            break;
        }
        if (mode == 0u) {
            uint plane = row * height;
            uint r = i % plane;
            uint off = (i / plane) * layer_bytes + raw_offset(r % row, r / row);
            if (off < raw_size) {
                value |= byte_at(off, true) << (k * 8u);
            }
        } else {
            uint x, y;
            raw_position(i, x, y);
            if (x < row && y < height) {
                uint b = byte_at(y * row + x, false);
                value = (value & ~(0xffu << (k * 8u))) | (b << (k * 8u));
            }
        }
    }
    if (mode == 0u) {
        lin[w] = value;
    } else {
        raw[w] = value;
    }
}
)";

size_t round_up4(size_t size)
{
    return (size + 3) & ~size_t(3);
}

} // namespace

Detiler::Detiler(Core &core)
{
    const char *src = kSource;
    GLuint shader = glCreateShader(GL_COMPUTE_SHADER);
    glShaderSource(shader, 1, &src, nullptr);
    glCompileShader(shader);
    program_ = glCreateProgram();
    glAttachShader(program_, shader);
    glLinkProgram(program_);
    glDeleteShader(shader);
    GLint status;
    glGetProgramiv(program_, GL_LINK_STATUS, &status);
    if (!status) {
        char log[512] = "";
        glGetProgramInfoLog(program_, sizeof(log), nullptr, log);
        core.log("gpu: gl: detiler failed to build: %s", log);
    }
    glCreateBuffers(1, &raw_);
    glCreateBuffers(1, &linear_);
}

Detiler::~Detiler()
{
    glDeleteBuffers(1, &raw_);
    glDeleteBuffers(1, &linear_);
    glDeleteBuffers(1, &staging_);
    glDeleteProgram(program_);
}

void Detiler::reserve(GLuint buffer, size_t &capacity, size_t size)
{
    size = std::max<size_t>(round_up4(size), 4);
    if (size > capacity) {
        glNamedBufferData(buffer, size, nullptr, GL_DYNAMIC_COPY);
        capacity = size;
    }
}

void Detiler::dispatch(const Surface &s, uint32_t mode, size_t bytes, size_t raw_size,
                       size_t layer_bytes)
{
    const uint32_t row = s.width * s.bytes_per_pixel;
    /* Textures are converted in the middle of setting up a draw. */
    GLint previous = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &previous);
    glUseProgram(program_);
    glProgramUniform1ui(program_, 0, mode);
    glProgramUniform1ui(program_, 1, row);
    glProgramUniform1ui(program_, 2, s.height);
    glProgramUniform1ui(program_, 3, s.pitch_linear ? s.pitch : 0);
    glProgramUniform1ui(program_, 4, (row + 63) / 64);
    glProgramUniform1ui(program_, 5, s.block_height_log2);
    glProgramUniform1ui(program_, 6, bytes);
    glProgramUniform1ui(program_, 7, raw_size);
    glProgramUniform1ui(program_, 8, layer_bytes);
    glProgramUniform1ui(program_, 9, s.turing_color);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, raw_);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, linear_);

    const uint32_t groups = (round_up4(bytes) / 4 + kLocalSize - 1) / kLocalSize;
    const uint32_t groups_x = std::min(groups, kMaxGroupsX);
    glDispatchCompute(groups_x, (groups + groups_x - 1) / groups_x, 1);
    glUseProgram(previous);
}

size_t Detiler::to_linear(const Surface &s, uint32_t layers, const uint8_t *raw,
                          size_t layer_bytes)
{
    const size_t raw_size = layer_bytes * layers;
    const size_t bytes = size_t(s.width) * s.bytes_per_pixel * s.height * layers;
    reserve(raw_, raw_capacity_, raw_size);
    reserve(linear_, linear_capacity_, bytes);
    glNamedBufferSubData(raw_, 0, raw_size, raw);
    dispatch(s, kToLinear, bytes, raw_size, layer_bytes);
    glMemoryBarrier(GL_PIXEL_BUFFER_BARRIER_BIT);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, linear_);
    return bytes;
}

GLuint Detiler::linear_buffer(size_t size)
{
    reserve(linear_, linear_capacity_, size);
    return linear_;
}

void Detiler::to_raw(const Surface &s, std::vector<uint8_t> &raw)
{
    reserve(raw_, raw_capacity_, raw.size());
    if (!s.covers_all_bytes()) {
        /* Keep the bytes between the pixels. */
        glNamedBufferSubData(raw_, 0, raw.size(), raw.data());
    }
    glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    dispatch(s, kToRaw, raw.size(), raw.size(), raw.size());
    glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
    read_buffer(raw_, raw.data(), raw.size());
}

/*
 * Reading a buffer in video memory with the CPU is slow, so have the GPU copy
 * it to a mapped one in system memory first.
 */
void Detiler::read_buffer(GLuint buffer, uint8_t *out, size_t size)
{
    if (size > staging_capacity_) {
        const GLbitfield flags = GL_MAP_READ_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
        glDeleteBuffers(1, &staging_);
        glCreateBuffers(1, &staging_);
        glNamedBufferStorage(staging_, size, nullptr, flags | GL_CLIENT_STORAGE_BIT);
        staging_map_ = static_cast<const uint8_t *>(glMapNamedBufferRange(staging_, 0, size, flags));
        staging_capacity_ = staging_map_ ? size : 0;
    }
    if (!staging_map_) {
        glGetNamedBufferSubData(buffer, 0, size, out);
        return;
    }
    glCopyNamedBufferSubData(buffer, staging_, 0, 0, size);
    const GLsync fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000);
    glDeleteSync(fence);
    std::memcpy(out, staging_map_, size);
}

} // namespace tegra_gpu::gl
