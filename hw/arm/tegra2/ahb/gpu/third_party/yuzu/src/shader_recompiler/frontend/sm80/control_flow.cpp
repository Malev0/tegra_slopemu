// SPDX-FileCopyrightText: Copyright 2026 tegra_slopemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Control flow analysis of SM 7.0+ programs into the Maxwell CFG structure, so
// that the structured control flow pass can be shared. After seriyounce's
// Sm80Decoder.cs.
//
// Reconvergence (BSSY/BSYNC/WARPSYNC/BMOV/BREAK) is implicit in structured
// control flow, so those instructions are ignored here. Unlike the Maxwell
// analysis, branch-like instructions are part of their block (end = pc + 1)
// and translate to nothing, so that a guarded instruction never needs the
// virtual block of a following one.

#include <algorithm>
#include <optional>
#include <unordered_set>
#include <vector>

#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/sm80/instruction.h"

namespace Shader::Maxwell::Flow {
namespace {
using Sm80::Inst;
using Sm80::Op;

struct Cond {
    int pred;
    bool negated;
    bool uniform;

    bool IsTrue() const {
        return pred == Sm80::PT && !negated;
    }
    bool IsFalse() const {
        return pred == Sm80::PT && negated;
    }
    IR::Condition ToCondition() const {
        return IR::Condition{IrPred(), negated};
    }
    IR::Pred IrPred() const {
        if (pred == Sm80::PT) {
            return IR::Pred::PT;
        }
        return static_cast<IR::Pred>(uniform ? 8 + pred : pred);
    }
};

Cond Guard(const Inst& inst) {
    return Cond{inst.Pred(), inst.PredInv(), false};
}

/// Condition predicate of BRA/EXIT/KILL/RET/BRX: bits 87-89 negated by 90, or
/// for BRA with bit 32 the uniform predicate at 24-26 negated by 27
Cond FlowCond(const Inst& inst, Op op) {
    if (op == Op::BRA && inst.Bit(32)) {
        return Cond{inst.Field(24, 3), inst.Bit(27), true};
    }
    return Cond{inst.Field(87, 3), inst.Bit(90), false};
}

/// Combines the guard and the condition of a flow instruction when one of them is
/// always true. Returns false when both are real predicates.
bool Combine(const Cond& guard, const Cond& cond, IR::Condition& result, bool& never) {
    never = guard.IsFalse() || cond.IsFalse();
    if (never) {
        return true;
    }
    if (guard.IsTrue()) {
        result = IR::Condition{cond.IrPred(), cond.negated};
        return true;
    }
    if (cond.IsTrue()) {
        result = IR::Condition{guard.IrPred(), guard.negated};
        return true;
    }
    return false;
}

bool IsUnconditional(const Inst& inst, Op op) {
    const Cond guard{Guard(inst)};
    const Cond cond{FlowCond(inst, op)};
    return guard.IsTrue() && cond.IsTrue();
}

/// Last instruction before @index in program order that writes R@reg, if it always
/// executes. The compiler may hoist the bounds check of a jump table to an earlier block.
std::optional<u32> FindRegWrite(Environment& env, u32 index, int reg) {
    while (index-- > 0) {
        const Inst inst{Sm80::Read(env, index)};
        const Op op{Sm80::Decode(inst)};
        if (inst.Dest() != reg || Sm80::IsBranch(op) || op == Op::BSSY || op == Op::BSYNC) {
            continue;
        }
        return Guard(inst).IsTrue() ? std::optional{index} : std::nullopt;
    }
    return std::nullopt;
}

/// FindRegWrite, looking through register copies
std::optional<u32> FindRegSource(Environment& env, u32 index, int reg) {
    auto found{FindRegWrite(env, index, reg)};
    while (found) {
        const Inst inst{Sm80::Read(env, *found)};
        if (Sm80::Decode(inst) != Op::MOV ||
            inst.Form() != static_cast<int>(Sm80::Form::RegReg) || inst.SrcB() == Sm80::RZ) {
            break;
        }
        found = FindRegWrite(env, *found, inst.SrcB());
    }
    return found;
}

struct JumpTable {
    u32 slot;
    u32 offset;
    u32 num_entries;
};

/// Finds the table of BRX Ra from the sequence the compiler emits for it:
///   IMNMX.MIN.U32 i, index, last; SHF.L o, i, 2; LDC Ra, c[slot][o + offset]
JumpTable FindJumpTable(Environment& env, const Inst& brx, u32 index) {
    const auto fail{[index](const char* what) {
        throw NotImplementedException("SM80 BRX at 0x{:x}: {}", index * Sm80::INST_SIZE, what);
    }};
    const auto ldc_index{FindRegSource(env, index, brx.SrcA())};
    const Inst ldc{ldc_index ? Sm80::Read(env, *ldc_index) : Inst{}};
    if (!ldc_index || Sm80::Decode(ldc) != Op::LDC || ldc.SrcA() == Sm80::RZ) {
        fail("no jump table load");
    }
    const auto shift_index{FindRegSource(env, *ldc_index, ldc.SrcA())};
    const Inst shift{shift_index ? Sm80::Read(env, *shift_index) : Inst{}};
    const bool imm_b{shift.Form() == static_cast<int>(Sm80::Form::ImmReg)};
    const Op shift_op{Sm80::Decode(shift)};
    const bool by_shift{shift_op == Op::SHF && shift.Imm32() == 2 && !shift.Bit(76) &&
                        !shift.Bit(80)};
    const bool by_mul{shift_op == Op::IMAD && shift.Imm32() == 4 && shift.SrcC() == Sm80::RZ};
    if (!shift_index || !imm_b || !(by_shift || by_mul)) {
        fail("jump table index is not scaled");
    }
    const auto min_index{FindRegSource(env, *shift_index, shift.SrcA())};
    const Inst min{min_index ? Sm80::Read(env, *min_index) : Inst{}};
    if (!min_index || Sm80::Decode(min) != Op::IMNMX ||
        min.Form() != static_cast<int>(Sm80::Form::ImmReg) || min.Field(87, 3) != Sm80::PT ||
        min.Bit(90) || min.Imm32() > 0xfff) {
        fail("jump table index is not bounded");
    }
    return JumpTable{ldc.CbufSlot(), ldc.CbufOffset(), min.Imm32() + 1};
}
} // Anonymous namespace

bool CFG::Sm80CanReturn(u32 target) {
    constexpr size_t MAX_INSTRUCTIONS = 0x10000;
    if (const auto it{sm80_can_return.find(target)}; it != sm80_can_return.end()) {
        return it->second;
    }
    std::unordered_set<u32> visited;
    std::vector<u32> pending{target};
    bool result{false};
    while (!result && !pending.empty()) {
        u32 index{pending.back()};
        pending.pop_back();
        while (visited.insert(index).second) {
            if (visited.size() > MAX_INSTRUCTIONS) {
                result = true;
                break;
            }
            const Inst inst{Sm80::Read(env, index)};
            const Op op{Sm80::Decode(inst)};
            if (op == Op::RET || op == Op::BRX) {
                result = true;
                break;
            }
            if (op == Op::BRA) {
                pending.push_back(Sm80::BranchTarget(inst, index));
            }
            if (Sm80::IsBranch(op) && op != Op::CALL && IsUnconditional(inst, op)) {
                break;
            }
            ++index;
        }
    }
    sm80_can_return[target] = result;
    return result;
}

/// A BRA, EXIT or KILL with both a guard and a condition predicate: a virtual block tests the
/// guard, then the instruction's own block (BRA) or a second virtual block (EXIT, KILL) tests
/// the condition.
CFG::AnalysisState CFG::AnalyzeGuardedFlowSm80(Block* block, FunctionId function_id, Location pc,
                                               Sm80::Op op, IR::Condition guard,
                                               IR::Condition cond, Location target) {
    if (block->begin != pc) {
        // Start a block at the instruction and visit it later
        block->end = pc;
        block->cond = IR::Condition{true};
        block->branch_true = AddLabel(block, block->stack, pc, function_id);
        block->branch_false = nullptr;
        return AnalysisState::Branch;
    }
    Block* const inner{block_pool.Create()};
    *inner = std::move(*block);
    Block outer{};
    outer.begin = pc.VirtualOuter();
    outer.end = pc.VirtualOuter();
    outer.end_class = EndClass::Branch;
    outer.stack = inner->stack;
    outer.cond = guard;
    outer.branch_true = inner;
    *block = std::move(outer);
    functions[function_id].blocks.insert(*inner);
    if (op == Sm80::Op::BRA) {
        inner->end = pc + 1;
        inner->end_class = EndClass::Branch;
        inner->cond = cond;
        inner->branch_false = AddLabel(inner, inner->stack, pc + 1, function_id);
        inner->branch_true = AddLabel(inner, inner->stack, target, function_id);
        block->branch_false = inner->branch_false;
    } else {
        AnalyzeCondInst(inner, function_id, pc,
                        op == Sm80::Op::EXIT ? EndClass::Exit : EndClass::Kill, cond);
        block->branch_false = inner->branch_false;
    }
    return AnalysisState::Branch;
}

CFG::AnalysisState CFG::AnalyzeInstSm80(Block* block, FunctionId function_id, Location pc) {
    const u32 index{Sm80::LocationToIndex(pc)};
    const Inst inst{Sm80::Read(env, index)};
    const Op op{Sm80::Decode(inst)};
    const Cond guard{Guard(inst)};

    switch (op) {
    case Op::BRA: {
        const u32 target{Sm80::BranchTarget(inst, index)};
        if (target == index + 1) {
            return AnalysisState::Continue;
        }
        IR::Condition cond;
        bool never;
        if (!Combine(guard, FlowCond(inst, op), cond, never)) {
            return AnalyzeGuardedFlowSm80(block, function_id, pc, op, guard.ToCondition(),
                                          FlowCond(inst, op).ToCondition(),
                                          Sm80::IndexToLocation(target));
        }
        if (never) {
            return AnalysisState::Continue;
        }
        block->end = pc + 1;
        block->end_class = EndClass::Branch;
        block->cond = cond;
        if (cond != IR::Condition{true}) {
            block->branch_false = AddLabel(block, block->stack, pc + 1, function_id);
        } else {
            block->branch_false = nullptr;
        }
        block->branch_true = AddLabel(block, block->stack, Sm80::IndexToLocation(target),
                                      function_id);
        return AnalysisState::Branch;
    }
    case Op::EXIT:
    case Op::KILL: {
        IR::Condition cond;
        bool never;
        if (!Combine(guard, FlowCond(inst, op), cond, never)) {
            return AnalyzeGuardedFlowSm80(block, function_id, pc, op, guard.ToCondition(),
                                          FlowCond(inst, op).ToCondition(), {});
        }
        if (never) {
            return AnalysisState::Continue;
        }
        if (op == Op::EXIT && cond == IR::Condition{true}) {
            block->end = pc + 1;
            block->end_class = EndClass::Exit;
            return AnalysisState::Branch;
        }
        AnalyzeCondInst(block, function_id, pc, op == Op::EXIT ? EndClass::Exit : EndClass::Kill,
                        cond);
        return AnalysisState::Branch;
    }
    case Op::CALL: {
        if (guard.IsFalse()) {
            return AnalysisState::Continue;
        }
        const u32 target{Sm80::BranchTarget(inst, index)};
        const Location target_pc{Sm80::IndexToLocation(target)};
        const IR::Condition guard_cond{guard.ToCondition()};
        if (!Sm80CanReturn(target)) {
            // A call that never returns is a jump
            block->end = pc + 1;
            block->end_class = EndClass::Branch;
            block->cond = guard_cond;
            block->branch_false = guard.IsTrue()
                                      ? nullptr
                                      : AddLabel(block, block->stack, pc + 1, function_id);
            block->branch_true = AddLabel(block, block->stack, target_pc, function_id);
            return AnalysisState::Branch;
        }
        Block* call_block{block};
        if (!guard.IsTrue()) {
            if (block->begin != pc) {
                // Start a block at the call and visit it later
                block->end = pc;
                block->cond = IR::Condition{true};
                block->branch_true = AddLabel(block, block->stack, pc, function_id);
                block->branch_false = nullptr;
                return AnalysisState::Branch;
            }
            // A virtual block tests the guard, then the call block calls
            call_block = block_pool.Create();
            *call_block = std::move(*block);
            Block virtual_block{};
            virtual_block.begin = pc.Virtual();
            virtual_block.end = pc.Virtual();
            virtual_block.end_class = EndClass::Branch;
            virtual_block.stack = call_block->stack;
            virtual_block.cond = guard_cond;
            virtual_block.branch_true = call_block;
            *block = std::move(virtual_block);
            functions[function_id].blocks.insert(*call_block);
        }
        const auto it{std::ranges::find(functions, target_pc, &Function::entrypoint)};
        const bool exists{it != functions.end()};
        const FunctionId call_id{exists ? static_cast<size_t>(std::distance(functions.begin(), it))
                                        : functions.size()};
        if (!exists) {
            functions.emplace_back(block_pool, target_pc);
        }
        call_block->end_class = EndClass::Call;
        call_block->function_call = call_id;
        call_block->return_block = AddLabel(call_block, call_block->stack, pc + 1, function_id);
        call_block->end = pc + 1;
        if (call_block != block) {
            block->branch_false = call_block->return_block;
        }
        return AnalysisState::Branch;
    }
    case Op::LDGSTS: {
        const Cond source{inst.Field(87, 3), inst.Bit(90), false};
        if (!guard.IsTrue() || source.IsTrue() || source.IsFalse()) {
            break;
        }
        // A disabled source writes zeros without issuing a global read.
        const bool starts_here{block->begin == pc};
        AnalyzeCondInst(block, function_id, pc, EndClass::Branch, source.ToCondition());
        if (starts_here) {
            Block* const zero{block_pool.Create()};
            zero->begin = pc.Virtual();
            zero->end = zero->begin;
            zero->cond = IR::Condition{true};
            zero->end_class = EndClass::Branch;
            zero->branch_true = block->branch_false;
            zero->sm80_zero_copy = index;
            functions[function_id].blocks.insert(*zero);
            block->begin = pc.VirtualOuter();
            block->end = block->begin;
            block->branch_false = zero;
        }
        return AnalysisState::Branch;
    }
    case Op::RET: {
        IR::Condition cond;
        bool never;
        if (!Combine(guard, FlowCond(inst, op), cond, never) || cond != IR::Condition{true}) {
            throw NotImplementedException("Conditional SM80 RET");
        }
        if (never) {
            return AnalysisState::Continue;
        }
        block->end = pc + 1;
        block->end_class = EndClass::Return;
        return AnalysisState::Branch;
    }
    case Op::BRX: {
        if (!IsUnconditional(inst, op)) {
            throw NotImplementedException("Conditional SM80 BRX");
        }
        // Table entries and the branch register are relative byte offsets
        const JumpTable table{FindJumpTable(env, inst, index)};
        const s32 base{static_cast<s32>((index + 1) * Sm80::INST_SIZE + inst.BranchOffset())};
        std::vector<u32> targets;
        for (u32 i = 0; i < table.num_entries; ++i) {
            targets.push_back(base + env.ReadCbufValue(table.slot, table.offset + i * 4));
        }
        std::ranges::sort(targets);
        targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
        for (const u32 target : targets) {
            if (target % Sm80::INST_SIZE != 0 || target >= 0x100000) {
                throw NotImplementedException("SM80 BRX target 0x{:x}", target);
            }
            const Location location{Sm80::IndexToLocation(target / Sm80::INST_SIZE)};
            block->indirect_branches.push_back({
                .block = AddLabel(block, block->stack, location, function_id),
                .address = target,
            });
        }
        block->cond = IR::Condition{true};
        block->end = pc + 1;
        block->end_class = EndClass::IndirectBranch;
        block->branch_reg = static_cast<IR::Reg>(inst.SrcA());
        block->branch_offset = base;
        return AnalysisState::Branch;
    }
    default:
        break;
    }
    if (guard.IsTrue() || guard.IsFalse()) {
        // Never-executed instructions (@!PT) are skipped by the translator
        return AnalysisState::Continue;
    }
    AnalyzeCondInst(block, function_id, pc, EndClass::Branch,
                    IR::Condition{guard.IrPred(), guard.negated});
    return AnalysisState::Branch;
}

} // namespace Shader::Maxwell::Flow
