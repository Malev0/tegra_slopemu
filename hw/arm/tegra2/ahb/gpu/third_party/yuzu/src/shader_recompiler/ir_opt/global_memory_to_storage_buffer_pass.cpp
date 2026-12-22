// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include "common/alignment.h"
#include "common/flat_set.h"
#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/breadth_first_search.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/value.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/ir_opt/passes.h"

namespace Shader::Optimization {
namespace {
/// Address in constant buffers to the storage buffer descriptor
struct StorageBufferAddr {
    auto operator<=>(const StorageBufferAddr&) const noexcept = default;

    u32 index;
    u32 offset;
};

/// A load whose pointer is one of two: storage_buffer of the instruction if the condition holds,
/// and this other one if not
struct Alternative {
    IR::U1 condition;
    StorageBufferAddr storage_buffer;
};

/// Block iterator to a global memory instruction and the storage buffer it uses
struct StorageInst {
    StorageBufferAddr storage_buffer;
    IR::Inst* inst;
    IR::Block* block;
    std::optional<Alternative> alternative{};
};

/// Bias towards a certain range of constant buffers when looking for storage buffers
struct Bias {
    u32 index;
    u32 offset_begin;
    u32 offset_end;
    u32 alignment;
};

using StorageBufferSet = Common::FlatSet<StorageBufferAddr, std::less<StorageBufferAddr>>;
using StorageInstVector = std::vector<StorageInst>;
using StorageWritesSet = Common::FlatSet<StorageBufferAddr, std::less<StorageBufferAddr>>;

struct StorageInfo {
    StorageBufferSet set;
    StorageInstVector to_replace;
    StorageWritesSet writes;
};

/// Returns true when the instruction is a global memory instruction
bool IsGlobalMemory(const IR::Inst& inst) {
    switch (inst.GetOpcode()) {
    case IR::Opcode::LoadGlobalS8:
    case IR::Opcode::LoadGlobalU8:
    case IR::Opcode::LoadGlobalS16:
    case IR::Opcode::LoadGlobalU16:
    case IR::Opcode::LoadGlobal32:
    case IR::Opcode::LoadGlobal64:
    case IR::Opcode::LoadGlobal128:
    case IR::Opcode::WriteGlobalS8:
    case IR::Opcode::WriteGlobalU8:
    case IR::Opcode::WriteGlobalS16:
    case IR::Opcode::WriteGlobalU16:
    case IR::Opcode::WriteGlobal32:
    case IR::Opcode::WriteGlobal64:
    case IR::Opcode::WriteGlobal128:
    case IR::Opcode::GlobalAtomicIAdd32:
    case IR::Opcode::GlobalAtomicSMin32:
    case IR::Opcode::GlobalAtomicUMin32:
    case IR::Opcode::GlobalAtomicSMax32:
    case IR::Opcode::GlobalAtomicUMax32:
    case IR::Opcode::GlobalAtomicInc32:
    case IR::Opcode::GlobalAtomicDec32:
    case IR::Opcode::GlobalAtomicAnd32:
    case IR::Opcode::GlobalAtomicOr32:
    case IR::Opcode::GlobalAtomicXor32:
    case IR::Opcode::GlobalAtomicExchange32:
    case IR::Opcode::GlobalAtomicIAdd64:
    case IR::Opcode::GlobalAtomicSMin64:
    case IR::Opcode::GlobalAtomicUMin64:
    case IR::Opcode::GlobalAtomicSMax64:
    case IR::Opcode::GlobalAtomicUMax64:
    case IR::Opcode::GlobalAtomicAnd64:
    case IR::Opcode::GlobalAtomicOr64:
    case IR::Opcode::GlobalAtomicXor64:
    case IR::Opcode::GlobalAtomicExchange64:
    case IR::Opcode::GlobalAtomicIAdd32x2:
    case IR::Opcode::GlobalAtomicSMin32x2:
    case IR::Opcode::GlobalAtomicUMin32x2:
    case IR::Opcode::GlobalAtomicSMax32x2:
    case IR::Opcode::GlobalAtomicUMax32x2:
    case IR::Opcode::GlobalAtomicAnd32x2:
    case IR::Opcode::GlobalAtomicOr32x2:
    case IR::Opcode::GlobalAtomicXor32x2:
    case IR::Opcode::GlobalAtomicExchange32x2:
    case IR::Opcode::GlobalAtomicAddF32:
    case IR::Opcode::GlobalAtomicAddF16x2:
    case IR::Opcode::GlobalAtomicAddF32x2:
    case IR::Opcode::GlobalAtomicMinF16x2:
    case IR::Opcode::GlobalAtomicMinF32x2:
    case IR::Opcode::GlobalAtomicMaxF16x2:
    case IR::Opcode::GlobalAtomicMaxF32x2:
        return true;
    default:
        return false;
    }
}

/// Returns true when the instruction is a global memory instruction
bool IsGlobalMemoryWrite(const IR::Inst& inst) {
    switch (inst.GetOpcode()) {
    case IR::Opcode::WriteGlobalS8:
    case IR::Opcode::WriteGlobalU8:
    case IR::Opcode::WriteGlobalS16:
    case IR::Opcode::WriteGlobalU16:
    case IR::Opcode::WriteGlobal32:
    case IR::Opcode::WriteGlobal64:
    case IR::Opcode::WriteGlobal128:
    case IR::Opcode::GlobalAtomicIAdd32:
    case IR::Opcode::GlobalAtomicSMin32:
    case IR::Opcode::GlobalAtomicUMin32:
    case IR::Opcode::GlobalAtomicSMax32:
    case IR::Opcode::GlobalAtomicUMax32:
    case IR::Opcode::GlobalAtomicInc32:
    case IR::Opcode::GlobalAtomicDec32:
    case IR::Opcode::GlobalAtomicAnd32:
    case IR::Opcode::GlobalAtomicOr32:
    case IR::Opcode::GlobalAtomicXor32:
    case IR::Opcode::GlobalAtomicExchange32:
    case IR::Opcode::GlobalAtomicIAdd64:
    case IR::Opcode::GlobalAtomicSMin64:
    case IR::Opcode::GlobalAtomicUMin64:
    case IR::Opcode::GlobalAtomicSMax64:
    case IR::Opcode::GlobalAtomicUMax64:
    case IR::Opcode::GlobalAtomicAnd64:
    case IR::Opcode::GlobalAtomicOr64:
    case IR::Opcode::GlobalAtomicXor64:
    case IR::Opcode::GlobalAtomicExchange64:
    case IR::Opcode::GlobalAtomicIAdd32x2:
    case IR::Opcode::GlobalAtomicSMin32x2:
    case IR::Opcode::GlobalAtomicUMin32x2:
    case IR::Opcode::GlobalAtomicSMax32x2:
    case IR::Opcode::GlobalAtomicUMax32x2:
    case IR::Opcode::GlobalAtomicAnd32x2:
    case IR::Opcode::GlobalAtomicOr32x2:
    case IR::Opcode::GlobalAtomicXor32x2:
    case IR::Opcode::GlobalAtomicExchange32x2:
    case IR::Opcode::GlobalAtomicAddF32:
    case IR::Opcode::GlobalAtomicAddF16x2:
    case IR::Opcode::GlobalAtomicAddF32x2:
    case IR::Opcode::GlobalAtomicMinF16x2:
    case IR::Opcode::GlobalAtomicMinF32x2:
    case IR::Opcode::GlobalAtomicMaxF16x2:
    case IR::Opcode::GlobalAtomicMaxF32x2:
        return true;
    default:
        return false;
    }
}

/// Converts a global memory opcode to its storage buffer equivalent
IR::Opcode GlobalToStorage(IR::Opcode opcode) {
    switch (opcode) {
    case IR::Opcode::LoadGlobalS8:
        return IR::Opcode::LoadStorageS8;
    case IR::Opcode::LoadGlobalU8:
        return IR::Opcode::LoadStorageU8;
    case IR::Opcode::LoadGlobalS16:
        return IR::Opcode::LoadStorageS16;
    case IR::Opcode::LoadGlobalU16:
        return IR::Opcode::LoadStorageU16;
    case IR::Opcode::LoadGlobal32:
        return IR::Opcode::LoadStorage32;
    case IR::Opcode::LoadGlobal64:
        return IR::Opcode::LoadStorage64;
    case IR::Opcode::LoadGlobal128:
        return IR::Opcode::LoadStorage128;
    case IR::Opcode::WriteGlobalS8:
        return IR::Opcode::WriteStorageS8;
    case IR::Opcode::WriteGlobalU8:
        return IR::Opcode::WriteStorageU8;
    case IR::Opcode::WriteGlobalS16:
        return IR::Opcode::WriteStorageS16;
    case IR::Opcode::WriteGlobalU16:
        return IR::Opcode::WriteStorageU16;
    case IR::Opcode::WriteGlobal32:
        return IR::Opcode::WriteStorage32;
    case IR::Opcode::WriteGlobal64:
        return IR::Opcode::WriteStorage64;
    case IR::Opcode::WriteGlobal128:
        return IR::Opcode::WriteStorage128;
    case IR::Opcode::GlobalAtomicIAdd32:
        return IR::Opcode::StorageAtomicIAdd32;
    case IR::Opcode::GlobalAtomicSMin32:
        return IR::Opcode::StorageAtomicSMin32;
    case IR::Opcode::GlobalAtomicUMin32:
        return IR::Opcode::StorageAtomicUMin32;
    case IR::Opcode::GlobalAtomicSMax32:
        return IR::Opcode::StorageAtomicSMax32;
    case IR::Opcode::GlobalAtomicUMax32:
        return IR::Opcode::StorageAtomicUMax32;
    case IR::Opcode::GlobalAtomicInc32:
        return IR::Opcode::StorageAtomicInc32;
    case IR::Opcode::GlobalAtomicDec32:
        return IR::Opcode::StorageAtomicDec32;
    case IR::Opcode::GlobalAtomicAnd32:
        return IR::Opcode::StorageAtomicAnd32;
    case IR::Opcode::GlobalAtomicOr32:
        return IR::Opcode::StorageAtomicOr32;
    case IR::Opcode::GlobalAtomicXor32:
        return IR::Opcode::StorageAtomicXor32;
    case IR::Opcode::GlobalAtomicExchange32:
        return IR::Opcode::StorageAtomicExchange32;
    case IR::Opcode::GlobalAtomicIAdd64:
        return IR::Opcode::StorageAtomicIAdd64;
    case IR::Opcode::GlobalAtomicSMin64:
        return IR::Opcode::StorageAtomicSMin64;
    case IR::Opcode::GlobalAtomicUMin64:
        return IR::Opcode::StorageAtomicUMin64;
    case IR::Opcode::GlobalAtomicSMax64:
        return IR::Opcode::StorageAtomicSMax64;
    case IR::Opcode::GlobalAtomicUMax64:
        return IR::Opcode::StorageAtomicUMax64;
    case IR::Opcode::GlobalAtomicAnd64:
        return IR::Opcode::StorageAtomicAnd64;
    case IR::Opcode::GlobalAtomicOr64:
        return IR::Opcode::StorageAtomicOr64;
    case IR::Opcode::GlobalAtomicXor64:
        return IR::Opcode::StorageAtomicXor64;
    case IR::Opcode::GlobalAtomicExchange64:
        return IR::Opcode::StorageAtomicExchange64;
    case IR::Opcode::GlobalAtomicIAdd32x2:
        return IR::Opcode::StorageAtomicIAdd32x2;
    case IR::Opcode::GlobalAtomicSMin32x2:
        return IR::Opcode::StorageAtomicSMin32x2;
    case IR::Opcode::GlobalAtomicUMin32x2:
        return IR::Opcode::StorageAtomicUMin32x2;
    case IR::Opcode::GlobalAtomicSMax32x2:
        return IR::Opcode::StorageAtomicSMax32x2;
    case IR::Opcode::GlobalAtomicUMax32x2:
        return IR::Opcode::StorageAtomicUMax32x2;
    case IR::Opcode::GlobalAtomicAnd32x2:
        return IR::Opcode::StorageAtomicAnd32x2;
    case IR::Opcode::GlobalAtomicOr32x2:
        return IR::Opcode::StorageAtomicOr32x2;
    case IR::Opcode::GlobalAtomicXor32x2:
        return IR::Opcode::StorageAtomicXor32x2;
    case IR::Opcode::GlobalAtomicExchange32x2:
        return IR::Opcode::StorageAtomicExchange32x2;
    case IR::Opcode::GlobalAtomicAddF32:
        return IR::Opcode::StorageAtomicAddF32;
    case IR::Opcode::GlobalAtomicAddF16x2:
        return IR::Opcode::StorageAtomicAddF16x2;
    case IR::Opcode::GlobalAtomicMinF16x2:
        return IR::Opcode::StorageAtomicMinF16x2;
    case IR::Opcode::GlobalAtomicMaxF16x2:
        return IR::Opcode::StorageAtomicMaxF16x2;
    case IR::Opcode::GlobalAtomicAddF32x2:
        return IR::Opcode::StorageAtomicAddF32x2;
    case IR::Opcode::GlobalAtomicMinF32x2:
        return IR::Opcode::StorageAtomicMinF32x2;
    case IR::Opcode::GlobalAtomicMaxF32x2:
        return IR::Opcode::StorageAtomicMaxF32x2;
    default:
        throw InvalidArgument("Invalid global memory opcode {}", opcode);
    }
}

/// Returns true when a storage buffer address satisfies a bias
bool MeetsBias(const StorageBufferAddr& storage_buffer, const Bias& bias) noexcept {
    return storage_buffer.index == bias.index && storage_buffer.offset >= bias.offset_begin &&
           storage_buffer.offset < bias.offset_end;
}

struct LowAddrInfo {
    IR::U32 value;
    s32 imm_offset;
};

/// Tries to track the first 32-bits of a global memory instruction
std::optional<LowAddrInfo> TrackLowAddress(IR::Inst* inst) {
    // The first argument is the low level GPU pointer to the global memory instruction
    const IR::Value addr{inst->Arg(0)};
    if (addr.IsImmediate()) {
        // Not much we can do if it's an immediate
        return std::nullopt;
    }
    // This address is expected to either be a PackUint2x32, a IAdd64, or a CompositeConstructU32x2
    IR::Inst* addr_inst{addr.InstRecursive()};
    s32 imm_offset{0};
    if (addr_inst->GetOpcode() == IR::Opcode::IAdd64) {
        // If it's an IAdd64, get the immediate offset it is applying and grab the address
        // instruction. This expects for the instruction to be canonicalized having the address on
        // the first argument and the immediate offset on the second one.
        const IR::U64 imm_offset_value{addr_inst->Arg(1)};
        if (!imm_offset_value.IsImmediate()) {
            return std::nullopt;
        }
        imm_offset = static_cast<s32>(static_cast<s64>(imm_offset_value.U64()));
        const IR::U64 iadd_addr{addr_inst->Arg(0)};
        if (iadd_addr.IsImmediate()) {
            return std::nullopt;
        }
        addr_inst = iadd_addr.InstRecursive();
    }
    // With IAdd64 handled, now PackUint2x32 is expected
    if (addr_inst->GetOpcode() == IR::Opcode::PackUint2x32) {
        // PackUint2x32 is expected to be generated from a vector
        const IR::Value vector{addr_inst->Arg(0)};
        if (vector.IsImmediate()) {
            return std::nullopt;
        }
        addr_inst = vector.InstRecursive();
    }
    // The vector is expected to be a CompositeConstructU32x2
    if (addr_inst->GetOpcode() != IR::Opcode::CompositeConstructU32x2) {
        return std::nullopt;
    }
    // Grab the first argument from the CompositeConstructU32x2, this is the low address.
    return LowAddrInfo{
        .value{IR::U32{addr_inst->Arg(0)}},
        .imm_offset = imm_offset,
    };
}

/// Tries to track the storage buffer address used by a global memory instruction
std::optional<StorageBufferAddr> Track(const IR::Value& value, const Bias* bias) {
    const auto pred{[bias](const IR::Inst* inst) -> std::optional<StorageBufferAddr> {
        if (inst->GetOpcode() != IR::Opcode::GetCbufU32 &&
            inst->GetOpcode() != IR::Opcode::GetCbufU32x2) {
            return std::nullopt;
        }
        const IR::Value index{inst->Arg(0)};
        const IR::Value offset{inst->Arg(1)};
        if (!index.IsImmediate()) {
            // Definitely not a storage buffer if it's read from a
            // non-immediate index
            return std::nullopt;
        }
        if (!offset.IsImmediate()) {
            // TODO: Support SSBO arrays
            return std::nullopt;
        }
        const StorageBufferAddr storage_buffer{
            .index = index.U32(),
            .offset = offset.U32(),
        };
        const u32 alignment{bias ? bias->alignment : 8U};
        if (!Common::IsAligned(storage_buffer.offset, alignment)) {
            // The SSBO pointer has to be aligned
            return std::nullopt;
        }
        if (bias && !MeetsBias(storage_buffer, *bias)) {
            // We have to blacklist some addresses in case we wrongly
            // point to them
            return std::nullopt;
        }
        return storage_buffer;
    }};
    return BreadthFirstSearch(value, pred);
}

/// A boolean value known to be true or false
struct Literal {
    const IR::Inst* inst;
    bool value;
};
using Literals = std::vector<Literal>;

/// A condition and the value it has where a block or a control flow edge is executed
struct Condition {
    IR::Value condition;
    bool value;
};
using Conditions = std::vector<Condition>;

/// Splits "condition is value" into what it says about single booleans
void AddLiterals(const IR::Value& condition, bool value, Literals& literals) {
    if (condition.IsImmediate()) {
        return;
    }
    const IR::Inst* const inst{condition.InstRecursive()};
    literals.push_back({inst, value});
    switch (inst->GetOpcode()) {
    case IR::Opcode::ConditionRef:
        AddLiterals(inst->Arg(0), value, literals);
        break;
    case IR::Opcode::LogicalNot:
        AddLiterals(inst->Arg(0), !value, literals);
        break;
    case IR::Opcode::LogicalAnd:
    case IR::Opcode::LogicalOr:
        if (value == (inst->GetOpcode() == IR::Opcode::LogicalAnd)) {
            AddLiterals(inst->Arg(0), value, literals);
            AddLiterals(inst->Arg(1), value, literals);
        }
        break;
    default:
        break;
    }
}

/// The value of a condition if the assumed literals decide it
std::optional<bool> Evaluate(const IR::Value& condition, const Literals& assumed) {
    if (condition.IsImmediate()) {
        return condition.U1();
    }
    const IR::Inst* const inst{condition.InstRecursive()};
    const auto it{std::ranges::find(assumed, inst, &Literal::inst)};
    if (it != assumed.end()) {
        return it->value;
    }
    switch (inst->GetOpcode()) {
    case IR::Opcode::ConditionRef:
        return Evaluate(inst->Arg(0), assumed);
    case IR::Opcode::LogicalNot: {
        const std::optional<bool> value{Evaluate(inst->Arg(0), assumed)};
        return value ? std::optional<bool>{!*value} : std::nullopt;
    }
    case IR::Opcode::LogicalAnd:
    case IR::Opcode::LogicalOr: {
        // The value that decides the result alone
        const bool decides{inst->GetOpcode() == IR::Opcode::LogicalOr};
        const std::optional<bool> lhs{Evaluate(inst->Arg(0), assumed)};
        const std::optional<bool> rhs{Evaluate(inst->Arg(1), assumed)};
        if (lhs == decides || rhs == decides) {
            return decides;
        }
        return lhs && rhs ? std::optional<bool>{!decides} : std::nullopt;
    }
    default:
        return std::nullopt;
    }
}

/// What is known to hold when a block or a control flow edge is executed
class Guards {
public:
    explicit Guards(const IR::Program& program) {
        std::vector<Conditions> stack{{}};
        const IR::Block* previous{};
        u32 order{};
        for (const IR::AbstractSyntaxNode& node : program.syntax_list) {
            switch (node.type) {
            case IR::AbstractSyntaxNode::Type::Block:
                previous = node.data.block;
                blocks.emplace(previous, BlockGuard{order++, stack.back()});
                for (const IR::Inst& inst : node.data.block->Instructions()) {
                    if (IR::IsPhi(inst)) {
                        phi_blocks.emplace(&inst, previous);
                    }
                }
                break;
            case IR::AbstractSyntaxNode::Type::If: {
                const auto& if_node{node.data.if_node};
                edges[{previous, if_node.merge}].push_back({if_node.cond, false});
                stack.push_back(stack.back());
                stack.back().push_back({if_node.cond, true});
                break;
            }
            case IR::AbstractSyntaxNode::Type::EndIf:
                stack.pop_back();
                break;
            case IR::AbstractSyntaxNode::Type::Break: {
                const auto& break_node{node.data.break_node};
                edges[{previous, break_node.merge}].push_back({break_node.cond, true});
                edges[{previous, break_node.skip}].push_back({break_node.cond, false});
                break;
            }
            default:
                break;
            }
        }
    }

    const IR::Block* BlockOf(const IR::Inst& phi) const {
        const auto it{phi_blocks.find(&phi)};
        return it != phi_blocks.end() ? it->second : nullptr;
    }

    /// The booleans that are known where the block is executed
    Literals Of(const IR::Block* block) const {
        Literals literals;
        if (const auto it{blocks.find(block)}; it != blocks.end()) {
            for (const Condition& condition : it->second.conditions) {
                AddLiterals(condition.condition, condition.value, literals);
            }
        }
        return literals;
    }

    /// Whether the edge can not have been taken if all of the assumptions hold
    bool Contradicts(const IR::Block* from, const IR::Block* to, const Literals& assumed) const {
        if (assumed.empty()) {
            return false;
        }
        const auto contradicts{[&assumed](const Conditions& conditions) {
            return std::ranges::any_of(conditions, [&assumed](const Condition& condition) {
                return Evaluate(condition.condition, assumed) == !condition.value;
            });
        }};
        const auto block{blocks.find(from)};
        const auto edge{edges.find({from, to})};
        return (block != blocks.end() && contradicts(block->second.conditions)) ||
               (edge != edges.end() && contradicts(edge->second));
    }

    bool IsBackEdge(const IR::Block* from, const IR::Block* to) const {
        const auto source{blocks.find(from)};
        const auto target{blocks.find(to)};
        return source == blocks.end() || target == blocks.end() ||
               source->second.order >= target->second.order;
    }

private:
    struct BlockGuard {
        u32 order;
        Conditions conditions;
    };

    std::map<const IR::Inst*, const IR::Block*> phi_blocks;
    std::map<const IR::Block*, BlockGuard> blocks;
    std::map<std::pair<const IR::Block*, const IR::Block*>, Conditions> edges;
};

/// Collects the constant buffer words that a 32-bit word of an address is a sum of. Offsets that
/// were multiplied, shifted, extended or loaded are not followed: they are no pointers.
struct PointerWords {
    PointerWords(const Guards& guards_, Literals assumed_, bool skip_increments_)
        : guards{guards_}, assumed{std::move(assumed_)}, skip_increments{skip_increments_} {}

    void Visit(const IR::Value& value, u32 word) {
        if (value.IsImmediate()) {
            return;
        }
        IR::Inst* const inst{value.InstRecursive()};
        const auto key{std::tuple{inst, word, assumed.empty()}};
        if (std::ranges::find(visited, key) != visited.end()) {
            return;
        }
        visited.push_back(key);
        switch (inst->GetOpcode()) {
        case IR::Opcode::GetCbufU32:
        case IR::Opcode::GetCbufU32x2:
            if (inst->Arg(0).IsImmediate() && inst->Arg(1).IsImmediate()) {
                const bool is_pair{inst->GetOpcode() == IR::Opcode::GetCbufU32x2};
                found.insert({
                    .index = inst->Arg(0).U32(),
                    .offset = inst->Arg(1).U32() + (is_pair ? word * 4 : 0),
                });
            }
            break;
        case IR::Opcode::CompositeConstructU32x2:
            Visit(inst->Arg(word), 0);
            break;
        case IR::Opcode::CompositeExtractU32x2:
            if (inst->Arg(1).IsImmediate()) {
                Visit(inst->Arg(0), inst->Arg(1).U32());
            }
            break;
        case IR::Opcode::PackUint2x32:
        case IR::Opcode::UnpackUint2x32:
        case IR::Opcode::ISub32:
        case IR::Opcode::ISub64:
            Visit(inst->Arg(0), word);
            break;
        case IR::Opcode::IAdd32:
        case IR::Opcode::IAdd64:
            VisitSum(*inst, word);
            break;
        case IR::Opcode::SelectU32:
        case IR::Opcode::SelectU64:
            Visit(inst->Arg(1), word);
            Visit(inst->Arg(2), word);
            break;
        case IR::Opcode::Phi:
            VisitPhi(*inst, word);
            break;
        default:
            break;
        }
    }

    /// A loop that advances a pointer adds a stride to it each time, and a 64-bit stride looks
    /// like a pointer. What is added to a value that the sum feeds back into is not the base.
    void VisitSum(IR::Inst& sum, u32 word) {
        const bool first{skip_increments && FeedsBack(sum.Arg(0), sum)};
        const bool second{skip_increments && FeedsBack(sum.Arg(1), sum)};
        if (first || !second) {
            Visit(sum.Arg(0), word);
        }
        if (second || !first) {
            Visit(sum.Arg(1), word);
        }
    }

    /// Whether the term is itself computed from the sum, through additions, selects and the phi
    /// edges that Visit would follow
    bool FeedsBack(const IR::Value& term, const IR::Inst& sum) const {
        std::vector<std::pair<const IR::Inst*, bool>> queue;
        std::set<std::pair<const IR::Inst*, bool>> seen;
        const auto push{[&](const IR::Value& value, bool assuming) {
            if (!value.IsImmediate() &&
                seen.emplace(value.InstRecursive(), assuming).second) {
                queue.emplace_back(value.InstRecursive(), assuming);
            }
        }};
        push(term, !assumed.empty());
        while (!queue.empty()) {
            const auto [inst, assuming]{queue.back()};
            queue.pop_back();
            if (inst == &sum) {
                return true;
            }
            switch (inst->GetOpcode()) {
            case IR::Opcode::CompositeConstructU32x2:
            case IR::Opcode::IAdd32:
            case IR::Opcode::IAdd64:
                push(inst->Arg(0), assuming);
                push(inst->Arg(1), assuming);
                break;
            case IR::Opcode::SelectU32:
            case IR::Opcode::SelectU64:
                push(inst->Arg(1), assuming);
                push(inst->Arg(2), assuming);
                break;
            case IR::Opcode::CompositeExtractU32x2:
            case IR::Opcode::PackUint2x32:
            case IR::Opcode::UnpackUint2x32:
            case IR::Opcode::ISub32:
            case IR::Opcode::ISub64:
                push(inst->Arg(0), assuming);
                break;
            case IR::Opcode::Phi: {
                const IR::Block* const block{guards.BlockOf(*inst)};
                for (size_t i = 0; i < inst->NumArgs(); ++i) {
                    const IR::Block* const predecessor{inst->PhiBlock(i)};
                    if (guards.IsBackEdge(predecessor, block)) {
                        push(inst->Arg(i), false);
                    } else if (!assuming ||
                               !guards.Contradicts(predecessor, block, assumed)) {
                        push(inst->Arg(i), assuming);
                    }
                }
                break;
            }
            default:
                break;
            }
        }
        return false;
    }

    /// Follows the incoming values that can reach an access that executes: compilers predicate the
    /// address computation and the access alike, so the value a register held when the predicate
    /// was false (some other pointer, or anything else) never gets to memory.
    void VisitPhi(IR::Inst& phi, u32 word) {
        const IR::Block* const block{guards.BlockOf(phi)};
        for (size_t i = 0; i < phi.NumArgs(); ++i) {
            const IR::Block* const predecessor{phi.PhiBlock(i)};
            if (guards.IsBackEdge(predecessor, block)) {
                // The value is from an earlier iteration, where the booleans may have differed
                Literals current;
                current.swap(assumed);
                Visit(phi.Arg(i), word);
                current.swap(assumed);
            } else if (!guards.Contradicts(predecessor, block, assumed)) {
                Visit(phi.Arg(i), word);
            }
        }
    }

    const Guards& guards;
    Literals assumed;
    bool skip_increments;
    StorageBufferSet found;
    std::vector<std::tuple<IR::Inst*, u32, bool>> visited;
};

/// The 64-bit pointers in constant buffers that an address can be based on: the low word has to
/// reach the low word of the address and the high word the high word. Compute drivers pass pointers
/// next to sizes and strides, so the first constant found is often not the pointer.
std::vector<StorageBufferAddr> FindPointers(const IR::Inst& inst, const Guards& guards,
                                            const IR::Block* block, bool skip_increments) {
    PointerWords low{guards, guards.Of(block), skip_increments};
    PointerWords high{guards, guards.Of(block), skip_increments};
    low.Visit(inst.Arg(0), 0);
    high.Visit(inst.Arg(0), 1);
    std::vector<StorageBufferAddr> pointers;
    for (const StorageBufferAddr& word : low.found) {
        if (Common::IsAligned(word.offset, 8U) &&
            high.found.contains({.index = word.index, .offset = word.offset + 4})) {
            pointers.push_back(word);
        }
    }
    return pointers;
}

/// The pointers that one word of an address can be based on, as far as one value goes
std::vector<StorageBufferAddr> PointersIn(const IR::Value& value,
                                          std::span<const StorageBufferAddr> pointers,
                                          const Guards& guards, const IR::Block* block) {
    PointerWords words{guards, guards.Of(block), true};
    words.Visit(value, 0);
    std::vector<StorageBufferAddr> result;
    for (const StorageBufferAddr& pointer : pointers) {
        if (words.found.contains(pointer)) {
            result.push_back(pointer);
        }
    }
    return result;
}

struct PointerSelect {
    IR::U1 condition;
    StorageBufferAddr if_true;
    StorageBufferAddr if_false;
};

/// Finds the select between two pointers that an address is computed from. Phis are not followed:
/// behind one the condition could be from another iteration than the address.
std::optional<PointerSelect> FindSelect(const IR::Value& value, u32 word,
                                        std::span<const StorageBufferAddr> pointers,
                                        const Guards& guards, const IR::Block* block) {
    if (value.IsImmediate()) {
        return std::nullopt;
    }
    const IR::Inst* const inst{value.InstRecursive()};
    const auto find{[&](const IR::Value& next, u32 next_word) {
        return FindSelect(next, next_word, pointers, guards, block);
    }};
    switch (inst->GetOpcode()) {
    case IR::Opcode::CompositeConstructU32x2:
        return find(inst->Arg(word), 0);
    case IR::Opcode::CompositeExtractU32x2:
        return inst->Arg(1).IsImmediate() ? find(inst->Arg(0), inst->Arg(1).U32()) : std::nullopt;
    case IR::Opcode::PackUint2x32:
    case IR::Opcode::UnpackUint2x32:
    case IR::Opcode::ISub32:
    case IR::Opcode::ISub64:
        return find(inst->Arg(0), word);
    case IR::Opcode::IAdd32:
    case IR::Opcode::IAdd64: {
        const bool first{!PointersIn(inst->Arg(0), pointers, guards, block).empty()};
        const bool second{!PointersIn(inst->Arg(1), pointers, guards, block).empty()};
        return first != second ? find(inst->Arg(first ? 0 : 1), word) : std::nullopt;
    }
    case IR::Opcode::SelectU32: {
        const auto if_true{PointersIn(inst->Arg(1), pointers, guards, block)};
        const auto if_false{PointersIn(inst->Arg(2), pointers, guards, block)};
        if (if_true.size() != 1 || if_false.size() != 1 || if_true[0] == if_false[0]) {
            return std::nullopt;
        }
        return PointerSelect{IR::U1{inst->Arg(0)}, if_true[0], if_false[0]};
    }
    default:
        return std::nullopt;
    }
}

/// Whether both loads of a pointer select can be made and one of the results picked
bool CanSelectLoad(const IR::Inst& inst) {
    switch (inst.GetOpcode()) {
    case IR::Opcode::LoadGlobalS8:
    case IR::Opcode::LoadGlobalU8:
    case IR::Opcode::LoadGlobalS16:
    case IR::Opcode::LoadGlobalU16:
    case IR::Opcode::LoadGlobal32:
        return true;
    default:
        return false;
    }
}

/// Collects the storage buffer used by a global memory instruction and the instruction itself
void CollectStorageBuffers(IR::Block& block, IR::Inst& inst, StorageInfo& info,
                           const Guards* compute_guards) {
    if (compute_guards) {
        std::vector<StorageBufferAddr> pointers{
            FindPointers(inst, *compute_guards, &block, false)};
        if (pointers.size() > 1) {
            pointers = FindPointers(inst, *compute_guards, &block, true);
        }
        if (pointers.empty()) {
            throw NotImplementedException("Global memory pointer not from a constant buffer");
        }
        std::optional<PointerSelect> select;
        if (pointers.size() == 2 && CanSelectLoad(inst)) {
            select = FindSelect(inst.Arg(0), 0, pointers, *compute_guards, &block);
        }
        if (pointers.size() > 1 && !select) {
            throw NotImplementedException("Global memory access through pointers {:#x} and {:#x}",
                                          pointers[0].offset, pointers[1].offset);
        }
        StorageInst storage_inst{
            .storage_buffer{select ? select->if_true : pointers[0]},
            .inst = &inst,
            .block = &block,
        };
        if (select) {
            storage_inst.alternative = Alternative{select->condition, select->if_false};
            info.set.insert(select->if_false);
        }
        if (IsGlobalMemoryWrite(inst)) {
            info.writes.insert(storage_inst.storage_buffer);
        }
        info.set.insert(storage_inst.storage_buffer);
        info.to_replace.push_back(storage_inst);
        return;
    }
    // NVN puts storage buffers in a specific range, we have to bias towards these addresses to
    // avoid getting false positives
    static constexpr Bias nvn_bias{
        .index = 0,
        .offset_begin = 0x110,
        .offset_end = 0x610,
        .alignment = 16,
    };
    // Track the low address of the instruction
    const std::optional<LowAddrInfo> low_addr_info{TrackLowAddress(&inst)};
    if (!low_addr_info) {
        // Failed to track the low address, use NVN fallbacks
        return;
    }
    // First try to find storage buffers in the NVN address
    const IR::U32 low_addr{low_addr_info->value};
    std::optional<StorageBufferAddr> storage_buffer{Track(low_addr, &nvn_bias)};
    if (!storage_buffer) {
        // If it fails, track without a bias
        storage_buffer = Track(low_addr, nullptr);
        if (!storage_buffer) {
            // If that also fails, use NVN fallbacks
            LOG_WARNING(Shader, "Storage buffer failed to track, using global memory fallbacks");
            return;
        }
        LOG_WARNING(Shader, "Storage buffer tracked without bias, index {} offset {}",
                    storage_buffer->index, storage_buffer->offset);
    }
    // Collect storage buffer and the instruction
    if (IsGlobalMemoryWrite(inst)) {
        info.writes.insert(*storage_buffer);
    }
    info.set.insert(*storage_buffer);
    info.to_replace.push_back(StorageInst{
        .storage_buffer{*storage_buffer},
        .inst = &inst,
        .block = &block,
    });
}

/// Returns the offset in indices (not bytes) for an equivalent storage instruction
IR::U32 StorageOffset(IR::Block& block, IR::Inst& inst, StorageBufferAddr buffer, u32 alignment) {
    IR::IREmitter ir{block, IR::Block::InstructionList::s_iterator_to(inst)};
    IR::U32 offset;
    if (const std::optional<LowAddrInfo> low_addr{TrackLowAddress(&inst)}) {
        offset = low_addr->value;
        if (low_addr->imm_offset != 0) {
            offset = ir.IAdd(offset, ir.Imm32(low_addr->imm_offset));
        }
    } else {
        offset = ir.UConvert(32, IR::U64{inst.Arg(0)});
    }
    // Subtract the least significant 32 bits from the guest offset. The result is the storage
    // buffer offset in bytes.
    IR::U32 low_cbuf{ir.GetCbuf(ir.Imm32(buffer.index), ir.Imm32(buffer.offset))};

    // Align the offset base to match the host alignment requirements
    low_cbuf = ir.BitwiseAnd(low_cbuf, ir.Imm32(~(alignment - 1U)));
    return ir.ISub(offset, low_cbuf);
}

/// Replace a global memory load instruction with its storage buffer equivalent
void ReplaceLoad(IR::Block& block, IR::Inst& inst, const IR::U32& storage_index,
                 const IR::U32& offset) {
    const IR::Opcode new_opcode{GlobalToStorage(inst.GetOpcode())};
    const auto it{IR::Block::InstructionList::s_iterator_to(inst)};
    const IR::Value value{&*block.PrependNewInst(it, new_opcode, {storage_index, offset})};
    inst.ReplaceUsesWith(value);
}

/// Replace a load through one of two pointers by a load from both buffers. The one that is not
/// meant reads its first bytes, which are always there.
void ReplaceSelectedLoad(IR::Block& block, IR::Inst& inst, const IR::U1& condition,
                         const IR::U32& index, const IR::U32& offset,
                         const IR::U32& other_index, const IR::U32& other_offset) {
    const IR::Opcode new_opcode{GlobalToStorage(inst.GetOpcode())};
    const auto it{IR::Block::InstructionList::s_iterator_to(inst)};
    IR::IREmitter ir{block, it};
    const IR::U32 zero{ir.Imm32(0)};
    const IR::U32 used{ir.Select(condition, offset, zero)};
    const IR::Value value{&*block.PrependNewInst(it, new_opcode, {index, used})};
    const IR::U32 other_used{ir.Select(condition, zero, other_offset)};
    const IR::Value other{&*block.PrependNewInst(it, new_opcode, {other_index, other_used})};
    inst.ReplaceUsesWith(ir.Select(condition, IR::U32{value}, IR::U32{other}));
}

/// Replace a global memory write instruction with its storage buffer equivalent
void ReplaceWrite(IR::Block& block, IR::Inst& inst, const IR::U32& storage_index,
                  const IR::U32& offset) {
    const IR::Opcode new_opcode{GlobalToStorage(inst.GetOpcode())};
    const auto it{IR::Block::InstructionList::s_iterator_to(inst)};
    block.PrependNewInst(it, new_opcode, {storage_index, offset, inst.Arg(1)});
    inst.Invalidate();
}

/// Replace an atomic operation on global memory instruction with its storage buffer equivalent
void ReplaceAtomic(IR::Block& block, IR::Inst& inst, const IR::U32& storage_index,
                   const IR::U32& offset) {
    const IR::Opcode new_opcode{GlobalToStorage(inst.GetOpcode())};
    const auto it{IR::Block::InstructionList::s_iterator_to(inst)};
    const IR::Value value{
        &*block.PrependNewInst(it, new_opcode, {storage_index, offset, inst.Arg(1)})};
    inst.ReplaceUsesWith(value);
}

/// Replace a global memory instruction with its storage buffer equivalent
void Replace(IR::Block& block, IR::Inst& inst, const IR::U32& storage_index,
             const IR::U32& offset) {
    switch (inst.GetOpcode()) {
    case IR::Opcode::LoadGlobalS8:
    case IR::Opcode::LoadGlobalU8:
    case IR::Opcode::LoadGlobalS16:
    case IR::Opcode::LoadGlobalU16:
    case IR::Opcode::LoadGlobal32:
    case IR::Opcode::LoadGlobal64:
    case IR::Opcode::LoadGlobal128:
        return ReplaceLoad(block, inst, storage_index, offset);
    case IR::Opcode::WriteGlobalS8:
    case IR::Opcode::WriteGlobalU8:
    case IR::Opcode::WriteGlobalS16:
    case IR::Opcode::WriteGlobalU16:
    case IR::Opcode::WriteGlobal32:
    case IR::Opcode::WriteGlobal64:
    case IR::Opcode::WriteGlobal128:
        return ReplaceWrite(block, inst, storage_index, offset);
    case IR::Opcode::GlobalAtomicIAdd32:
    case IR::Opcode::GlobalAtomicSMin32:
    case IR::Opcode::GlobalAtomicUMin32:
    case IR::Opcode::GlobalAtomicSMax32:
    case IR::Opcode::GlobalAtomicUMax32:
    case IR::Opcode::GlobalAtomicInc32:
    case IR::Opcode::GlobalAtomicDec32:
    case IR::Opcode::GlobalAtomicAnd32:
    case IR::Opcode::GlobalAtomicOr32:
    case IR::Opcode::GlobalAtomicXor32:
    case IR::Opcode::GlobalAtomicExchange32:
    case IR::Opcode::GlobalAtomicIAdd64:
    case IR::Opcode::GlobalAtomicSMin64:
    case IR::Opcode::GlobalAtomicUMin64:
    case IR::Opcode::GlobalAtomicSMax64:
    case IR::Opcode::GlobalAtomicUMax64:
    case IR::Opcode::GlobalAtomicAnd64:
    case IR::Opcode::GlobalAtomicOr64:
    case IR::Opcode::GlobalAtomicXor64:
    case IR::Opcode::GlobalAtomicExchange64:
    case IR::Opcode::GlobalAtomicIAdd32x2:
    case IR::Opcode::GlobalAtomicSMin32x2:
    case IR::Opcode::GlobalAtomicUMin32x2:
    case IR::Opcode::GlobalAtomicSMax32x2:
    case IR::Opcode::GlobalAtomicUMax32x2:
    case IR::Opcode::GlobalAtomicAnd32x2:
    case IR::Opcode::GlobalAtomicOr32x2:
    case IR::Opcode::GlobalAtomicXor32x2:
    case IR::Opcode::GlobalAtomicExchange32x2:
    case IR::Opcode::GlobalAtomicAddF32:
    case IR::Opcode::GlobalAtomicAddF16x2:
    case IR::Opcode::GlobalAtomicAddF32x2:
    case IR::Opcode::GlobalAtomicMinF16x2:
    case IR::Opcode::GlobalAtomicMinF32x2:
    case IR::Opcode::GlobalAtomicMaxF16x2:
    case IR::Opcode::GlobalAtomicMaxF32x2:
        return ReplaceAtomic(block, inst, storage_index, offset);
    default:
        throw InvalidArgument("Invalid global memory opcode {}", inst.GetOpcode());
    }
}
} // Anonymous namespace

void GlobalMemoryToStorageBufferPass(IR::Program& program, const HostTranslateInfo& host_info) {
    StorageInfo info;
    std::optional<Guards> guards;
    if (program.stage == Stage::Compute) {
        guards.emplace(program);
    }
    for (IR::Block* const block : program.post_order_blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            if (!IsGlobalMemory(inst)) {
                continue;
            }
            CollectStorageBuffers(*block, inst, info, guards ? &*guards : nullptr);
        }
    }
    for (const StorageBufferAddr& storage_buffer : info.set) {
        program.info.storage_buffers_descriptors.push_back({
            .cbuf_index = storage_buffer.index,
            .cbuf_offset = storage_buffer.offset,
            .count = 1,
            .is_written = info.writes.contains(storage_buffer),
        });
    }
    for (const StorageInst& storage_inst : info.to_replace) {
        const StorageBufferAddr storage_buffer{storage_inst.storage_buffer};
        const auto it{info.set.find(storage_inst.storage_buffer)};
        const IR::U32 index{IR::Value{static_cast<u32>(info.set.index_of(it))}};
        IR::Block* const block{storage_inst.block};
        IR::Inst* const inst{storage_inst.inst};
        const IR::U32 offset{
            StorageOffset(*block, *inst, storage_buffer, host_info.min_ssbo_alignment)};
        if (const auto& alternative{storage_inst.alternative}) {
            const auto other{info.set.find(alternative->storage_buffer)};
            const IR::U32 other_index{IR::Value{static_cast<u32>(info.set.index_of(other))}};
            const IR::U32 other_offset{StorageOffset(*block, *inst, alternative->storage_buffer,
                                                     host_info.min_ssbo_alignment)};
            ReplaceSelectedLoad(*block, *inst, alternative->condition, index, offset, other_index,
                                other_offset);
            continue;
        }
        Replace(*block, *inst, index, offset);
    }
}

template <typename Descriptors, typename Descriptor, typename Func>
static u32 Add(Descriptors& descriptors, const Descriptor& desc, Func&& pred) {
    // TODO: Handle arrays
    const auto it{std::ranges::find_if(descriptors, pred)};
    if (it != descriptors.end()) {
        return static_cast<u32>(std::distance(descriptors.begin(), it));
    }
    descriptors.push_back(desc);
    return static_cast<u32>(descriptors.size()) - 1;
}

void JoinStorageInfo(Info& base, Info& source) {
    auto& descriptors = base.storage_buffers_descriptors;
    for (auto& desc : source.storage_buffers_descriptors) {
        auto it{std::ranges::find_if(descriptors, [&desc](const auto& existing) {
            return desc.cbuf_index == existing.cbuf_index &&
                   desc.cbuf_offset == existing.cbuf_offset && desc.count == existing.count;
        })};
        if (it != descriptors.end()) {
            it->is_written |= desc.is_written;
            continue;
        }
        descriptors.push_back(desc);
    }
}

} // namespace Shader::Optimization
