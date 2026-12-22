/*
 * Tegra X1 GM20B GPU core: a 3D draw, as handed to the renderer.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#pragma once

#include <cstdint>
#include <vector>

namespace tegra_gpu {

enum class Topology : uint32_t {
    Points = 0x0,
    Lines = 0x1,
    LineLoop = 0x2,
    LineStrip = 0x3,
    Triangles = 0x4,
    TriangleStrip = 0x5,
    TriangleFan = 0x6,
    Quads = 0x7,
    QuadStrip = 0x8,
    Polygon = 0x9,
    LinesAdjacency = 0xa,
    LineStripAdjacency = 0xb,
    TrianglesAdjacency = 0xc,
    TriangleStripAdjacency = 0xd,
    Patches = 0xe,
};

/* Index buffer formats. */
enum : uint32_t {
    kIndexU8 = 0,
    kIndexU16 = 1,
    kIndexU32 = 2,
};

constexpr uint32_t kNumStages = 5;
/* All that BIND_GROUP can select. NVN uses the first 18, Mesa also the last one. */
constexpr uint32_t kNumConstBuffers = 32;

struct ConstBufferBinding {
    uint64_t address = 0;
    uint32_t size = 0;
    const uint32_t *root = nullptr; /* a root table in the GPU, in place of memory */
};
constexpr uint32_t kNumRootTables = 8;
constexpr uint32_t kRootTableBytes = 256;
constexpr uint32_t kFirstRootTableSlot = kNumConstBuffers - kNumRootTables;
using ConstBufferBindings = ConstBufferBinding[kNumStages][kNumConstBuffers];

struct DrawCall {
    Topology topology = Topology::Points;
    bool indexed = false;
    /* Vertices, or indices when indexed. */
    uint32_t first = 0;
    uint32_t count = 0;
    uint32_t instance_count = 1;
    uint32_t base_vertex = 0;
    uint32_t base_instance = 0;
    uint64_t index_address = 0;
    uint32_t index_format = kIndexU32;
    /* Indices pushed in the command stream, as 32-bit values. */
    std::vector<uint32_t> inline_indices;
};

} // namespace tegra_gpu
