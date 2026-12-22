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
#include "texture.h"
#include "engine.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/shader_info.h"

namespace tegra_gpu {

class Core;
class DiskCache;
class GpuMemory;

/* Host stages: vertex, tessellation control/evaluation, geometry, fragment. */
constexpr uint32_t kNumHostStages = 5;

struct GraphicsPipeline : std::enable_shared_from_this<GraphicsPipeline> {
    uint64_t id = 0; /* a hash of the GLSL/MSL: equal ids, equal programs */
    std::array<bool, kNumHostStages> present{};
    std::array<std::string, kNumHostStages> glsl;
    std::array<Shader::Info, kNumHostStages> info;
    uint32_t gs_output_vertices = 0;
    Shader::OutputTopology gs_output_topology = Shader::OutputTopology::TriangleStrip;
};

/* A translated SM 8.x compute program. */
struct ComputePipeline : std::enable_shared_from_this<ComputePipeline> {
    uint64_t id = 0; /* a hash of the GLSL */
    std::string glsl;
    Shader::Info info;
    std::array<uint32_t, 3> workgroup{};
};

/* The constant buffers of a compute dispatch (QMD CONSTANT_BUFFER_*). */
using ComputeConstBuffers = std::array<ConstBufferBinding, kNumConstBuffers>;

/*
 * What a translation asked about a texture. The handle is noted as where it
 * is, not as its value: that changes from draw to draw, the answer rarely.
 */
struct TextureQuery {
    enum class Kind : uint32_t { Type, PixelFormat, Integer };
    std::array<uint64_t, 2> source; /* stage/index/offset of the handle's parts */
    std::array<uint32_t, 2> shift;  /* left, of each */
    Kind kind;
    uint32_t answer;
    bool operator==(const TextureQuery &) const = default;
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

    /*
     * The translated SM 8.x compute program at @program, nullptr if it cannot
     * be translated.
     */
    const ComputePipeline *get_compute(GpuMemory &memory, uint64_t program,
                                       const ComputeConstBuffers &cbufs,
                                       const TexturePools &pools,
                                       std::array<uint32_t, 3> workgroup,
                                       uint32_t shared_memory_size, uint32_t local_memory_size);

    /* Drop every translation. */
    void clear()
    {
        programs_.clear();
        cache_.clear();
        compute_cache_.clear();
    }

    /* Keep translations in @disk, which outlives this; nullptr for memory only. */
    void set_disk_cache(DiskCache *disk) { disk_ = disk; }

    /* Write the GLSL of new pipelines to files in @dir; empty disables. */
    void set_dump_dir(const std::string &dir) { dump_dir_ = dir; }
    const std::string &dump_dir() const { return dump_dir_; }

private:
    /* What a translation read besides the code, to validate cache hits. */
    struct Dependencies {
        std::vector<TextureQuery> textures;
        std::vector<std::pair<uint64_t, uint32_t>> cbuf_values;   /* stage/index/offset, value */
    };
    struct Variant {
        Dependencies deps;
        std::shared_ptr<GraphicsPipeline> pipeline; /* nullptr if translation failed; shared with queued draws */
    };
    using Code = std::shared_ptr<const std::vector<uint64_t>>;
    /* A program's code as last read, so that it is not hashed for every draw. */
    struct ProgramKey {
        uint64_t pdb, address;
        uint32_t header_bytes;
        bool sm80;
        bool operator==(const ProgramKey &) const = default;
    };
    struct ProgramKeyHash {
        size_t operator()(const ProgramKey &k) const
        {
            return size_t((k.address ^ (k.pdb << 7) ^ k.header_bytes ^ (uint64_t(k.sm80) << 62)) *
                          0x9e3779b97f4a7c15ull);
        }
    };
    struct Program {
        Code code;
        uint64_t hash = 0; /* of the code */
        /* write_seq of the code and where it was mapped, as of before it was read. */
        uint64_t seq = 0;
        std::vector<uint64_t> pages;
    };
    static constexpr size_t kMaxPrograms = 4096;

    /* The program at @address, see read_program(); nullptr code if it cannot be read. */
    Program find_program(GpuMemory &memory, uint64_t address, bool sm80, uint32_t header_bytes);

    /*
     * The same code translates differently depending on what it read, e.g.
     * the type of a texture: keep a translation per combination seen, most
     * recent first.
     */
    struct Entry {
        std::array<Code, 6> code; /* per program, null if disabled */
        std::vector<Variant> variants;
    };
    static constexpr size_t kMaxVariants = 32;

    bool translate(const Entry &entry, Variant &variant, GpuMemory &memory,
                   const EngineRegs &regs, const ConstBufferBindings &cbufs, Topology topology,
                   uint64_t key);
    /* Fill @variant from the disk cache, if it has one that still applies. */
    bool load(Variant &variant, const std::vector<uint8_t> &disk_key, GpuMemory &memory,
              const EngineRegs &regs, const ConstBufferBindings &cbufs);
    /* nullptr while shaders are dumped, so that the dump is complete. */
    DiskCache *disk() { return effective_dump_dir().empty() ? disk_ : nullptr; }
    bool still_valid(const Dependencies &deps, GpuMemory &memory, const EngineRegs &regs,
                     const ConstBufferBindings &cbufs);
    void dump(uint64_t key, const GraphicsPipeline &pipeline) const;
    /* Raw SM 8.x code of program @program, for offline inspection. */
    void dump_code(uint64_t key, uint32_t program, const std::vector<uint64_t> &code);
    const std::string &effective_dump_dir();

    Core &core_;
    DiskCache *disk_ = nullptr;
    std::string dump_dir_;
    std::unordered_map<ProgramKey, Program, ProgramKeyHash> programs_;
    std::vector<uint64_t> scratch_code_, scratch_pages_;
    std::unordered_map<uint64_t, Entry> cache_;
    struct ComputeEntry {
        Code code;
        std::vector<TextureQuery> textures;
        std::vector<std::pair<uint64_t, uint32_t>> cbuf_values; /* index/offset, value */
        std::shared_ptr<ComputePipeline> pipeline; /* nullptr if translation failed; shared with queued dispatches */
        bool translated = false;
    };
    std::unordered_map<uint64_t, ComputeEntry> compute_cache_;
    Shader::ObjectPool<Shader::IR::Inst> inst_pool_;
    Shader::ObjectPool<Shader::IR::Block> block_pool_;
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool_;
};

} // namespace tegra_gpu
