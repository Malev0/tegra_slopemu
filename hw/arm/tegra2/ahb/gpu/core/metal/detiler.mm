/*
 * Tegra X1 GM20B GPU core: Metal compute detiler for Tegra block-linear
 * and pitch-linear surfaces.
 *
 * Block linear layout as in yuzu's video_core/textures/decoders.cpp
 * (Copyright 2018 yuzu Emulator Project, GPL-2.0-or-later).
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#include "detiler.h"

#include <algorithm>

#include "../core.h"
#include "uma_buffer.h"

namespace tegra_gpu::metal {

namespace {

struct DetileParams {
    uint32_t mode;        /* 0: raw -> linear, 1: linear -> raw */
    uint32_t row;         /* bytes of pixels per row */
    uint32_t height;
    uint32_t pitch;       /* 0: block linear */
    uint32_t gobs_x;
    uint32_t bh;          /* block height, log2 of GOBs */
    uint32_t bytes;       /* output bytes */
    uint32_t raw_size;
    uint32_t layer_bytes; /* raw bytes per layer */
    uint32_t turing_color;
};

static NSString *const kDetilerMslSource = @R"(
#include <metal_stdlib>
using namespace metal;

struct DetileParams {
    uint mode;
    uint row;
    uint height;
    uint pitch;
    uint gobs_x;
    uint bh;
    uint bytes;
    uint raw_size;
    uint layer_bytes;
    uint turing_color;
};

static inline uint raw_offset(constant DetileParams& p, uint x, uint y) {
    if (p.pitch != 0u) {
        return y * p.pitch + x;
    }
    uint shift = 9u + p.bh;
    // Turing color swaps sector bits 5 and 6 relative to Maxwell.
    uint gob = (x & 15u) | ((x & 32u) << 3);
    if (p.turing_color) {
        gob |= ((y & 3u) << 4) | ((x & 16u) << 2) | ((y & 4u) << 5);
    } else {
        gob |= ((y & 1u) << 4) | ((x & 16u) << 1) | ((y & 6u) << 5);
    }
    return (y >> (3u + p.bh)) * (p.gobs_x << shift) + ((x >> 6) << shift) +
           (((y >> 3) & ((1u << p.bh) - 1u)) << 9) + gob;
}

static inline void raw_position(constant DetileParams& p, uint off, thread uint& x, thread uint& y) {
    if (p.pitch != 0u) {
        y = off / p.pitch;
        x = off % p.pitch;
        return;
    }
    uint shift = 9u + p.bh;
    uint block_size = p.gobs_x << shift;
    uint rem = off % block_size;
    uint in_block = rem & ((1u << shift) - 1u);
    uint gob = in_block & 511u;
    x = ((rem >> shift) << 6) | (gob & 15u) | ((gob >> 3) & 32u);
    y = ((off / block_size) << (3u + p.bh)) | ((in_block >> 9) << 3);
    if (p.turing_color) {
        x |= (gob >> 2) & 16u;
        y |= ((gob >> 4) & 3u) | ((gob >> 5) & 4u);
    } else {
        x |= (gob >> 1) & 16u;
        y |= ((gob >> 4) & 1u) | ((gob >> 5) & 6u);
    }
}

static inline uint byte_at(device const uint* buf, uint index) {
    return (buf[index >> 2] >> ((index & 3u) * 8u)) & 0xffu;
}

kernel void tegra_detile(
    device uint* raw [[buffer(0)]],
    device uint* lin [[buffer(1)]],
    constant DetileParams& p [[buffer(2)]],
    uint w [[thread_position_in_grid]])
{
    if (w * 4u >= p.bytes) {
        return;
    }
    uint value = p.mode == 0u ? 0u : raw[w];
    for (uint k = 0u; k < 4u; k++) {
        uint i = w * 4u + k;
        if (i >= p.bytes) {
            break;
        }
        if (p.mode == 0u) {
            uint plane = p.row * p.height;
            uint r = i % plane;
            uint off = (i / plane) * p.layer_bytes + raw_offset(p, r % p.row, r / p.row);
            if (off < p.raw_size) {
                value |= byte_at(raw, off) << (k * 8u);
            }
        } else {
            uint x, y;
            raw_position(p, i, x, y);
            if (x < p.row && y < p.height) {
                uint b = byte_at(lin, y * p.row + x);
                value = (value & ~(0xffu << (k * 8u))) | (b << (k * 8u));
            }
        }
    }
    if (p.mode == 0u) {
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

Detiler::Detiler(Core &core, id<MTLDevice> device, UmaBufferPool &pool)
    : device_([device retain]), pool_(pool)
{
    @autoreleasepool {
        NSError *err = nil;
        id<MTLLibrary> lib = [device_ newLibraryWithSource:kDetilerMslSource
                                                   options:nil
                                                     error:&err];
        if (!lib) {
            core.log("gpu: metal: detiler library failed: %s",
                     err ? [[err localizedDescription] UTF8String] : "unknown");
            return;
        }
        id<MTLFunction> fn = [lib newFunctionWithName:@"tegra_detile"];
        pipeline_ = [device_ newComputePipelineStateWithFunction:fn error:&err];
        [fn release];
        [lib release];
        if (!pipeline_) {
            core.log("gpu: metal: detiler pipeline failed: %s",
                     err ? [[err localizedDescription] UTF8String] : "unknown");
        }
    }
}

Detiler::~Detiler()
{
    [pipeline_ release];
    [device_ release];
}

void Detiler::dispatch(id<MTLCommandBuffer> cmd_buf, const Surface &s, uint32_t mode, size_t bytes,
                       size_t raw_size, size_t layer_bytes, id<MTLBuffer> raw_buf,
                       size_t raw_offset, id<MTLBuffer> lin_buf, size_t lin_offset)
{
    if (!pipeline_ || bytes == 0) {
        return;
    }
    const uint32_t row = s.width * s.bytes_per_pixel;
    DetileParams params{};
    params.mode = mode;
    params.turing_color = s.turing_color;
    params.row = row;
    params.height = s.height;
    params.pitch = s.pitch_linear ? s.pitch : 0;
    params.gobs_x = (row + 63) / 64;
    params.bh = s.block_height_log2;
    params.bytes = static_cast<uint32_t>(bytes);
    params.raw_size = static_cast<uint32_t>(raw_size);
    params.layer_bytes = static_cast<uint32_t>(layer_bytes);

    id<MTLComputeCommandEncoder> enc = [cmd_buf computeCommandEncoder];
    [enc setComputePipelineState:pipeline_];
    [enc setBuffer:raw_buf offset:raw_offset atIndex:0];
    [enc setBuffer:lin_buf offset:lin_offset atIndex:1];
    [enc setBytes:&params length:sizeof(params) atIndex:2];

    const NSUInteger words = round_up4(bytes) / 4;
    const NSUInteger tg = std::min<NSUInteger>(pipeline_.maxTotalThreadsPerThreadgroup, 256);
    [enc dispatchThreads:MTLSizeMake(words, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
    [enc endEncoding];
}

id<MTLBuffer> Detiler::upload_to_texture(id<MTLCommandBuffer> cmd_buf, const Surface &s,
                                         uint32_t layers, id<MTLBuffer> raw_buf, size_t raw_offset,
                                         size_t raw_size, size_t layer_bytes,
                                         id<MTLTexture> dst_texture, uint32_t bytes_per_row,
                                         uint32_t bytes_per_image)
{
    const size_t total_lin = size_t(bytes_per_image) * layers;
    id<MTLBuffer> lin_buf = pool_.acquire_shared(total_lin);
    dispatch(cmd_buf, s, 0, total_lin, raw_size, layer_bytes, raw_buf, raw_offset, lin_buf, 0);

    id<MTLBlitCommandEncoder> blit = [cmd_buf blitCommandEncoder];
    const NSUInteger w = [dst_texture width];
    const NSUInteger h = [dst_texture height];
    for (uint32_t layer = 0; layer < layers; layer++) {
        [blit copyFromBuffer:lin_buf
                sourceOffset:size_t(layer) * bytes_per_image
           sourceBytesPerRow:bytes_per_row
         sourceBytesPerImage:bytes_per_image
                  sourceSize:MTLSizeMake(w, h, 1)
                   toTexture:dst_texture
            destinationSlice:layer
            destinationLevel:0
           destinationOrigin:MTLOriginMake(0, 0, 0)];
    }
    [blit endEncoding];
    return lin_buf;
}

id<MTLBuffer> Detiler::read_from_texture(id<MTLCommandBuffer> cmd_buf, id<MTLTexture> src_texture,
                                         const Surface &s, id<MTLBuffer> dst_raw_buf,
                                         size_t dst_raw_offset, size_t raw_size,
                                         uint32_t bytes_per_row)
{
    const NSUInteger w = [src_texture width];
    const NSUInteger h = [src_texture height];
    const size_t lin_size = size_t(bytes_per_row) * h;
    id<MTLBuffer> lin_buf = pool_.acquire_shared(lin_size);

    id<MTLBlitCommandEncoder> blit = [cmd_buf blitCommandEncoder];
    [blit copyFromTexture:src_texture
              sourceSlice:0
              sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(w, h, 1)
                 toBuffer:lin_buf
        destinationOffset:0
   destinationBytesPerRow:bytes_per_row
 destinationBytesPerImage:lin_size];
    [blit endEncoding];

    dispatch(cmd_buf, s, 1, raw_size, raw_size, raw_size, dst_raw_buf, dst_raw_offset, lin_buf, 0);
    return lin_buf;
}

} // namespace tegra_gpu::metal
