/*
 * Tegra X1 GM20B GPU core: Maxwell shader translation to GLSL.
 *
 * Environment and pipeline setup follow yuzu's
 * video_core/shader_environment.cpp and renderer_opengl/gl_shader_cache.cpp
 * (Copyright 2021 yuzu Emulator Project, GPL-2.0-or-later).
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#include "shader.h"

#include <algorithm>
#include <cinttypes>
#include <cstring>
#include <exception>
#include <fstream>

#include "common/logging/log.h"
#include "core.h"
#include "memory.h"
#include "shader_recompiler/backend/glsl/emit_glsl.h"
#include "shader_recompiler/backend/msl/emit_msl.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/runtime_info.h"

namespace tegra_gpu {

namespace {

/* Word offsets of 3D engine registers. */
enum : uint32_t {
    kVertexAttribFormat0 = 0x458, /* 32 attributes */
    kSamplerBinding = 0x48d,
    kPostVtgSkipMask = 0x490, /* 8 words */
    kTexHeaderAddress = 0x55d,
    kTexHeaderLimit = 0x55f,
    kProgramRegion = 0x582,
    kViewportScaleOffsetEnabled = 0x64b,
    kPipeline0 = 0x800, /* 6 programs, 0x10 words each */
    kBindlessTextureSlot = 0x982,
};

/* Maxwell program slots; VertexA and VertexB share the host vertex stage. */
constexpr uint32_t kNumPrograms = 6;
constexpr uint32_t kProgramVertexA = 0;
constexpr uint32_t kProgramVertexB = 1;
constexpr uint32_t kProgramGeometry = 4;

constexpr size_t kSphWords = sizeof(Shader::ProgramHeader) / sizeof(uint64_t);

uint64_t reg64(const EngineRegs &regs, uint32_t hi)
{
    return (uint64_t(regs[hi]) << 32) | regs[hi + 1];
}

bool program_enabled(const EngineRegs &regs, uint32_t index)
{
    return index == kProgramVertexB || (regs[kPipeline0 + 0x10 * index] & 1);
}

/* Where program @index starts: base plus offset of its header. Ampere
 * (SET_PIPELINE_PROGRAM_ADDRESS_A/B, words 5 and 6 of the pipeline) gives an
 * absolute 40-bit address; earlier classes an offset in the program region. */
static void program_location(const EngineRegs &regs, uint32_t index, uint64_t &base,
                             uint32_t &start)
{
    const uint32_t a = regs[kPipeline0 + 0x10 * index + 5];
    const uint32_t b = regs[kPipeline0 + 0x10 * index + 6];

    if (a || b) {
        base = (uint64_t(a & 0xff) << 32) | b;
        start = 0;
    } else {
        base = reg64(regs, kProgramRegion);
        start = regs[kPipeline0 + 0x10 * index + 1];
    }
}

/* The program's words from its header up to and including its end marker. */
std::vector<uint64_t> read_program(GpuMemory &memory, uint64_t address)
{
    constexpr uint64_t kPageSize = 0x1000;
    constexpr size_t kMaxWords = 0x100000 / sizeof(uint64_t);
    constexpr uint64_t kSelfBranchA = 0xE2400FFFFF87000FULL;
    constexpr uint64_t kSelfBranchB = 0xE2400FFFFF07000FULL;

    /*
     * Up to a page boundary at a time: a program may end right before the
     * end of its mapping, and the next page need not be mapped.
     */
    std::vector<uint64_t> code;
    while (code.size() < kMaxWords) {
        const size_t old = code.size();
        const uint64_t at = address + old * sizeof(uint64_t);
        const uint64_t bytes = kPageSize - (at & (kPageSize - 1));
        code.resize(old + bytes / sizeof(uint64_t));
        if (!memory.read(at, &code[old], bytes)) {
            return {};
        }
        for (size_t i = std::max(old, kSphWords); i < code.size(); i++) {
            if (code[i] == kSelfBranchA || code[i] == kSelfBranchB) {
                code.resize(i + 1);
                return code;
            }
        }
    }
    return {};
}

/* Reads the texture header (TIC entry) that @handle selects. */
bool read_tic(GpuMemory &memory, const EngineRegs &regs, uint32_t handle, uint32_t tic[8])
{
    const bool via_header_index = regs[kSamplerBinding] & 1;
    const uint32_t index = via_header_index ? handle : handle & 0xfffff;
    if (index > regs[kTexHeaderLimit]) {
        return false;
    }
    return memory.read(reg64(regs, kTexHeaderAddress) + index * 32ull, tic, 32);
}

Shader::TextureType texture_type(const uint32_t tic[8])
{
    using Shader::TextureType;
    const bool normalized = tic[5] >> 31;
    switch ((tic[4] >> 23) & 0xf) {
    case 0: return TextureType::Color1D;
    case 1: /* 2D */
    case 7: /* 2D, no mipmaps */
        return normalized ? TextureType::Color2D : TextureType::Color2DRect;
    case 2: return TextureType::Color3D;
    case 3: return TextureType::ColorCube;
    case 4: return TextureType::ColorArray1D;
    case 5: return TextureType::ColorArray2D;
    case 6: return TextureType::Buffer;
    case 8: return TextureType::ColorArrayCube;
    default: return TextureType::Color2D;
    }
}

uint64_t cbuf_key(uint32_t stage, uint32_t index, uint32_t offset)
{
    return (uint64_t(stage) << 40) | (uint64_t(index) << 32) | offset;
}

bool read_cbuf(GpuMemory &memory, const ConstBufferBindings &cbufs, uint32_t stage,
               uint32_t index, uint32_t offset, uint32_t &value)
{
    value = 0;
    if (index >= kNumConstBuffers) {
        return false;
    }
    const ConstBufferBinding &b = cbufs[stage][index];
    return offset >= b.size || memory.read32(b.address + offset, value);
}

class Environment final : public Shader::Environment {
public:
    Environment(GpuMemory &memory, const EngineRegs &regs, const ConstBufferBindings &cbufs,
                uint32_t program, const std::vector<uint64_t> &code, uint64_t base,
                uint32_t start, std::vector<std::pair<uint32_t, uint32_t>> &texture_types,
                std::vector<std::pair<uint64_t, uint32_t>> &cbuf_values)
        : memory_(memory), regs_(regs), cbufs_(cbufs), code_(code),
          program_base_(base), texture_types_(texture_types),
          cbuf_values_(cbuf_values)
    {
        static constexpr Shader::Stage kStages[kNumPrograms] = {
            Shader::Stage::VertexA,           Shader::Stage::VertexB,
            Shader::Stage::TessellationControl, Shader::Stage::TessellationEval,
            Shader::Stage::Geometry,          Shader::Stage::Fragment,
        };
        std::memcpy(&sph, code.data(), sizeof(sph));
        stage = kStages[program];
        cbuf_stage_ = program == kProgramVertexA ? 0 : program - 1;
        start_address = start;
        for (uint32_t i = 0; i < gp_passthrough_mask.size(); i++) {
            gp_passthrough_mask[i] = regs[kPostVtgSkipMask + i];
        }
        local_memory_size_ = uint32_t(sph.LocalMemorySize()) +
                             sph.common3.shader_local_memory_crs_size;
        texture_bound_ = regs[kBindlessTextureSlot];
        is_proprietary_driver = texture_bound_ == 2;
    }

    u64 ReadInstruction(u32 address) override
    {
        const uint64_t index = (uint64_t(address) - start_address) / sizeof(uint64_t);
        if (address >= start_address && index < code_.size()) {
            return code_[index];
        }
        uint64_t inst = 0;
        memory_.read(program_base_ + address, &inst, sizeof(inst));
        return inst;
    }

    u32 ReadCbufValue(u32 cbuf_index, u32 cbuf_offset) override
    {
        uint32_t value;
        read_cbuf(memory_, cbufs_, cbuf_stage_, cbuf_index, cbuf_offset, value);
        cbuf_values_.emplace_back(cbuf_key(cbuf_stage_, cbuf_index, cbuf_offset), value);
        return value;
    }

    Shader::TextureType ReadTextureType(u32 raw_handle) override
    {
        uint32_t tic[8] = {};
        read_tic(memory_, regs_, raw_handle, tic);
        const Shader::TextureType type = texture_type(tic);
        texture_types_.emplace_back(raw_handle, uint32_t(type));
        return type;
    }

    Shader::TexturePixelFormat ReadTexturePixelFormat(u32 raw_handle) override
    {
        /* Only used to fix up SNORM texel fetches from buffers. */
        uint32_t tic[8] = {};
        read_tic(memory_, regs_, raw_handle, tic);
        return ((tic[0] >> 7) & 7) == 1 ? Shader::TexturePixelFormat::A8B8G8R8_SNORM
                                        : Shader::TexturePixelFormat::A8B8G8R8_UNORM;
    }

    bool IsTexturePixelFormatInteger(u32 raw_handle) override
    {
        uint32_t tic[8] = {};
        read_tic(memory_, regs_, raw_handle, tic);
        const uint32_t r_type = (tic[0] >> 7) & 7;
        return r_type == 3 || r_type == 4; /* SINT, UINT */
    }

    u32 ReadViewportTransformState() override { return regs_[kViewportScaleOffsetEnabled]; }
    u32 TextureBoundBuffer() const override { return texture_bound_; }
    u32 LocalMemorySize() const override { return local_memory_size_; }
    u32 SharedMemorySize() const override { return 0; }
    std::array<u32, 3> WorkgroupSize() const override { return { 1, 1, 1 }; }
    bool HasHLEMacroState() const override { return false; }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override
    {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

private:
    GpuMemory &memory_;
    const EngineRegs &regs_;
    const ConstBufferBindings &cbufs_;
    const std::vector<uint64_t> &code_;
    uint64_t program_base_;
    uint32_t cbuf_stage_ = 0;
    uint32_t local_memory_size_ = 0;
    uint32_t texture_bound_ = 0;
    std::vector<std::pair<uint32_t, uint32_t>> &texture_types_;
    std::vector<std::pair<uint64_t, uint32_t>> &cbuf_values_;
};

Shader::AttributeType attribute_type(uint32_t format)
{
    switch ((format >> 27) & 7) {
    case 3: return Shader::AttributeType::SignedInt;
    case 4: return Shader::AttributeType::UnsignedInt;
    case 5: return Shader::AttributeType::UnsignedScaled;
    case 6: return Shader::AttributeType::SignedScaled;
    default: return Shader::AttributeType::Float;
    }
}

Shader::InputTopology input_topology(Topology topology)
{
    switch (topology) {
    case Topology::Points:
        return Shader::InputTopology::Points;
    case Topology::Lines:
    case Topology::LineLoop:
    case Topology::LineStrip:
        return Shader::InputTopology::Lines;
    case Topology::LinesAdjacency:
    case Topology::LineStripAdjacency:
        return Shader::InputTopology::LinesAdjacency;
    case Topology::TrianglesAdjacency:
    case Topology::TriangleStripAdjacency:
        return Shader::InputTopology::TrianglesAdjacency;
    default:
        return Shader::InputTopology::Triangles;
    }
}

Shader::RuntimeInfo runtime_info(const Shader::IR::Program &program,
                                 const Shader::IR::Program *previous, const EngineRegs &regs,
                                 Topology topology)
{
    Shader::RuntimeInfo info;
    if (previous) {
        info.previous_stage_stores = previous->info.stores;
        info.previous_stage_legacy_stores_mapping = previous->info.legacy_stores_mapping;
    } else {
        info.previous_stage_stores.mask.set();
    }
    if (program.stage == Shader::Stage::VertexB) {
        for (uint32_t i = 0; i < info.generic_input_types.size(); i++) {
            info.generic_input_types[i] = attribute_type(regs[kVertexAttribFormat0 + i]);
        }
    }
    info.input_topology = input_topology(topology);
    return info;
}

/* What the host OpenGL 4.6 core profile offers, as in yuzu's GL backend. */
const Shader::Profile &profile()
{
    static const Shader::Profile p = [] {
        Shader::Profile p{};
        p.support_int64 = true;
        p.support_vertex_instance_id = true;
        p.support_vote = true;
        p.support_derivative_control = true;
        p.support_native_ndc = true;
        p.support_gl_derivative_control = true;
        p.lower_left_origin_mode = true;
        p.need_declared_frag_colors = true;
        p.has_broken_spirv_clamp = true;
        p.has_broken_unsigned_image_offsets = true;
        p.has_broken_signed_operations = true;
        p.ignore_nan_fp_comparisons = true;
        p.gl_max_compute_smem_size = 0xc000;
        p.min_ssbo_alignment = 256;
        p.max_user_clip_distances = 8;
        return p;
    }();
    return p;
}

const Shader::HostTranslateInfo &host_info(bool msl)
{
    static const Shader::HostTranslateInfo h_gl = [] {
        Shader::HostTranslateInfo h{};
        h.support_float64 = true;
        h.support_int64 = true;
        h.min_ssbo_alignment = 256;
        return h;
    }();
    static const Shader::HostTranslateInfo h_msl = [] {
        Shader::HostTranslateInfo h{};
        h.support_float64 = false;
        h.support_int64 = true;
        h.min_ssbo_alignment = 256;
        return h;
    }();
    return msl ? h_msl : h_gl;
}

/* The recompiler logs through a plain function pointer. */
Core *log_core;

void recompiler_log(Common::Log::Class, Common::Log::Level level, const char *, unsigned int,
                    const char *function, const char *message)
{
    if (log_core && level >= Common::Log::Level::Warning) {
        log_core->log_once("gpu: shader: %s: %s", function, message);
    }
}

uint64_t fnv1a(uint64_t hash, const void *data, size_t len)
{
    const uint8_t *p = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < len; i++) {
        hash = (hash ^ p[i]) * 0x100000001b3ull;
    }
    return hash;
}

} // namespace

ShaderCache::ShaderCache(Core &core) : core_(core)
{
    log_core = &core;
    Common::Log::SetLogCallback(recompiler_log);
}

ShaderCache::~ShaderCache()
{
    if (log_core == &core_) {
        Common::Log::SetLogCallback(nullptr);
        log_core = nullptr;
    }
}

const GraphicsPipeline *ShaderCache::get(GpuMemory &memory, const EngineRegs &regs,
                                         const ConstBufferBindings &cbufs, Topology topology)
{
    std::vector<std::vector<uint64_t>> code;
    uint64_t key = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < kNumPrograms; i++) {
        if (!program_enabled(regs, i)) {
            code.emplace_back();
            continue;
        }
        uint64_t program_base;
        uint32_t program_start;
        program_location(regs, i, program_base, program_start);
        code.push_back(read_program(memory, program_base + program_start));
        if (code.back().empty()) {
            core_.log_once("gpu: shader: cannot read program %u at 0x%" PRIx64 "+0x%x", i,
                           program_base, program_start);
            return nullptr;
        }
        key = fnv1a(key, &i, sizeof(i));
        key = fnv1a(key, code.back().data(), code.back().size() * sizeof(uint64_t));
    }
    for (uint32_t i = 0; i < 32; i++) {
        const uint32_t type = uint32_t(attribute_type(regs[kVertexAttribFormat0 + i]));
        key = fnv1a(key, &type, sizeof(type));
    }
    const uint32_t extra[2] = {
        program_enabled(regs, kProgramGeometry) ? uint32_t(input_topology(topology)) : 0,
        regs[kViewportScaleOffsetEnabled],
    };
    key = fnv1a(key, extra, sizeof(extra));

    Entry &entry = cache_[key];
    if (entry.code != code) {
        entry.code = std::move(code);
        entry.variants.clear();
    }
    auto &variants = entry.variants;
    for (auto it = variants.begin(); it != variants.end(); ++it) {
        if (still_valid(it->deps, memory, regs, cbufs)) {
            std::rotate(variants.begin(), it, it + 1);
            return variants.front().pipeline.get();
        }
    }
    if (variants.size() == kMaxVariants) {
        variants.pop_back();
    }
    variants.emplace(variants.begin());
    translate(entry, variants.front(), memory, regs, cbufs, topology, key);
    return variants.front().pipeline.get();
}

bool ShaderCache::still_valid(const Dependencies &deps, GpuMemory &memory,
                              const EngineRegs &regs, const ConstBufferBindings &cbufs)
{
    for (const auto &[handle, type] : deps.texture_types) {
        uint32_t tic[8] = {};
        read_tic(memory, regs, handle, tic);
        if (uint32_t(texture_type(tic)) != type) {
            return false;
        }
    }
    for (const auto &[k, value] : deps.cbuf_values) {
        uint32_t now;
        read_cbuf(memory, cbufs, uint32_t(k >> 40), uint32_t(k >> 32) & 0xff, uint32_t(k), now);
        if (now != value) {
            return false;
        }
    }
    return true;
}

bool ShaderCache::translate(const Entry &entry, Variant &variant, GpuMemory &memory,
                            const EngineRegs &regs, const ConstBufferBindings &cbufs,
                            Topology topology, uint64_t key)
{
    variant.deps = {};
    variant.pipeline.reset();

    if (program_enabled(regs, kProgramVertexA)) {
        core_.log_once("gpu: shader: unimplemented: VertexA programs");
        return false;
    }

    auto pipeline = std::make_unique<GraphicsPipeline>();
    try {
        std::array<Shader::IR::Program, kNumPrograms> programs;
        for (uint32_t i = kProgramVertexB; i < kNumPrograms; i++) {
            if (entry.code[i].empty()) {
                continue;
            }
            uint64_t base;
            uint32_t start;
            program_location(regs, i, base, start);
            Environment env(memory, regs, cbufs, i, entry.code[i], base, start,
                            variant.deps.texture_types, variant.deps.cbuf_values);
            Shader::Maxwell::Flow::CFG cfg(env, flow_pool_,
                                           start + uint32_t(sizeof(Shader::ProgramHeader)));
            programs[i] = Shader::Maxwell::TranslateProgram(inst_pool_, block_pool_, env, cfg,
                                                            host_info(core_.uses_msl()));
            if (programs[i].info.requires_layer_emulation) {
                core_.log_once("gpu: shader: unimplemented: layer emulation");
            }
        }

        Shader::Backend::Bindings bindings;
        const Shader::IR::Program *previous = nullptr;
        for (uint32_t i = kProgramVertexB; i < kNumPrograms; i++) {
            if (entry.code[i].empty()) {
                continue;
            }
            Shader::IR::Program &program = programs[i];
            const uint32_t stage = i - 1;
            const Shader::RuntimeInfo info = runtime_info(program, previous, regs, topology);
            Shader::Maxwell::ConvertLegacyToGeneric(program, info);
            const bool next_is_gs = (i == kProgramVertexB && !entry.code[kProgramGeometry].empty());
            pipeline->glsl[stage] = core_.uses_msl()
                ? Shader::Backend::MSL::EmitMSL(profile(), info, program, bindings, next_is_gs)
                : Shader::Backend::GLSL::EmitGLSL(profile(), info, program, bindings);
            pipeline->info[stage] = program.info;
            pipeline->present[stage] = true;
            if (i == kProgramGeometry) {
                pipeline->gs_output_vertices = program.output_vertices;
                pipeline->gs_output_topology = program.output_topology;
            }
            previous = &program;
        }
    } catch (const std::exception &e) {
        core_.log_once("gpu: shader: translation of pipeline %016" PRIx64 " failed: %s", key,
                       e.what());
        pipeline.reset();
    }
    inst_pool_.ReleaseContents();
    block_pool_.ReleaseContents();
    flow_pool_.ReleaseContents();

    if (!pipeline) {
        return false;
    }
    pipeline->id = 0xcbf29ce484222325ull;
    for (uint32_t s = 0; s < kNumHostStages; s++) {
        pipeline->id = fnv1a(pipeline->id, &s, sizeof(s));
        pipeline->id = fnv1a(pipeline->id, pipeline->glsl[s].data(), pipeline->glsl[s].size());
    }
    core_.log_once("gpu: shader: translated pipeline %016" PRIx64, key);
    if (!dump_dir_.empty()) {
        dump(key, *pipeline);
    } else if (const char *env = std::getenv("TEGRA_GPU_SHADER_DUMP_DIR"); env && *env) {
        dump_dir_ = env;
        dump(key, *pipeline);
    }
    variant.pipeline = std::move(pipeline);
    return true;
}

void ShaderCache::dump(uint64_t key, const GraphicsPipeline &pipeline) const
{
    static const char *const kNames[kNumHostStages] = { "vert", "tesc", "tese", "geom", "frag" };
    for (uint32_t s = 0; s < kNumHostStages; s++) {
        if (!pipeline.present[s]) {
            continue;
        }
        char name[64];
        snprintf(name, sizeof(name), "/%016" PRIx64 ".%s", key, kNames[s]);
        std::ofstream(dump_dir_ + name) << pipeline.glsl[s];
    }
}

} // namespace tegra_gpu
