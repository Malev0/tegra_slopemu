// SPDX-FileCopyrightText: Copyright 2026 tegra_slopemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// System registers, constants, attributes, memory and warp instructions. After seriyounce's
// Sm80EmitMisc.cs, with encodings checked against Mesa NAK's sm70_encode.rs.

#include <array>
#include <bit>
#include <optional>

#include "common/logging/log.h"
#include "shader_recompiler/frontend/sm80/visitor.h"

namespace Shader::Sm80 {
namespace {
/// Special registers, numbered as on Maxwell
IR::U32 ReadSpecialRegister(IR::IREmitter& ir, int sr) {
    switch (sr) {
    case 0: // SR_LANEID
        return ir.LaneId();
    case 17: // SR_INVOCATION_ID
        return ir.InvocationId();
    case 18: // SR_Y_DIRECTION
        return ir.BitCast<IR::U32>(ir.YDirection());
    case 19: // SR_THREAD_KILL
        return IR::U32{ir.Select(ir.IsHelperInvocation(), ir.Imm32(-1), ir.Imm32(0))};
    case 28: // SR_AFFINITY
        return ir.Imm32(0);
    case 29: // SR_INVOCATION_INFO
        return ir.InvocationInfo();
    case 30: // SR_WSCALEFACTOR_XY
    case 31: // SR_WSCALEFACTOR_Z
        return ir.Imm32(std::bit_cast<u32>(1.0f));
    case 32: { // SR_TID
        const IR::Value tid{ir.LocalInvocationId()};
        return ir.BitFieldInsert(ir.BitFieldInsert(IR::U32{ir.CompositeExtract(tid, 0)},
                                                   IR::U32{ir.CompositeExtract(tid, 1)},
                                                   ir.Imm32(16), ir.Imm32(8)),
                                 IR::U32{ir.CompositeExtract(tid, 2)}, ir.Imm32(26), ir.Imm32(6));
    }
    case 33:
        return ir.LocalInvocationIdX();
    case 34:
        return ir.LocalInvocationIdY();
    case 35:
        return ir.LocalInvocationIdZ();
    case 37:
        return ir.WorkgroupIdX();
    case 38:
        return ir.WorkgroupIdY();
    case 39:
        return ir.WorkgroupIdZ();
    case 56:
        return ir.SubgroupEqMask();
    case 57:
        return ir.SubgroupLtMask();
    case 58:
        return ir.SubgroupLeMask();
    case 59:
        return ir.SubgroupGtMask();
    case 60:
        return ir.SubgroupGeMask();
    case 0xff: // SRZ
        return ir.Imm32(0);
    default:
        LOG_WARNING(Shader, "(STUBBED) SM80 special register {}", sr);
        return ir.Imm32(0);
    }
}

s32 Imm24(const Inst& inst) {
    return inst.SField(40, 24);
}

int WordCount(int mem_type) {
    return mem_type == 5 ? 2 : mem_type == 6 ? 4 : 1;
}
} // Anonymous namespace

void Visitor::S2R() {
    if (const int sr{inst.Field(72, 8)}; sr >= 46 && sr < 54) {
        // Shared and local memory windows: LD could then reach those memories
        Unsupported("memory window register");
    }
    const IR::U32 value{ReadSpecialRegister(ir, inst.Field(72, 8))};
    if (op == Op::S2UR) {
        SetUR(inst.Field(16, 6), value);
    } else {
        SetR(inst.Dest(), value);
    }
}

void Visitor::CS2R() {
    const int sr{inst.Field(72, 8)};
    // CS2R reads SRZ (zero) or the clock
    const IR::U32 value{sr == 0xff || sr == 80 || sr == 81 ? Imm(0) : ReadSpecialRegister(ir, sr)};
    SetR(inst.Dest(), value);
    if (inst.Bit(80) && inst.Dest() != RZ) {
        SetR(inst.Dest() + 1, Imm(0));
    }
}

void Visitor::R2UR() {
    SetUR(inst.Field(16, 6), R(inst.SrcA()));
}

void Visitor::LDC() {
    // Size at 73-75 (U8, S8, U16, S16, B32, B64, B128), mode at 78-79, byte offset (signed 16
    // bits) at 38-53, bank at 54-58, index register at 24 (uniform for ULDC 0xabb)
    const int mem_type{inst.Field(73, 3)};
    const int mode{inst.Field(78, 2)};
    const bool uniform{op == Op::ULDC};
    if (mode != 0 || mem_type > 6) {
        Unsupported("mode or size");
    }
    if (inst.Bit(91) && !uniform) {
        Unsupported("bindless constant buffer");
    }
    const s32 offset{static_cast<s16>(inst.Field(38, 16))};
    const u32 slot{inst.CbufSlot()};
    IR::U32 base;
    bool dynamic{true};
    if (inst.Opcode() == 0xab9) {
        dynamic = false;
    } else if (inst.Opcode() == 0xabb) {
        dynamic = inst.Field(24, 6) != URZ;
        base = UR(inst.Field(24, 6));
    } else {
        dynamic = inst.SrcA() != RZ;
        base = R(inst.SrcA());
    }
    const auto address{[&](s32 extra) -> IR::U32 {
        if (!dynamic) {
            return Imm(static_cast<u32>(offset + extra));
        }
        return IR::U32{ir.IAdd(base, Imm(static_cast<u32>(offset + extra)))};
    }};
    const int dest{uniform ? inst.Field(16, 6) : inst.Dest()};
    const int limit{uniform ? URZ : RZ};
    if (mem_type < 4) {
        const IR::U32 value{
            ir.GetCbuf(Imm(slot), address(0), mem_type < 2 ? 8 : 16, (mem_type & 1) != 0)};
        uniform ? SetUR(dest, value) : SetR(dest, value);
        return;
    }
    for (int i = 0; i < WordCount(mem_type); ++i) {
        if (dest + i >= limit) {
            break;
        }
        const IR::U32 value{ir.GetCbuf(Imm(slot), address(i * 4))};
        uniform ? SetUR(dest + i, value) : SetR(dest + i, value);
    }
}

void Visitor::IPA() {
    // Attribute at 64-71 (words), location at 76-77, frequency at 78-79 (pass, constant,
    // state), offset register at 32-39. Volta and later have no PASS_MUL_W: the program
    // multiplies perspective inputs by the reciprocal of the interpolated W itself.
    if (inst.Opcode() != 0x326 || inst.Field(32, 8) != RZ) {
        Unsupported("interpolation at an offset");
    }
    const IR::Attribute attribute{static_cast<u64>(inst.Field(64, 8))};
    IR::F32 value{ir.GetAttribute(attribute)};
    if (IR::IsGeneric(attribute) && inst.Field(78, 2) == 0) {
        const ProgramHeader& sph{env.SPH()};
        const u32 attr_index{IR::GenericAttributeIndex(attribute)};
        const u32 element{static_cast<u32>(attribute) % 4};
        const std::array input_map{sph.ps.GenericInputMap(attr_index)};
        if (input_map[element] == PixelImap::Perspective) {
            value = IR::F32{ir.FPMul(value, ir.GetAttribute(IR::Attribute::PositionW))};
        }
    }
    SetRF(inst.Dest(), value);
}

void Visitor::ALD() {
    // Destination at 16, offset register at 24, vertex at 32, address at 40-49, count at
    // 74-75, patch 76, physical (indexed) 77, output 79
    if (inst.Opcode() != 0x321) {
        Unsupported("uniform register indexed form");
    }
    if (inst.Bit(79)) {
        Unsupported("output read");
    }
    const u32 offset{static_cast<u32>(inst.Field(40, 10))};
    const int count{inst.Field(74, 2) + 1};
    const bool patch{inst.Bit(76)};
    const IR::U32 vertex{R(inst.SrcB())};
    const int dest{inst.Dest()};
    if (!inst.Bit(77)) {
        for (int i = 0; i < count && dest + i < RZ; ++i) {
            if (patch) {
                SetRF(dest + i, ir.GetPatch(static_cast<IR::Patch>(offset / 4 + i)));
            } else {
                const IR::Attribute attr{static_cast<u64>(offset / 4 + i)};
                SetRF(dest + i, ir.GetAttribute(attr, vertex));
            }
        }
        return;
    }
    if (patch) {
        Unsupported("indexed patch read");
    }
    const IR::U32 index{R(inst.SrcA())};
    for (int i = 0; i < count && dest + i < RZ; ++i) {
        const IR::U32 address{i == 0 ? index : IR::U32{ir.IAdd(index, Imm(i * 4))}};
        SetRF(dest + i, ir.GetAttributeIndexed(address, vertex));
    }
}

void Visitor::AST() {
    // Data at 32, offset register at 24, vertex at 64, address at 40-49, count at 74-75,
    // patch 76, physical (indexed) 77
    if (inst.Opcode() != 0x322) {
        Unsupported("uniform register indexed form");
    }
    const u32 offset{static_cast<u32>(inst.Field(40, 10))};
    const int count{inst.Field(74, 2) + 1};
    const bool patch{inst.Bit(76)};
    if (offset == 0x5c && count == 1 && !inst.Bit(77)) {
        // Per-primitive shading rate (VPRS table index)
        return;
    }
    const IR::U32 vertex{R(inst.SrcC())};
    const int data{inst.SrcB()};
    if (!inst.Bit(77)) {
        for (int i = 0; i < count; ++i) {
            const IR::F32 value{RF(data + i > RZ ? RZ : data + i)};
            if (patch) {
                ir.SetPatch(static_cast<IR::Patch>(offset / 4 + i), value);
            } else {
                ir.SetAttribute(IR::Attribute{static_cast<u64>(offset / 4 + i)}, value, vertex);
            }
        }
        return;
    }
    if (patch) {
        Unsupported("indexed patch store");
    }
    const IR::U32 index{R(inst.SrcA())};
    for (int i = 0; i < count; ++i) {
        const IR::U32 address{i == 0 ? index : IR::U32{ir.IAdd(index, Imm(i * 4))}};
        ir.SetAttributeIndexed(address, RF(data + i > RZ ? RZ : data + i), vertex);
    }
}

void Visitor::ISBERD() {
    // Outside task and mesh programs ISBE loads only compute vertex offsets for ALD
    if (env.ShaderStage() == Stage::Compute) {
        Unsupported("in compute");
    }
    SetR(inst.Dest(), R(inst.SrcA()));
}

void Visitor::OUT_() {
    // Emit (78) and cut (79), stream in slot B
    const int out_type{inst.Field(78, 2)};
    const IR::U32 stream{SlotB()};
    if (out_type & 1) {
        ir.EmitVertex(stream);
    }
    if (out_type & 2) {
        ir.EndPrimitive(stream);
    }
    SetR(inst.Dest(), Imm(0));
}

void Visitor::EXIT() {
    if (env.ShaderStage() != Stage::Fragment) {
        return;
    }
    // Fragment outputs are in consecutive registers from R0, as on Maxwell
    const ProgramHeader sph{env.SPH()};
    int src_reg{0};
    for (u32 render_target = 0; render_target < 8; ++render_target) {
        if (!sph.ps.HasOutputComponents(render_target)) {
            continue;
        }
        const std::array<bool, 4> mask{sph.ps.EnabledOutputComponents(render_target)};
        for (u32 component = 0; component < 4; ++component) {
            if (mask[component]) {
                ir.SetFragColor(render_target, component, RF(src_reg));
            }
            ++src_reg;
        }
    }
    if (sph.ps.omap.sample_mask != 0) {
        ir.SetSampleMask(R(src_reg));
    }
    if (sph.ps.omap.depth != 0) {
        ir.SetFragDepth(RF(src_reg + 1));
    }
}

void Visitor::BAR() {
    if (env.ShaderStage() == Stage::Compute) {
        ir.Barrier();
    }
}

void Visitor::MEMBAR() {
    if (inst.Field(76, 3) == 0) {
        ir.WorkgroupMemoryBarrier();
    } else {
        ir.DeviceMemoryBarrier();
    }
}

void Visitor::LEPC() {
    SetR(inst.Dest(), Imm(index * INST_SIZE));
    if (inst.Dest() != RZ) {
        SetR(inst.Dest() + 1, Imm(0));
    }
}

/// A global address from a register (64-bit if the bit at @wide_bit is set), an optional uniform
/// register at @uniform_start (64-bit with bit 72) and the signed immediate at 40-63
IR::U64 Visitor::GlobalAddress64(int uniform_start, int wide_bit, bool has_uniform) {
    // Built as PackUint2x32(lo, hi) plus an immediate, the form the global memory to storage
    // buffer pass tracks back to the constant buffer holding the base address
    const int ra{inst.SrcA()};
    // In the 0x98x forms, bit 76 makes the uniform register a memory descriptor instead of an
    // address offset (NVDisasm prints no offset then)
    const bool is_descriptor{(inst.Opcode() & 0xff0) == 0x980 && inst.Bit(76)};
    const int ur{has_uniform && !is_descriptor ? inst.Field(uniform_start, 6) : URZ};
    const s32 offset{Imm24(inst)};
    if (ra == RZ && ur == URZ) {
        return ir.Imm64(static_cast<s64>(offset));
    }
    IR::U32 lo;
    IR::U32 hi;
    if (ra != RZ) {
        lo = R(ra);
        hi = inst.Bit(wide_bit) ? R(ra + 1) : Imm(0);
    }
    if (ur != URZ) {
        const IR::U32 ulo{UR(ur)};
        const IR::U32 uhi{inst.Bit(72) ? UR(ur + 1) : Imm(0)};
        if (ra == RZ) {
            lo = ulo;
            hi = uhi;
        } else {
            const IR::U32 sum{ir.IAdd(lo, ulo)};
            const IR::U32 carry{BoolToInt(ir.ILessThan(sum, ulo, false))};
            hi = IR::U32{ir.IAdd(IR::U32{ir.IAdd(hi, uhi)}, carry)};
            lo = sum;
        }
    }
    IR::U64 address{Pack64(lo, hi)};
    if (offset != 0) {
        address = IR::U64{ir.IAdd(address, ir.Imm64(static_cast<s64>(offset)))};
    }
    return address;
}

/// Also LD, the generic load. Shared and local memory are only reachable through it with
/// addresses based on the window special registers, which S2R rejects, so it is global here.
void Visitor::LDG() {
    if (inst.Opcode() == 0x980 && inst.Field(90, 2) != 3) {
        Unsupported("32-bit generic address");
    }
    const int mem_type{inst.Field(73, 3)};
    if (mem_type > 6) {
        Unsupported("size");
    }
    const bool has_uniform{(inst.Opcode() >> 8) == 0x9};
    const IR::U64 address{GlobalAddress64(32, has_uniform ? 90 : 72, has_uniform)};
    std::optional<IR::U1> load_pred;
    if (has_uniform && (inst.Field(64, 3) != 0 || inst.Bit(67))) {
        // Reversed predicate source: 7 - field, negated by 67
        load_pred = P(7 - inst.Field(64, 3), inst.Bit(67));
    }
    const auto guard{[&](const IR::U32& value) {
        return load_pred ? IR::U32{ir.Select(*load_pred, value, Imm(0))} : value;
    }};
    const int dest{inst.Dest()};
    switch (mem_type) {
    case 0:
        SetR(dest, guard(ir.LoadGlobalU8(address)));
        return;
    case 1:
        SetR(dest, guard(ir.LoadGlobalS8(address)));
        return;
    case 2:
        SetR(dest, guard(ir.LoadGlobalU16(address)));
        return;
    case 3:
        SetR(dest, guard(ir.LoadGlobalS16(address)));
        return;
    case 4:
        SetR(dest, guard(ir.LoadGlobal32(address)));
        return;
    default: {
        const int count{WordCount(mem_type)};
        const IR::Value vector{count == 2 ? ir.LoadGlobal64(address) : ir.LoadGlobal128(address)};
        for (int i = 0; i < count && dest + i < RZ; ++i) {
            SetR(dest + i, guard(IR::U32{ir.CompositeExtract(vector, static_cast<size_t>(i))}));
        }
        return;
    }
    }
}

// Load 8x8 half-word matrices from shared memory. The eight
// row addresses for each matrix come from eight different lanes.
void Visitor::LDSM() {
    const int size{inst.Field(72, 2)};
    const int count{1 << size};
    const int dst{inst.Dest()};
    const bool transpose{inst.Bit(78)};
    const bool has_uniform{inst.Bit(91)};
    const int uniform{inst.SrcB()};
    if (env.ShaderStage() != Stage::Compute || inst.Pred() != PT || inst.PredInv() ||
        size == 3 || (static_cast<u32>(inst.hi) & ~0x08004300U) != 0 ||
        (has_uniform ? uniform > URZ : uniform != 0) ||
        dst % count != 0 || dst + count > RZ) {
        Unsupported("matrix load mode");
    }
    IR::U32 row_address{R(inst.SrcA())};
    if (has_uniform && uniform != URZ) {
        row_address = IR::U32{ir.IAdd(row_address, UR(uniform))};
    }
    const IR::U32 lane{ir.LaneId()};
    const IR::U32 group{ir.ShiftRightLogical(lane, Imm(2))};
    const IR::U32 thread{ir.BitwiseAnd(lane, Imm(3))};
    const IR::U32 row{transpose ? IR::U32{ir.ShiftLeftLogical(thread, Imm(1))} : group};
    const IR::U32 column_bytes{transpose ? ir.ShiftLeftLogical(group, Imm(1))
                                        : ir.ShiftLeftLogical(thread, Imm(2))};
    const IR::U32 byte_offset{ir.IAdd(column_bytes, Imm(inst.SField(40, 24)))};
    const auto load{[&](int row_base, int bits) {
        const IR::U32 row_lane{ir.BitwiseOr(row, Imm(row_base))};
        const IR::U32 base{ir.ShuffleIndex(row_address, row_lane, Imm(31), Imm(0))};
        return IR::U32{ir.LoadShared(bits, false, ir.IAdd(base, byte_offset))};
    }};
    std::array<IR::U32, 4> loaded;
    for (int matrix = 0; matrix < count; ++matrix) {
        if (transpose) {
            const IR::U32 lo{load(matrix * 8, 16)};
            const IR::U32 hi{load(matrix * 8 + 1, 16)};
            loaded[matrix] = IR::U32{ir.BitwiseOr(lo, ir.ShiftLeftLogical(hi, Imm(16)))};
        } else {
            loaded[matrix] = load(matrix * 8, 32);
        }
    }
    for (int matrix = 0; matrix < count; ++matrix) {
        SetR(dst + matrix, loaded[matrix]);
    }
}

void Visitor::LDGSTS(bool zero_copy) {
    // Match the 128-bit L2 promotion form used by the system shaders. Its
    // register pair, offsets and zero-fill predicate follow Lichii's decoder.
    const u32 encoding{static_cast<u32>(inst.hi)};
    const int src{inst.SrcA()};
    if (env.ShaderStage() != Stage::Compute || inst.Pred() != PT || inst.PredInv() ||
        (encoding & ~0x0780003fU) != 0x08101d40U || src % 2 != 0 || src + 1 >= RZ ||
        inst.Field(44, 4) != 0) {
        Unsupported("global-to-shared copy mode");
    }
    const IR::U32 shared{ir.IAdd(R(inst.Dest()), Imm(inst.SField(44, 20)))};
    if (zero_copy || (inst.Field(87, 3) == PT && inst.Bit(90))) {
        const IR::U32 zero{Imm(0)};
        ir.WriteShared(128, shared, ir.CompositeConstruct(zero, zero, zero, zero));
        return;
    }
    IR::U64 global{Pack64(R(src), R(src + 1))};
    const s32 offset{inst.SField(32, 12)};
    if (offset != 0) {
        global = IR::U64{ir.IAdd(global, ir.Imm64(static_cast<s64>(offset)))};
    }
    ir.WriteShared(128, shared, ir.LoadGlobal128(global));
}

/// Also ST, the generic store: see LDG
void Visitor::STG() {
    if (inst.Opcode() == 0x985 && inst.Field(90, 2) != 3) {
        Unsupported("32-bit generic address");
    }
    const int mem_type{inst.Field(73, 3)};
    if (mem_type > 6) {
        Unsupported("size");
    }
    const bool has_uniform{(inst.Opcode() >> 8) == 0x9};
    const IR::U64 address{GlobalAddress64(64, has_uniform ? 90 : 72, has_uniform)};
    const int data{inst.SrcB()};
    const auto reg{[&](int i) { return data + i >= RZ ? Imm(0) : R(data + i); }};
    switch (mem_type) {
    case 0:
        return ir.WriteGlobalU8(address, reg(0));
    case 1:
        return ir.WriteGlobalS8(address, reg(0));
    case 2:
        return ir.WriteGlobalU16(address, reg(0));
    case 3:
        return ir.WriteGlobalS16(address, reg(0));
    case 4:
        return ir.WriteGlobal32(address, reg(0));
    case 5:
        return ir.WriteGlobal64(address, ir.CompositeConstruct(reg(0), reg(1)));
    default:
        return ir.WriteGlobal128(address, ir.CompositeConstruct(reg(0), reg(1), reg(2), reg(3)));
    }
}

namespace {
/// Atomic operations (AtomOp): add, min, max, inc, dec, and, or, xor, exch. Types (AtomSize):
/// U32, S32, U64, F32, F16x2, S64.
std::optional<IR::U32> GlobalAtomic(IR::IREmitter& ir, int op, int type, const IR::U64& address,
                                    const IR::U32& value) {
    if (type == 3 && op == 0) {
        return IR::U32{ir.BitCast<IR::U32>(
            ir.GlobalAtomicF32Add(address, ir.BitCast<IR::F32>(value)))};
    }
    if (type != 0 && type != 1) {
        return std::nullopt;
    }
    const bool is_signed{type == 1};
    switch (op) {
    case 0:
        return IR::U32{ir.GlobalAtomicIAdd(address, value)};
    case 1:
        return IR::U32{ir.GlobalAtomicIMin(address, value, is_signed)};
    case 2:
        return IR::U32{ir.GlobalAtomicIMax(address, value, is_signed)};
    case 3:
        return ir.GlobalAtomicInc(address, value);
    case 4:
        return ir.GlobalAtomicDec(address, value);
    case 5:
        return IR::U32{ir.GlobalAtomicAnd(address, value)};
    case 6:
        return IR::U32{ir.GlobalAtomicOr(address, value)};
    case 7:
        return IR::U32{ir.GlobalAtomicXor(address, value)};
    case 8:
        return IR::U32{ir.GlobalAtomicExchange(address, value)};
    default:
        return std::nullopt;
    }
}

std::optional<IR::U32> SharedAtomic(IR::IREmitter& ir, int op, int type, const IR::U32& offset,
                                    const IR::U32& value) {
    if (type != 0 && type != 1) {
        return std::nullopt;
    }
    const bool is_signed{type == 1};
    switch (op) {
    case 0:
        return ir.SharedAtomicIAdd(offset, value);
    case 1:
        return ir.SharedAtomicIMin(offset, value, is_signed);
    case 2:
        return ir.SharedAtomicIMax(offset, value, is_signed);
    case 3:
        return ir.SharedAtomicInc(offset, value);
    case 4:
        return ir.SharedAtomicDec(offset, value);
    case 5:
        return ir.SharedAtomicAnd(offset, value);
    case 6:
        return ir.SharedAtomicOr(offset, value);
    case 7:
        return ir.SharedAtomicXor(offset, value);
    case 8:
        return IR::U32{ir.SharedAtomicExchange(offset, value)};
    default:
        return std::nullopt;
    }
}
} // Anonymous namespace

/// 0x38a is ATOM, with a generic address; see LDG
void Visitor::ATOMG() {
    if (inst.Opcode() == 0x3a9) {
        Unsupported("compare and swap");
    }
    const IR::U64 address{GlobalAddress64(64, inst.Opcode() == 0x9a8 ? 90 : 72,
                                          inst.Opcode() == 0x9a8)};
    const auto res{
        GlobalAtomic(ir, inst.Field(87, 4), inst.Field(73, 3), address, R(inst.SrcB()))};
    if (!res) {
        Unsupported("operation or type");
    }
    SetR(inst.Dest(), *res);
}

/// Global reduction without a result: uniform register at 64 if bit 91 is set (then the 64-bit
/// flag of the register is 90), operation at 87-89, type at 73-75
void Visitor::RED() {
    // The uniform register of 0x98e is always a memory descriptor
    const bool has_uniform{inst.Bit(91) && inst.Opcode() != 0x98e};
    const int wide_bit{inst.Bit(91) ? 90 : 72};
    const IR::U64 address{GlobalAddress64(64, wide_bit, has_uniform)};
    if (!GlobalAtomic(ir, inst.Field(87, 3), inst.Field(73, 3), address, R(inst.SrcB()))) {
        Unsupported("operation or type");
    }
}

/// A shared or local address without the immediate: a register, scaled by the stride at 78-79
/// for shared memory (x1, x4, x8, x16), plus a uniform register for the 0x9xx forms
IR::U32 Visitor::LocalAddress(int uniform_start, bool shared) {
    IR::U32 address{R(inst.SrcA())};
    const int stride{shared ? inst.Field(78, 2) : 0};
    if (stride != 0) {
        address = IR::U32{ir.ShiftLeftLogical(address, Imm(static_cast<u32>(stride + 1)))};
    }
    if ((inst.Opcode() >> 8) == 0x9) {
        const int ur{inst.Field(uniform_start, 6)};
        if (ur != URZ) {
            address = IR::U32{ir.IAdd(address, UR(ur))};
        }
    }
    return address;
}

void Visitor::ATOMS() {
    if (inst.Opcode() == 0x38d) {
        Unsupported("compare and swap");
    }
    const IR::U32 offset{
        ir.IAdd(LocalAddress(64, true), Imm(static_cast<u32>(Imm24(inst))))};
    const auto res{SharedAtomic(ir, inst.Field(87, 4), inst.Field(73, 3), offset, R(inst.SrcB()))};
    if (!res) {
        Unsupported("operation or type");
    }
    SetR(inst.Dest(), *res);
}

void Visitor::LocalLoad(bool shared) {
    const int size{inst.Field(73, 3)};
    if (size > 6) {
        Unsupported("size");
    }
    const IR::U32 offset{
        ir.IAdd(LocalAddress(32, shared), Imm(static_cast<u32>(Imm24(inst))))};
    const int dest{inst.Dest()};
    if (shared) {
        static constexpr int bit_sizes[]{8, 8, 16, 16, 32, 64, 128};
        const IR::Value value{ir.LoadShared(bit_sizes[size], size == 1 || size == 3, offset)};
        if (size <= 4) {
            SetR(dest, IR::U32{value});
            return;
        }
        for (int i = 0; i < WordCount(size) && dest + i < RZ; ++i) {
            SetR(dest + i, IR::U32{ir.CompositeExtract(value, static_cast<size_t>(i))});
        }
        return;
    }
    const IR::U32 word_offset{ir.ShiftRightArithmetic(offset, Imm(2))};
    if (size < 4) {
        const IR::U32 bit{ir.ShiftLeftLogical(ir.BitwiseAnd(offset, Imm(3)), Imm(3))};
        SetR(dest, ir.BitFieldExtract(ir.LoadLocal(word_offset), bit, Imm(size < 2 ? 8 : 16),
                                      size == 1 || size == 3));
        return;
    }
    for (int i = 0; i < WordCount(size) && dest + i < RZ; ++i) {
        SetR(dest + i, ir.LoadLocal(IR::U32{ir.IAdd(word_offset, Imm(i))}));
    }
}

void Visitor::LocalStore(bool shared) {
    const int size{inst.Field(73, 3)};
    if (size > 6) {
        Unsupported("size");
    }
    const IR::U32 offset{
        ir.IAdd(LocalAddress(64, shared), Imm(static_cast<u32>(Imm24(inst))))};
    const int data{inst.SrcB()};
    const auto reg{[&](int i) { return data + i >= RZ ? Imm(0) : R(data + i); }};
    if (shared) {
        static constexpr int bit_sizes[]{8, 8, 16, 16, 32, 64, 128};
        switch (size) {
        case 5:
            ir.WriteShared(64, offset, ir.CompositeConstruct(reg(0), reg(1)));
            break;
        case 6:
            ir.WriteShared(128, offset, ir.CompositeConstruct(reg(0), reg(1), reg(2), reg(3)));
            break;
        default:
            ir.WriteShared(bit_sizes[size], offset, reg(0));
            break;
        }
        return;
    }
    const IR::U32 word_offset{ir.ShiftRightArithmetic(offset, Imm(2))};
    if (size < 4) {
        const IR::U32 bit{ir.ShiftLeftLogical(ir.BitwiseAnd(offset, Imm(3)), Imm(3))};
        ir.WriteLocal(word_offset, ir.BitFieldInsert(ir.LoadLocal(word_offset), reg(0), bit,
                                                     Imm(size < 2 ? 8 : 16)));
        return;
    }
    for (int i = 0; i < WordCount(size); ++i) {
        ir.WriteLocal(IR::U32{ir.IAdd(word_offset, Imm(i))}, reg(i));
    }
}

void Visitor::VOTE() {
    const IR::U1 pred{PredSrc(87, 90)};
    IR::U1 vote;
    switch (inst.Field(72, 2)) {
    case 0:
        vote = ir.VoteAll(pred);
        break;
    case 1:
        vote = ir.VoteAny(pred);
        break;
    default:
        vote = ir.VoteEqual(pred);
        break;
    }
    const IR::U32 ballot{ir.SubgroupBallot(pred)};
    if (op == Op::VOTEU) {
        SetUP(inst.Field(81, 3), vote);
        SetUR(inst.Field(16, 6), ballot);
    } else {
        SetP(inst.Field(81, 3), vote);
        SetR(inst.Dest(), ballot);
    }
}

void Visitor::SHFL() {
    // Lane in a register (32) or immediate (53-57), clamp/segment mask in a register (64) or
    // immediate (40-52), selected by the opcode form. Mode at 58-59: IDX, UP, DOWN, BFLY
    const int form{inst.Opcode() >> 8};
    const bool lane_imm{form == 0x9 || form == 0xf};
    const bool mask_imm{form == 0x5 || form == 0xf};
    const IR::U32 value{R(inst.SrcA())};
    const IR::U32 lane{lane_imm ? Imm(static_cast<u32>(inst.Field(53, 5))) : R(inst.SrcB())};
    const IR::U32 mask{mask_imm ? Imm(static_cast<u32>(inst.Field(40, 13))) : R(inst.SrcC())};
    const IR::U32 clamp{ir.BitFieldExtract(mask, Imm(0), Imm(5))};
    const IR::U32 seg_mask{ir.BitFieldExtract(mask, Imm(8), Imm(5))};
    IR::U32 result;
    switch (inst.Field(58, 2)) {
    case 0:
        result = ir.ShuffleIndex(value, lane, clamp, seg_mask);
        break;
    case 1:
        result = ir.ShuffleUp(value, lane, clamp, seg_mask);
        break;
    case 2:
        result = ir.ShuffleDown(value, lane, clamp, seg_mask);
        break;
    default:
        result = ir.ShuffleButterfly(value, lane, clamp, seg_mask);
        break;
    }
    SetP(inst.Field(81, 3), ir.GetInBoundsFromOp(result));
    SetR(inst.Dest(), result);
}

/// MATCH.ANY/ALL: compares a 32-bit (or 64-bit with bit 73) value across the active lanes
void Visitor::MATCH() {
    const bool is64{inst.Bit(73)};
    const bool is_any{inst.Bit(79)};
    const IR::U32 low{R(inst.SrcA())};
    const IR::U32 high{is64 && inst.SrcA() != RZ ? R(inst.SrcA() + 1) : Imm(0)};
    const IR::U32 active{ir.SubgroupBallot(ir.Imm1(true))};
    IR::U32 equal_mask{Imm(0)};
    for (u32 lane = 0; lane < 32; ++lane) {
        const IR::U32 lane_low{ir.ShuffleIndex(low, Imm(lane), Imm(0x1f), Imm(0))};
        IR::U1 equal{ir.IEqual(lane_low, low)};
        if (is64) {
            const IR::U32 lane_high{ir.ShuffleIndex(high, Imm(lane), Imm(0x1f), Imm(0))};
            equal = ir.LogicalAnd(equal, ir.IEqual(lane_high, high));
        }
        equal_mask = ir.BitwiseOr(equal_mask, IR::U32{ir.Select(equal, Imm(1u << lane), Imm(0))});
    }
    equal_mask = ir.BitwiseAnd(equal_mask, active);
    if (is_any) {
        SetR(inst.Dest(), equal_mask);
        return;
    }
    const IR::U1 all_equal{ir.IEqual(equal_mask, active)};
    SetR(inst.Dest(), IR::U32{ir.Select(all_equal, active, Imm(0))});
    SetP(inst.Field(80, 3), all_equal);
}

/// REDUX: warp reduction into a uniform register, operation at 78-80 (and, or, xor, sum, min,
/// max), signed min/max at 73
void Visitor::REDUX() {
    const int redux_op{inst.Field(78, 3)};
    const bool is_signed{inst.Bit(73)};
    if (redux_op > 5) {
        Unsupported("operation");
    }
    const IR::U32 value{R(inst.SrcA())};
    const IR::U32 active{ir.SubgroupBallot(ir.Imm1(true))};
    IR::U32 result;
    switch (redux_op) {
    case 0:
        result = Imm(0xffffffff);
        break;
    case 4:
        result = Imm(is_signed ? 0x7fffffffu : 0xffffffffu);
        break;
    case 5:
        result = Imm(is_signed ? 0x80000000u : 0u);
        break;
    default:
        result = Imm(0);
        break;
    }
    for (u32 lane = 0; lane < 32; ++lane) {
        const IR::U32 lane_value{ir.ShuffleIndex(value, Imm(lane), Imm(0x1f), Imm(0))};
        IR::U32 combined;
        switch (redux_op) {
        case 0:
            combined = ir.BitwiseAnd(result, lane_value);
            break;
        case 1:
            combined = ir.BitwiseOr(result, lane_value);
            break;
        case 2:
            combined = ir.BitwiseXor(result, lane_value);
            break;
        case 3:
            combined = IR::U32{ir.IAdd(result, lane_value)};
            break;
        case 4:
            combined = ir.IMin(result, lane_value, is_signed);
            break;
        default:
            combined = ir.IMax(result, lane_value, is_signed);
            break;
        }
        const IR::U1 is_active{ir.INotEqual(ir.BitwiseAnd(active, Imm(1u << lane)), Imm(0))};
        result = IR::U32{ir.Select(is_active, combined, result)};
    }
    SetUR(inst.Field(16, 6), result);
}

/// UP2UR URd, URa, mask: inserts UP0-UP6 masked by the immediate (0x883) or uniform register
/// (0xc83) at 32 into the byte of URa selected at 76-77
void Visitor::UP2UR() {
    const u32 shift{static_cast<u32>(inst.Field(76, 2)) * 8};
    const IR::U32 mask{inst.Opcode() == 0xc83 ? UR(inst.UniformSrcB()) : Imm(inst.Imm32())};
    IR::U32 insert{Imm(0)};
    for (int i = 0; i < 7; ++i) {
        insert = ir.BitwiseOr(insert, IR::U32{ir.Select(UP(i), Imm(1u << (i + shift)), Imm(0))});
    }
    const IR::U32 mask_shifted{ir.ShiftLeftLogical(ir.BitwiseAnd(mask, Imm(0xff)), Imm(shift))};
    const IR::U32 masked{ir.BitwiseAnd(UR(inst.Field(24, 6)), ir.BitwiseNot(mask_shifted))};
    SetUR(inst.Field(16, 6), ir.BitwiseOr(masked, ir.BitwiseAnd(insert, mask_shifted)));
}

} // namespace Shader::Sm80
