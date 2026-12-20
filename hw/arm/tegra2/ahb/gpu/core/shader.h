/*
 * Tegra X1 GM20B GPU core: Maxwell shader translation to GLSL.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "draw.h"
#include "engine.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/shader_info.h"

namespace tegra_gpu {

class Core;
class GpuMemory;

/* Host stages: vertex, tessellation control/evaluation, geometry, fragment. */
constexpr uint32_t kNumHostStages = 5;

struct GraphicsPipeline {
    uint64_t id = 0; /* a hash of the GLSL/MSL: equal ids, equal programs */
    std::array<bool, kNumHostStages> present{};
    std::array<std::string, kNumHostStages> glsl;
    std::array<Shader::Info, kNumHostStages> info;
    uint32_t gs_output_vertices = 0;
    Shader::OutputTopology gs_output_topology = Shader::OutputTopology::TriangleStrip;
};

class ShaderCache {
public:
    explicit ShaderCache(Core &core);
    ~ShaderCache();

    /*
     * The translated programs that @regs (3D engine registers) enable,
     * nullptr if they cannot be translated.
     */
    const GraphicsPipeline *get(GpuMemory &memory, const EngineRegs &regs,
                                const ConstBufferBindings &cbufs, Topology topology);

    /* Drop every translation. */
    void clear() { cache_.clear(); }

    /* Write the GLSL of new pipelines to files in @dir; empty disables. */
    void set_dump_dir(const std::string &dir) { dump_dir_ = dir; }
    const std::string &dump_dir() const { return dump_dir_; }

private:
    /* What a translation read besides the code, to validate cache hits. */
    struct Dependencies {
        std::vector<std::pair<uint32_t, uint32_t>> texture_types; /* handle, type */
        std::vector<std::pair<uint64_t, uint32_t>> cbuf_values;   /* stage/index/offset, value */
    };
    struct Variant {
        Dependencies deps;
        std::unique_ptr<GraphicsPipeline> pipeline; /* nullptr if translation failed */
    };
    /*
     * The same code translates differently depending on what it read, e.g.
     * the texture handles in a constant buffer, which change from draw to
     * draw: keep a translation per combination seen, most recent first.
     */
    struct Entry {
        std::vector<std::vector<uint64_t>> code;
        std::vector<Variant> variants;
    };
    static constexpr size_t kMaxVariants = 32;

    bool translate(const Entry &entry, Variant &variant, GpuMemory &memory,
                   const EngineRegs &regs, const ConstBufferBindings &cbufs, Topology topology,
                   uint64_t key);
    bool still_valid(const Dependencies &deps, GpuMemory &memory, const EngineRegs &regs,
                     const ConstBufferBindings &cbufs);
    void dump(uint64_t key, const GraphicsPipeline &pipeline) const;

    Core &core_;
    std::string dump_dir_;
    std::unordered_map<uint64_t, Entry> cache_;
    Shader::ObjectPool<Shader::IR::Inst> inst_pool_;
    Shader::ObjectPool<Shader::IR::Block> block_pool_;
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool_;
};

} // namespace tegra_gpu
