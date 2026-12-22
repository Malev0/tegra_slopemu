// SPDX-License-Identifier: GPL-2.0-or-later
// Link against the emulator build's libtegra2_shader_recompiler.a.

#include <array>
#include <cassert>
#include <cstdio>
#include <memory>
#include <span>
#include <vector>

#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/maxwell/structured_control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/frontend/sm80/instruction.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/ir_opt/passes.h"

namespace {
using namespace Shader;

class ComputeEnvironment final : public Environment {
public:
    explicit ComputeEnvironment(std::span<const u64> code) : code{code} {
        stage = Stage::Compute;
        is_sm80 = true;
    }
    u64 ReadInstruction(u32 address) override {
        assert(address / 8 < code.size());
        return code[address / 8];
    }
    u32 ReadCbufValue(u32, u32) override { return 0; }
    TextureType ReadTextureType(u32) override { return {}; }
    TexturePixelFormat ReadTexturePixelFormat(u32) override { return {}; }
    bool IsTexturePixelFormatInteger(u32) override { return false; }
    u32 ReadViewportTransformState() override { return 0; }
    u32 TextureBoundBuffer() const override { return 0; }
    u32 LocalMemorySize() const override { return 0; }
    u32 SharedMemorySize() const override { return 2048; }
    std::array<u32, 3> WorkgroupSize() const override { return {32, 1, 1}; }
    bool HasHLEMacroState() const override { return false; }
    std::optional<ReplaceConstant> GetReplaceConstBuffer(u32, u32) override { return {}; }
    void Dump(u64, u64) override {}

private:
    std::span<const u64> code;
};

void VerifyCopyAndMatrixIR() {
    constexpr u64 copy_p1 = 0x7fae | (4ULL << 16) | (8ULL << 24) | (16ULL << 32) | (32ULL << 44);
    constexpr u64 matrix = 0x723c | (4ULL << 16) | (8ULL << 24) | (12ULL << 32);
    constexpr u64 matrix_load = 0x783b | (8ULL << 16) | (4ULL << 24);
    constexpr std::array<u64, 12> words{
        copy_p1, 0x08901d40,          // predicated by P1, with zero-fill on the disabled source
        0x79af, 0,                    // LDGDEPBAR
        matrix_load, 0x4000,         // LDSM.MT88, one matrix
        matrix, 0x8ff,               // HMMA.16816.F16, with zero accumulator
        0xff00798f, 0x02000000,      // CCTL.IVALL
        0x794d, 0x03800000,          // EXIT
    };
    ComputeEnvironment env(words);
    ObjectPool<IR::Inst> inst_pool;
    ObjectPool<IR::Block> block_pool;
    ObjectPool<Maxwell::Flow::Block> flow_pool;
    Maxwell::Flow::CFG cfg{env, flow_pool, Sm80::IndexToLocation(0)};
    const IR::AbstractSyntaxList ast{Maxwell::BuildASL(inst_pool, block_pool, env, cfg, {})};

    size_t zero_copy_blocks = 0;
    size_t read_copy_blocks = 0;
    size_t fmas = 0;
    size_t shared_half_reads = 0;
    size_t barriers = 0;
    for (const auto& node : ast) {
        if (node.type != IR::AbstractSyntaxNode::Type::Block) {
            continue;
        }
        bool read_copy = false;
        size_t shared_writes = 0;
        for (const IR::Inst& inst : *node.data.block) {
            switch (inst.GetOpcode()) {
            case IR::Opcode::LoadGlobal128: read_copy = true; break;
            case IR::Opcode::WriteSharedU128: ++shared_writes; break;
            case IR::Opcode::LoadSharedU16: ++shared_half_reads; break;
            case IR::Opcode::FPFma32: ++fmas; break;
            case IR::Opcode::DeviceMemoryBarrier: ++barriers; break;
            default: break;
            }
        }
        if (shared_writes) {
            assert(shared_writes == 1);
            ++(read_copy ? read_copy_blocks : zero_copy_blocks);
        }
    }
    assert(read_copy_blocks == 1 && zero_copy_blocks == 1);
    assert(shared_half_reads == 2 && fmas == 64 && barriers == 1);
}

// The uniform register of a global access is an address offset, unless bit 76 makes it a memory
// descriptor.
void VerifyGlobalAddresses() {
    constexpr u64 registers = (80ULL << 16) | (70ULL << 24) | (12ULL << 32);
    constexpr u64 descriptor = 0xc101d0c;
    constexpr u64 offset = 0xc100d0c;
    const auto count = [](IR::Opcode access, u64 opcode, u64 high) {
        const std::array<u64, 4> words{registers | opcode, high, 0x794d, 0x03800000};
        ComputeEnvironment env(words);
        ObjectPool<IR::Inst> inst_pool;
        ObjectPool<IR::Block> block_pool;
        ObjectPool<Maxwell::Flow::Block> flow_pool;
        Maxwell::Flow::CFG cfg{env, flow_pool, Sm80::IndexToLocation(0)};
        const IR::AbstractSyntaxList ast{Maxwell::BuildASL(inst_pool, block_pool, env, cfg, {})};
        size_t accesses = 0;
        size_t adds = 0;
        for (const auto& node : ast) {
            if (node.type != IR::AbstractSyntaxNode::Type::Block) {
                continue;
            }
            for (const IR::Inst& inst : *node.data.block) {
                accesses += inst.GetOpcode() == access;
                adds += inst.GetOpcode() == IR::Opcode::IAdd32;
            }
        }
        assert(accesses == 1);
        return adds;
    };
    for (const u64 opcode : {0x7980, 0x7981}) { // LD.E.128, LDG.E.128
        assert(count(IR::Opcode::LoadGlobal128, opcode, descriptor) == 0);
        assert(count(IR::Opcode::LoadGlobal128, opcode, offset) != 0);
    }
    for (const u64 opcode : {0x7985, 0x7986}) { // ST.E.128, STG.E.128
        assert(count(IR::Opcode::WriteGlobal128, opcode, descriptor) == 0);
        assert(count(IR::Opcode::WriteGlobal128, opcode, offset) != 0);
    }
}

// A compute program's buffer is the pointer in the constant buffer, not the index next to it.
void VerifyPointerTracking() {
    constexpr std::array<u64, 10> words{
        0x680000027a02, 0xfe20000000f00,     // MOV R2, c[0x0][0x1a0]
        0x400037802,    0xfe20000000f00,     // MOV R3, 0x4
        0x640002027625, 0xfcc00078e0203,     // IMAD.WIDE R2, R2, R3, c[0x0][0x190]
        0x802027981,    0xea2000c1e1900,     // LDG.E R2, [R2.64]
        0x794d,         0x03800000,          // EXIT
    };
    ComputeEnvironment env(words);
    ObjectPool<IR::Inst> inst_pool;
    ObjectPool<IR::Block> block_pool;
    ObjectPool<Maxwell::Flow::Block> flow_pool;
    Maxwell::Flow::CFG cfg{env, flow_pool, Sm80::IndexToLocation(0)};
    HostTranslateInfo host_info{};
    host_info.support_float64 = true;
    host_info.support_int64 = true;
    host_info.min_ssbo_alignment = 256;
    const IR::Program program{
        Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg, host_info)};
    const auto& buffers = program.info.storage_buffers_descriptors;
    assert(buffers.size() == 1 && buffers[0].cbuf_index == 0 && buffers[0].cbuf_offset == 0x190);
    assert(!buffers[0].is_written);
}

// IR built by hand for the storage buffer pass: blocks in program order and their syntax list.
struct PointerProgram {
    ObjectPool<IR::Inst> inst_pool;
    std::vector<std::unique_ptr<IR::Block>> blocks;
    IR::Program program;

    IR::Block* Block() {
        blocks.push_back(std::make_unique<IR::Block>(inst_pool));
        return blocks.back().get();
    }
    void Place(IR::Block* block) {
        auto& node{program.syntax_list.emplace_back()};
        node.type = IR::AbstractSyntaxNode::Type::Block;
        node.data.block = block;
        program.post_order_blocks.insert(program.post_order_blocks.begin(), block);
    }
    void If(const IR::U1& cond, IR::Block* body, IR::Block* merge) {
        auto& node{program.syntax_list.emplace_back()};
        node.type = IR::AbstractSyntaxNode::Type::If;
        node.data.if_node = {cond, body, merge};
    }
    void EndIf(IR::Block* merge) {
        auto& node{program.syntax_list.emplace_back()};
        node.type = IR::AbstractSyntaxNode::Type::EndIf;
        node.data.end_if.merge = merge;
    }
    void Run() {
        program.stage = Stage::Compute;
        HostTranslateInfo host_info{};
        host_info.min_ssbo_alignment = 256;
        Optimization::GlobalMemoryToStorageBufferPass(program, host_info);
    }
    bool Rejects() {
        try {
            Run();
        } catch (const NotImplementedException&) {
            return true;
        }
        return false;
    }
    std::vector<u32> Buffers() const {
        std::vector<u32> offsets;
        for (const auto& buffer : program.info.storage_buffers_descriptors) {
            offsets.push_back(buffer.cbuf_offset);
        }
        return offsets;
    }
    size_t Count(IR::Opcode opcode) const {
        size_t count{};
        for (const auto& block : blocks) {
            for (const IR::Inst& inst : *block) {
                count += inst.GetOpcode() == opcode;
            }
        }
        return count;
    }
};

IR::U32 Cbuf(IR::IREmitter& ir, u32 offset) {
    return ir.GetCbuf(ir.Imm32(0), ir.Imm32(offset));
}

IR::U64 Address(IR::IREmitter& ir, const IR::U32& low, const IR::U32& high) {
    return ir.PackUint2x32(ir.CompositeConstruct(low, high));
}

IR::U32 Phi(IR::Block* block, IR::Block* first_block, const IR::U32& first, IR::Block* second_block,
            const IR::U32& second) {
    IR::Inst& phi{*block->PrependNewInst(block->begin(), IR::Opcode::Phi)};
    phi.SetFlags(IR::Type::U32);
    phi.AddPhiOperand(first_block, first);
    phi.AddPhiOperand(second_block, second);
    return IR::U32{IR::Value{&phi}};
}

// "@P address; @P load": the register holds another pointer when P is false. The two predicated
// instructions have their own blocks, with conditions that are only equal as expressions.
void VerifyPredicatedPointer(bool same_predicate) {
    PointerProgram test;
    IR::Block* const header{test.Block()};
    IR::Block* const compute{test.Block()};
    IR::Block* const join{test.Block()};
    IR::Block* const access{test.Block()};
    IR::Block* const end{test.Block()};

    IR::IREmitter ir{*header};
    const IR::U1 p{ir.INotEqual(Cbuf(ir, 0x20), ir.Imm32(0))};
    const IR::U1 q{ir.INotEqual(Cbuf(ir, 0x24), ir.Imm32(0))};
    const IR::U32 old_low{Cbuf(ir, 0x160)};
    const IR::U32 old_high{Cbuf(ir, 0x164)};
    const IR::U1 first_cond{ir.ConditionRef(ir.LogicalNot(p))};
    test.Place(header);
    test.If(first_cond, compute, join);
    test.Place(compute);
    IR::IREmitter compute_ir{*compute};
    const IR::U32 new_low{Cbuf(compute_ir, 0x168)};
    const IR::U32 new_high{Cbuf(compute_ir, 0x16c)};
    test.EndIf(join);
    test.Place(join);
    const IR::U32 low{Phi(join, header, old_low, compute, new_low)};
    const IR::U32 high{Phi(join, header, old_high, compute, new_high)};
    IR::IREmitter join_ir{*join};
    const IR::U1 second_cond{
        join_ir.ConditionRef(join_ir.LogicalNot(same_predicate ? p : q))};
    test.If(second_cond, access, end);
    test.Place(access);
    IR::IREmitter access_ir{*access};
    static_cast<void>(access_ir.LoadGlobal32(Address(access_ir, low, high)));
    test.EndIf(end);
    test.Place(end);

    if (same_predicate) {
        test.Run();
        assert(test.Buffers() == std::vector<u32>{0x168});
    } else {
        assert(test.Rejects());
    }
}

// A loop that adds a 64-bit stride from the constant buffer to its pointer.
void VerifyPointerStride() {
    PointerProgram test;
    IR::Block* const header{test.Block()};
    IR::Block* const body{test.Block()};
    IR::Block* const latch{test.Block()};
    IR::Block* const end{test.Block()};

    IR::IREmitter ir{*header};
    const IR::U32 base_low{Cbuf(ir, 0x178)};
    const IR::U32 base_high{Cbuf(ir, 0x17c)};
    test.Place(header);
    test.Place(body);
    IR::Inst& low_phi{*body->PrependNewInst(body->begin(), IR::Opcode::Phi)};
    IR::Inst& high_phi{*body->PrependNewInst(body->begin(), IR::Opcode::Phi)};
    low_phi.SetFlags(IR::Type::U32);
    high_phi.SetFlags(IR::Type::U32);
    low_phi.AddPhiOperand(header, base_low);
    high_phi.AddPhiOperand(header, base_high);
    const IR::U32 low{IR::Value{&low_phi}};
    const IR::U32 high{IR::Value{&high_phi}};
    IR::IREmitter body_ir{*body};
    static_cast<void>(body_ir.LoadGlobal32(Address(body_ir, low, high)));
    test.Place(latch);
    IR::IREmitter latch_ir{*latch};
    low_phi.AddPhiOperand(latch, latch_ir.IAdd(low, Cbuf(latch_ir, 0x170)));
    high_phi.AddPhiOperand(latch, latch_ir.IAdd(high, Cbuf(latch_ir, 0x174)));
    test.Place(end);

    test.Run();
    assert(test.Buffers() == std::vector<u32>{0x178});
}

// A pointer that is one of two: a load reads both buffers, a write cannot.
void VerifyPointerSelect(bool write) {
    PointerProgram test;
    IR::Block* const block{test.Block()};
    IR::IREmitter ir{*block};
    const IR::U1 cond{ir.INotEqual(Cbuf(ir, 0x20), ir.Imm32(0))};
    const IR::U32 low{ir.Select(cond, Cbuf(ir, 0x1f8), Cbuf(ir, 0x1e8))};
    const IR::U32 high{ir.Select(cond, Cbuf(ir, 0x1fc), Cbuf(ir, 0x1ec))};
    const IR::U64 address{Address(ir, ir.IAdd(ir.Imm32(64), IR::U32{low}), high)};
    if (write) {
        ir.WriteGlobal32(address, ir.Imm32(1));
    } else {
        static_cast<void>(ir.LoadGlobalU16(address));
    }
    test.Place(block);

    if (write) {
        assert(test.Rejects());
        return;
    }
    test.Run();
    assert((test.Buffers() == std::vector<u32>{0x1e8, 0x1f8}));
    assert(test.Count(IR::Opcode::LoadStorageU16) == 2);
    // The two offsets and the result
    assert(test.Count(IR::Opcode::SelectU32) == 2 + 3);
}
} // namespace

int main() {
    VerifyCopyAndMatrixIR();
    VerifyGlobalAddresses();
    VerifyPointerTracking();
    VerifyPredicatedPointer(true);
    VerifyPredicatedPointer(false);
    VerifyPointerStride();
    VerifyPointerSelect(false);
    VerifyPointerSelect(true);
    std::puts("SM80 copy branches, matrix load and multiply, cache barrier, global addresses and pointer tracking passed");
}
