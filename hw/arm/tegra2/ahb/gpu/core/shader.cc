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
#include "../../../include/t239_perf.h"
#include "core.h"
#include "disk_cache.h"
#include "memory.h"
#include "shader_store.h"
#include "snapshot.h"
#include "shader_recompiler/backend/glsl/emit_glsl.h"
#include "shader_recompiler/backend/msl/emit_msl.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/frontend/sm80/instruction.h"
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
/* SM 8.x graphics programs start with a 0x80-byte header; its first 0x50 bytes
 * are laid out like the Maxwell SPH. */
constexpr uint32_t kSm80HeaderBytes = 0x80;
/* Local memory to declare when an SM 8.x program's header or QMD gives none: the GLSL
 * backend only declares it for a nonzero size, and compilers drop it when unused. */
constexpr uint32_t kSm80DefaultLocalMemory = 0x800;

uint64_t reg64(const EngineRegs &regs, uint32_t hi)
{
    return (uint64_t(regs[hi]) << 32) | regs[hi + 1];
}

bool program_enabled(const EngineRegs &regs, uint32_t index)
{
    return index == kProgramVertexB || (regs[kPipeline0 + 0x10 * index] & 1);
}

/* Ampere program addresses (pipeline words 5 and 6) mean SM 8.x code. */
bool program_is_sm80(const EngineRegs &regs, uint32_t index)
{
    return regs[kPipeline0 + 0x10 * index + 5] || regs[kPipeline0 + 0x10 * index + 6];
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

/*
 * The SM 8.x (Ampere) program at @address, from its header (@header_bytes
 * long, 0 for compute) up to and including its end marker: a branch to
 * itself (BRA -0x10) after the last EXIT.
 */
std::vector<uint64_t> read_program_sm80(GpuMemory &memory, uint64_t address, size_t header_bytes)
{
    constexpr uint64_t kPageSize = 0x1000;
    constexpr size_t kMaxWords = 0x100000 / sizeof(uint64_t);

    std::vector<uint64_t> code;
    size_t next = header_bytes / sizeof(uint64_t);
    while (code.size() < kMaxWords) {
        const size_t old = code.size();
        const uint64_t at = address + old * sizeof(uint64_t);
        const uint64_t bytes = kPageSize - (at & (kPageSize - 1));
        code.resize(old + bytes / sizeof(uint64_t));
        if (!memory.read(at, &code[old], bytes)) {
            return {};
        }
        for (; next + 1 < code.size(); next += 2) {
            const Shader::Sm80::Inst inst{code[next], code[next + 1]};
            if (inst.Opcode() == 0x947 && inst.BranchOffset() == -16) {
                code.resize(next + 2);
                return code;
            }
        }
    }
    return {};
}

/*
 * The same for a program without the end marker, which Mesa's compiler (homebrew
 * with Vulkan) does not write: up to the first unconditional EXIT or branch
 * that no earlier branch jumps over.
 */
std::vector<uint64_t> read_unmarked_program_sm80(GpuMemory &memory, uint64_t address,
                                                 size_t header_bytes)
{
    constexpr uint64_t kPageSize = 0x1000;
    constexpr size_t kMaxWords = 0x100000 / sizeof(uint64_t);

    std::vector<uint64_t> code;
    size_t next = header_bytes / sizeof(uint64_t);
    int64_t furthest = 0; /* word that a branch or a join so far leads to */
    while (code.size() < kMaxWords) {
        const size_t old = code.size();
        const uint64_t at = address + old * sizeof(uint64_t);
        const uint64_t bytes = kPageSize - (at & (kPageSize - 1));
        code.resize(old + bytes / sizeof(uint64_t));
        if (!memory.read(at, &code[old], bytes)) {
            return {};
        }
        for (; next + 1 < code.size(); next += 2) {
            const Shader::Sm80::Inst inst{code[next], code[next + 1]};
            const int op = inst.AluOp();
            const bool branch = op == 0x147;

            if (branch || op == 0x145 /* BSSY */) {
                furthest = std::max(furthest, int64_t(next) + 2 + inst.BranchOffset() / 8);
            }
            const bool always = inst.Pred() == 7 && !inst.PredInv() &&
                                ((inst.hi >> (87 - 64)) & 0xf) == 7;
            if (((branch && inst.Opcode() == 0x947) || inst.Opcode() == 0x94d) && always &&
                furthest <= int64_t(next)) {
                code.resize(next + 2);
                return code;
            }
        }
    }
    return {};
}

/* The 3D engine's. */
TexturePools texture_pools(const EngineRegs &regs)
{
    TexturePools p;
    p.headers = reg64(regs, kTexHeaderAddress);
    p.header_limit = regs[kTexHeaderLimit];
    p.via_header = regs[kSamplerBinding] & 1;
    return p;
}

/* Reads the texture header (TIC entry) that @handle selects. */
bool read_tic(GpuMemory &memory, const TexturePools &pools, uint32_t handle, uint32_t tic[8])
{
    const uint32_t index = pools.via_header ? handle : handle & 0xfffff;
    return index <= pools.header_limit && memory.read(pools.headers + index * 32ull, tic, 32);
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
    if (b.root) {
        if (offset / 4 < kRootTableBytes / 4) {
            value = b.root[offset / 4];
        }
        return true;
    }
    return offset >= b.size || memory.read32(b.address + offset, value);
}

/* The texture handle at the places @query names. */
uint32_t read_handle(GpuMemory &memory, const ConstBufferBindings &cbufs,
                     const TextureQuery &query)
{
    uint32_t handle = 0;
    for (uint32_t i = 0; i < query.source.size(); i++) {
        const uint64_t k = query.source[i];
        uint32_t value;
        read_cbuf(memory, cbufs, uint32_t(k >> 40), uint32_t(k >> 32) & 0xff, uint32_t(k), value);
        handle |= value << query.shift[i];
    }
    return handle;
}

uint32_t answer_query(GpuMemory &memory, const TexturePools &pools, TextureQuery::Kind kind,
                      uint32_t handle)
{
    uint32_t tic[8] = {};
    read_tic(memory, pools, handle, tic);
    const uint32_t r_type = (tic[0] >> 7) & 7;
    switch (kind) {
    case TextureQuery::Kind::PixelFormat:
        /* Only used to fix up SNORM texel fetches from buffers. */
        return uint32_t(r_type == 1 ? Shader::TexturePixelFormat::A8B8G8R8_SNORM
                                    : Shader::TexturePixelFormat::A8B8G8R8_UNORM);
    case TextureQuery::Kind::Integer:
        return r_type == 3 || r_type == 4; /* SINT, UINT */
    default:
        return uint32_t(texture_type(tic));
    }
}

class Environment final : public Shader::Environment {
public:
    Environment(GpuMemory &memory, const EngineRegs &regs, const ConstBufferBindings &cbufs,
                uint32_t program, const std::vector<uint64_t> &code, uint64_t base,
                uint32_t start, bool sm80,
                std::vector<TextureQuery> &textures,
                std::vector<std::pair<uint64_t, uint32_t>> &cbuf_values, bool &outside)
        : memory_(memory), regs_(regs), cbufs_(cbufs), code_(code),
          program_base_(base), textures_(textures),
          cbuf_values_(cbuf_values), outside_(outside)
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
        if (sm80) {
            /* SM 8.x: code_ starts at the base, instructions after the 0x80-byte header. */
            is_sm80 = true;
            start_address = kSm80HeaderBytes;
        }
        for (uint32_t i = 0; i < gp_passthrough_mask.size(); i++) {
            gp_passthrough_mask[i] = regs[kPostVtgSkipMask + i];
        }
        local_memory_size_ = uint32_t(sph.LocalMemorySize()) +
                             sph.common3.shader_local_memory_crs_size;
        if (sm80 && local_memory_size_ == 0) {
            local_memory_size_ = kSm80DefaultLocalMemory;
        }
        texture_bound_ = regs[kBindlessTextureSlot];
        is_proprietary_driver = texture_bound_ == 2;
    }

    u64 ReadInstruction(u32 address) override
    {
        const uint64_t first = is_sm80 ? 0 : start_address;
        const uint64_t index = (uint64_t(address) - first) / sizeof(uint64_t);
        if (address >= first && index < code_.size()) {
            return code_[index];
        }
        outside_ = true;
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

    u32 ReadTextureHandle(u32 cbuf_index, u32 cbuf_offset, u32 shift_left, u32 secondary_index,
                          u32 secondary_offset, u32 secondary_shift_left) override
    {
        query_.source = { cbuf_key(cbuf_stage_, cbuf_index, cbuf_offset),
                          cbuf_key(cbuf_stage_, secondary_index, secondary_offset) };
        query_.shift = { shift_left, secondary_shift_left };
        return read_handle(memory_, cbufs_, query_);
    }

    Shader::TextureType ReadTextureType(u32 raw_handle) override
    {
        return Shader::TextureType(ask(TextureQuery::Kind::Type, raw_handle));
    }

    Shader::TexturePixelFormat ReadTexturePixelFormat(u32 raw_handle) override
    {
        return Shader::TexturePixelFormat(ask(TextureQuery::Kind::PixelFormat, raw_handle));
    }

    bool IsTexturePixelFormatInteger(u32 raw_handle) override
    {
        return ask(TextureQuery::Kind::Integer, raw_handle);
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
    uint32_t ask(TextureQuery::Kind kind, uint32_t handle)
    {
        query_.kind = kind;
        query_.answer = answer_query(memory_, texture_pools(regs_), kind, handle);
        if (std::find(textures_.begin(), textures_.end(), query_) == textures_.end()) {
            textures_.push_back(query_);
        }
        return query_.answer;
    }

    GpuMemory &memory_;
    const EngineRegs &regs_;
    const ConstBufferBindings &cbufs_;
    const std::vector<uint64_t> &code_;
    uint64_t program_base_;
    uint32_t cbuf_stage_ = 0;
    uint32_t local_memory_size_ = 0;
    uint32_t texture_bound_ = 0;
    TextureQuery query_ = {}; /* where the last handle came from */
    std::vector<TextureQuery> &textures_;
    std::vector<std::pair<uint64_t, uint32_t>> &cbuf_values_;
    bool &outside_; /* set if code_ did not hold an instruction asked for */
};

uint32_t read_compute_cbuf(GpuMemory &memory, const ComputeConstBuffers &cbufs, uint64_t key)
{
    uint32_t value = 0;
    const uint32_t index = uint32_t(key >> 32), offset = uint32_t(key);
    if (index < cbufs.size() && offset < cbufs[index].size) {
        memory.read32(cbufs[index].address + offset, value);
    }
    return value;
}

uint32_t read_compute_handle(GpuMemory &memory, const ComputeConstBuffers &cbufs,
                             const TextureQuery &query)
{
    return read_compute_cbuf(memory, cbufs, query.source[0]) << query.shift[0] |
           read_compute_cbuf(memory, cbufs, query.source[1]) << query.shift[1];
}

/* An SM 8.x compute program: no header, constant buffers from the QMD. */
class ComputeEnvironment final : public Shader::Environment {
public:
    ComputeEnvironment(GpuMemory &memory, const ComputeConstBuffers &cbufs,
                       const TexturePools &pools,
                       const std::vector<uint64_t> &code, uint64_t base,
                       std::array<uint32_t, 3> workgroup, uint32_t shared_memory_size,
                       uint32_t local_memory_size, std::vector<TextureQuery> &textures,
                       std::vector<std::pair<uint64_t, uint32_t>> &cbuf_values, bool &outside)
        : memory_(memory), cbufs_(cbufs), pools_(pools), code_(code), program_base_(base),
          workgroup_(workgroup), shared_memory_size_(shared_memory_size),
          local_memory_size_(local_memory_size ? local_memory_size : kSm80DefaultLocalMemory),
          textures_(textures), cbuf_values_(cbuf_values), outside_(outside)
    {
        stage = Shader::Stage::Compute;
        is_sm80 = true;
        start_address = 0;
        is_proprietary_driver = true;
    }

    u64 ReadInstruction(u32 address) override
    {
        const uint64_t index = address / sizeof(uint64_t);
        if (index < code_.size()) {
            return code_[index];
        }
        outside_ = true;
        uint64_t inst = 0;
        memory_.read(program_base_ + address, &inst, sizeof(inst));
        return inst;
    }

    u32 ReadCbufValue(u32 cbuf_index, u32 cbuf_offset) override
    {
        uint32_t value = 0;
        if (cbuf_index < cbufs_.size()) {
            const ConstBufferBinding &b = cbufs_[cbuf_index];
            if (cbuf_offset < b.size) {
                memory_.read32(b.address + cbuf_offset, value);
            }
        }
        cbuf_values_.emplace_back((uint64_t(cbuf_index) << 32) | cbuf_offset, value);
        return value;
    }

    /*
     * The second constant buffer defaults to the first one's place, as in the
     * graphics environment, which is harmless: the values are the same.
     */
    u32 ReadTextureHandle(u32 cbuf_index, u32 cbuf_offset, u32 shift_left, u32 secondary_index,
                          u32 secondary_offset, u32 secondary_shift_left) override
    {
        query_.source = { cbuf_key(0, cbuf_index, cbuf_offset),
                          cbuf_key(0, secondary_index, secondary_offset) };
        query_.shift = { shift_left, secondary_shift_left };
        return read_compute_handle(memory_, cbufs_, query_);
    }
    Shader::TextureType ReadTextureType(u32 handle) override
    {
        return Shader::TextureType(ask(TextureQuery::Kind::Type, handle));
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32 handle) override
    {
        return Shader::TexturePixelFormat(ask(TextureQuery::Kind::PixelFormat, handle));
    }
    bool IsTexturePixelFormatInteger(u32 handle) override
    {
        return ask(TextureQuery::Kind::Integer, handle);
    }
    u32 ReadViewportTransformState() override { return 0; }
    u32 TextureBoundBuffer() const override { return 0; }
    u32 LocalMemorySize() const override { return local_memory_size_; }
    u32 SharedMemorySize() const override { return shared_memory_size_; }
    std::array<u32, 3> WorkgroupSize() const override { return workgroup_; }
    bool HasHLEMacroState() const override { return false; }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override
    {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

private:
    uint32_t ask(TextureQuery::Kind kind, uint32_t handle)
    {
        query_.kind = kind;
        query_.answer = answer_query(memory_, pools_, kind, handle);
        if (std::find(textures_.begin(), textures_.end(), query_) == textures_.end()) {
            textures_.push_back(query_);
        }
        return query_.answer;
    }

    GpuMemory &memory_;
    const ComputeConstBuffers &cbufs_;
    const TexturePools &pools_;
    const std::vector<uint64_t> &code_;
    uint64_t program_base_;
    std::array<uint32_t, 3> workgroup_;
    uint32_t shared_memory_size_;
    uint32_t local_memory_size_;
    TextureQuery query_ = {}; /* where the last handle came from */
    std::vector<TextureQuery> &textures_;
    std::vector<std::pair<uint64_t, uint32_t>> &cbuf_values_;
    bool &outside_;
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

/* Count an event that began at @begin, for T239_PERF. */
void perf(T239PerfSlot slot, int64_t begin = t239_perf_begin())
{
    t239_perf_end(slot, begin);
}

/*
 * The disk cache's keys: everything a translation reads that is known before
 * it starts. What it asks for on the way (constant buffer values, texture
 * queries) is stored with the result and checked again.
 */
void key_code(SnapWriter &w, const std::vector<uint64_t> &code)
{
    w.u64(code.size());
    w.bytes(code.data(), code.size() * sizeof(uint64_t));
}

std::vector<uint8_t> graphics_disk_key(
    const std::array<std::shared_ptr<const std::vector<uint64_t>>, kNumPrograms> &code,
    const EngineRegs &regs, Topology topology)
{
    SnapWriter w;
    for (uint32_t i = 0; i < kNumPrograms; i++) {
        w.boolean(bool(code[i]));
        if (!code[i]) {
            continue;
        }
        uint64_t base;
        uint32_t start;
        program_location(regs, i, base, start);
        const bool sm80 = program_is_sm80(regs, i);
        w.boolean(sm80);
        /* SM 8.x addresses count from the program, older ones from the program region. */
        w.u32(sm80 ? 0 : start);
        key_code(w, *code[i]); /* including the header */
    }
    for (uint32_t i = 0; i < 32; i++) {
        w.u32(uint32_t(attribute_type(regs[kVertexAttribFormat0 + i])));
    }
    w.u32(code[kProgramGeometry] ? uint32_t(input_topology(topology)) : 0);
    w.u32(regs[kViewportScaleOffsetEnabled]);
    w.u32(regs[kBindlessTextureSlot]);
    for (uint32_t i = 0; i < 8; i++) {
        w.u32(regs[kPostVtgSkipMask + i]);
    }
    return w.take();
}

std::vector<uint8_t> compute_disk_key(const std::vector<uint64_t> &code,
                                      std::array<uint32_t, 3> workgroup,
                                      uint32_t shared_memory_size, uint32_t local_memory_size)
{
    SnapWriter w;
    key_code(w, code);
    w.u32s(workgroup);
    w.u32(shared_memory_size);
    w.u32(local_memory_size);
    return w.take();
}

bool compute_deps_valid(const std::vector<TextureQuery> &textures,
                        const std::vector<std::pair<uint64_t, uint32_t>> &values,
                        GpuMemory &memory, const ComputeConstBuffers &cbufs,
                        const TexturePools &pools)
{
    for (const TextureQuery &query : textures) {
        if (answer_query(memory, pools, query.kind, read_compute_handle(memory, cbufs, query)) !=
            query.answer) {
            return false;
        }
    }
    for (const auto &[k, value] : values) {
        if (read_compute_cbuf(memory, cbufs, k) != value) {
            return false;
        }
    }
    return true;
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

ShaderCache::Program ShaderCache::find_program(GpuMemory &memory, uint64_t address, bool sm80,
                                              uint32_t header_bytes)
{
    const ProgramKey key{ memory.pdb(), address, header_bytes, sm80 };
    auto it = programs_.find(key);
    if (it != programs_.end()) {
        Program &p = it->second;
        const size_t bytes = p.code->size() * sizeof(uint64_t);
        uint64_t seq;
        scratch_pages_.clear();
        if (memory.write_seq(address, bytes, seq, &scratch_pages_)) {
            if (seq <= p.seq && scratch_pages_ == p.pages) {
                return p;
            }
            /*
             * Written, remapped, or memory whose writes are not tracked (it
             * then always counts as written): the same bytes are the same
             * program. The end marker stays where it was.
             */
            scratch_code_.resize(p.code->size());
            if (memory.read(address, scratch_code_.data(), bytes) && scratch_code_ == *p.code) {
                p.seq = seq;
                p.pages = scratch_pages_;
                return p;
            }
        }
        programs_.erase(it);
    }

    const auto read = [&] {
        if (!sm80) {
            return read_program(memory, address);
        }
        std::vector<uint64_t> marked = read_program_sm80(memory, address, header_bytes);
        return marked.empty() ? read_unmarked_program_sm80(memory, address, header_bytes) : marked;
    };
    /* The length first, then write_seq, then the code that is kept: no write goes unnoticed. */
    const size_t words = read().size();
    Program p;
    if (!words) {
        return p;
    }
    const bool tracked =
        memory.write_seq(address, words * sizeof(uint64_t), p.seq, &p.pages);
    std::vector<uint64_t> code = read();
    if (code.empty()) {
        return Program{};
    }
    if (!tracked || code.size() != words) {
        /* Compare the bytes next time. */
        p.seq = 0;
        p.pages.clear();
    }
    p.hash = fnv1a(0xcbf29ce484222325ull, code.data(), code.size() * sizeof(uint64_t));
    p.code = std::make_shared<const std::vector<uint64_t>>(std::move(code));
    if (programs_.size() >= kMaxPrograms) {
        programs_.clear();
    }
    programs_.emplace(key, p);
    return p;
}

const GraphicsPipeline *ShaderCache::get(GpuMemory &memory, const EngineRegs &regs,
                                         const ConstBufferBindings &cbufs, Topology topology)
{
    std::array<Code, kNumPrograms> code;
    uint64_t key = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < kNumPrograms; i++) {
        if (!program_enabled(regs, i)) {
            continue;
        }
        uint64_t program_base;
        uint32_t program_start;
        program_location(regs, i, program_base, program_start);
        const bool sm80 = program_is_sm80(regs, i);
        const Program program = find_program(memory, program_base + program_start, sm80,
                                             sm80 ? kSm80HeaderBytes : 0);
        code[i] = program.code;
        if (!code[i]) {
            core_.log_once("gpu: shader: cannot read program %u at 0x%" PRIx64 "+0x%x", i,
                           program_base, program_start);
            return nullptr;
        }
        key = fnv1a(key, &i, sizeof(i));
        key = fnv1a(key, &program.hash, sizeof(program.hash));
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
    bool same = true;
    for (uint32_t i = 0; i < kNumPrograms && same; i++) {
        /* Usually the very same vector; contents only after it was read again. */
        same = entry.code[i] == code[i] ||
               (entry.code[i] && code[i] && *entry.code[i] == *code[i]);
    }
    entry.code = std::move(code);
    if (!same) {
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

const ComputePipeline *ShaderCache::get_compute(GpuMemory &memory, uint64_t program,
                                               const ComputeConstBuffers &cbufs,
                                               const TexturePools &pools,
                                               std::array<uint32_t, 3> workgroup,
                                               uint32_t shared_memory_size,
                                               uint32_t local_memory_size)
{
    const Program found = find_program(memory, program, true, 0);
    const Code &code = found.code;
    if (!code) {
        core_.log_once("gpu: shader: cannot read compute program at 0x%" PRIx64, program);
        return nullptr;
    }
    uint64_t key = fnv1a(found.hash, workgroup.data(), sizeof(workgroup));
    key = fnv1a(key, &shared_memory_size, sizeof(shared_memory_size));
    key = fnv1a(key, &local_memory_size, sizeof(local_memory_size));

    ComputeEntry &entry = compute_cache_[key];
    if (entry.translated && (entry.code == code || *entry.code == *code)) {
        entry.code = code;
        if (compute_deps_valid(entry.textures, entry.cbuf_values, memory, cbufs, pools)) {
            return entry.pipeline.get();
        }
    }
    entry = {};
    entry.code = code;
    entry.translated = true;
    if (core_.uses_msl()) {
        core_.log_once("gpu: shader: unimplemented: compute on the MSL renderer");
        return nullptr;
    }
    dump_code(key, 6, *entry.code);

    const int64_t begin = t239_perf_begin();
    std::vector<uint8_t> disk_key;
    if (disk()) {
        disk_key = compute_disk_key(*entry.code, workgroup, shared_memory_size,
                                    local_memory_size);
        const uint64_t hash = disk_hash(disk_key.data(), disk_key.size());
        disk()->find(kRecordCompute, hash, [&](const std::vector<uint8_t> &record) {
            auto kept = std::make_shared<ComputePipeline>();
            CbufValues values;
            std::vector<TextureQuery> textures;
            if (!load_compute_record(record, disk_key, textures, values, *kept) ||
                !compute_deps_valid(textures, values, memory, cbufs, pools)) {
                return false;
            }
            entry.textures = std::move(textures);
            entry.cbuf_values = std::move(values);
            entry.pipeline = std::move(kept);
            return true;
        });
        if (entry.pipeline) {
            perf(T239_PERF_SHADER_HIT, begin);
            return entry.pipeline.get();
        }
    }

    auto pipeline = std::make_shared<ComputePipeline>();
    bool outside = false;
    try {
        ComputeEnvironment env(memory, cbufs, pools, *entry.code, program, workgroup,
                               shared_memory_size, local_memory_size, entry.textures,
                               entry.cbuf_values, outside);
        Shader::Maxwell::Flow::CFG cfg(env, flow_pool_, 8u);
        Shader::IR::Program ir = Shader::Maxwell::TranslateProgram(
            inst_pool_, block_pool_, env, cfg, host_info(false));
        Shader::Backend::Bindings bindings;
        pipeline->glsl = Shader::Backend::GLSL::EmitGLSL(profile(), Shader::RuntimeInfo{}, ir,
                                                         bindings);
        pipeline->info = ir.info;
        pipeline->workgroup = workgroup;
    } catch (const std::exception &e) {
        core_.log_once("gpu: shader: translation of compute program %016" PRIx64 " failed: %s",
                       key, e.what());
        pipeline.reset();
    }
    inst_pool_.ReleaseContents();
    block_pool_.ReleaseContents();
    flow_pool_.ReleaseContents();
    if (!pipeline) {
        return nullptr;
    }
    pipeline->id = fnv1a(0x9e3779b97f4a7c15ull, pipeline->glsl.data(), pipeline->glsl.size());
    core_.log_once("gpu: shader: translated compute program %016" PRIx64, key);
    if (!dump_dir_.empty()) {
        char name[64];
        snprintf(name, sizeof(name), "/%016" PRIx64 ".comp", key);
        std::ofstream(dump_dir_ + name) << pipeline->glsl;
    }
    perf(T239_PERF_SHADER_MISS, begin);
    /* A key that does not hold all the code cannot be trusted another time. */
    if (disk() && !outside) {
        disk()->store(kRecordCompute, disk_hash(disk_key.data(), disk_key.size()),
                      save_compute_record(disk_key, entry.textures, entry.cbuf_values, *pipeline));
    }
    entry.pipeline = std::move(pipeline);
    return entry.pipeline.get();
}

bool ShaderCache::still_valid(const Dependencies &deps, GpuMemory &memory,
                              const EngineRegs &regs, const ConstBufferBindings &cbufs)
{
    const TexturePools pools = texture_pools(regs);
    for (const TextureQuery &query : deps.textures) {
        if (answer_query(memory, pools, query.kind, read_handle(memory, cbufs, query)) !=
            query.answer) {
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

bool ShaderCache::load(Variant &variant, const std::vector<uint8_t> &disk_key, GpuMemory &memory,
                       const EngineRegs &regs, const ConstBufferBindings &cbufs)
{
    const uint64_t hash = disk_hash(disk_key.data(), disk_key.size());
    return disk()->find(kRecordGraphics, hash, [&](const std::vector<uint8_t> &record) {
        auto pipeline = std::make_shared<GraphicsPipeline>();
        Dependencies deps;
        if (!load_graphics_record(record, disk_key, deps.textures, deps.cbuf_values, *pipeline) ||
            !still_valid(deps, memory, regs, cbufs)) {
            return false;
        }
        variant.deps = std::move(deps);
        variant.pipeline = std::move(pipeline);
        return true;
    });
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

    const int64_t begin = t239_perf_begin();
    std::vector<uint8_t> disk_key;
    if (disk()) {
        disk_key = graphics_disk_key(entry.code, regs, topology);
        if (load(variant, disk_key, memory, regs, cbufs)) {
            perf(T239_PERF_SHADER_HIT, begin);
            return true;
        }
    }
    bool outside = false;

    auto pipeline = std::make_shared<GraphicsPipeline>();
    try {
        std::array<Shader::IR::Program, kNumPrograms> programs;
        for (uint32_t i = kProgramVertexB; i < kNumPrograms; i++) {
            if (!entry.code[i]) {
                continue;
            }
            uint64_t base;
            uint32_t start;
            program_location(regs, i, base, start);
            const bool sm80 = program_is_sm80(regs, i);
            if (sm80) {
                dump_code(key, i, *entry.code[i]);
            }
            Environment env(memory, regs, cbufs, i, *entry.code[i], base, start, sm80,
                            variant.deps.textures, variant.deps.cbuf_values, outside);
            /* SM 8.x instruction 0 is at Location 8 (see frontend/sm80/instruction.h). */
            Shader::Maxwell::Flow::CFG cfg(env, flow_pool_,
                                           sm80 ? 8u
                                                : start + uint32_t(sizeof(Shader::ProgramHeader)));
            programs[i] = Shader::Maxwell::TranslateProgram(inst_pool_, block_pool_, env, cfg,
                                                            host_info(core_.uses_msl()));
            if (programs[i].info.requires_layer_emulation) {
                core_.log_once("gpu: shader: unimplemented: layer emulation");
            }
        }

        Shader::Backend::Bindings bindings;
        const Shader::IR::Program *previous = nullptr;
        for (uint32_t i = kProgramVertexB; i < kNumPrograms; i++) {
            if (!entry.code[i]) {
                continue;
            }
            Shader::IR::Program &program = programs[i];
            const uint32_t stage = i - 1;
            const Shader::RuntimeInfo info = runtime_info(program, previous, regs, topology);
            Shader::Maxwell::ConvertLegacyToGeneric(program, info);
            const bool next_is_gs = (i == kProgramVertexB && bool(entry.code[kProgramGeometry]));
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
    if (!effective_dump_dir().empty()) {
        dump(key, *pipeline);
    }
    perf(T239_PERF_SHADER_MISS, begin);
    if (disk() && !outside) {
        disk()->store(kRecordGraphics, disk_hash(disk_key.data(), disk_key.size()),
                      save_graphics_record(disk_key, variant.deps.textures,
                                           variant.deps.cbuf_values, *pipeline));
    }
    variant.pipeline = std::move(pipeline);
    return true;
}

const std::string &ShaderCache::effective_dump_dir()
{
    if (dump_dir_.empty()) {
        if (const char *env = std::getenv("TEGRA_GPU_SHADER_DUMP_DIR"); env && *env) {
            dump_dir_ = env;
        }
    }
    return dump_dir_;
}

void ShaderCache::dump_code(uint64_t key, uint32_t program, const std::vector<uint64_t> &code)
{
    if (effective_dump_dir().empty()) {
        return;
    }
    char name[64];
    snprintf(name, sizeof(name), "/%016" PRIx64 ".p%u.sm80", key, program);
    std::ofstream(dump_dir_ + name, std::ios::binary)
        .write(reinterpret_cast<const char *>(code.data()),
               std::streamsize(code.size() * sizeof(uint64_t)));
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
