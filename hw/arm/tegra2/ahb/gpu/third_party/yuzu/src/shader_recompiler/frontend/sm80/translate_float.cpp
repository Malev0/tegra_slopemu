// SPDX-FileCopyrightText: Copyright 2026 tegra_slopemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Floating point instructions. After seriyounce's Sm80EmitFloat.cs.

#include <array>
#include <limits>
#include <numbers>

#include "shader_recompiler/frontend/maxwell/translate/impl/common_funcs.h"
#include "shader_recompiler/frontend/sm80/visitor.h"

namespace Shader::Sm80 {
namespace {
using Maxwell::BooleanOp;
using Maxwell::FPCompareOp;

IR::F32 RoundMode(IR::IREmitter& ir, const IR::F32& value, int mode) {
    switch (mode) {
    case 0:
        return IR::F32{ir.FPRoundEven(value)};
    case 1:
        return IR::F32{ir.FPFloor(value)};
    case 2:
        return IR::F32{ir.FPCeil(value)};
    default:
        return IR::F32{ir.FPTrunc(value)};
    }
}

/// Unpacks a register holding two halves with a swizzle: 0 both halves, 1 an F32 used
/// for both, 2 the low half twice, 3 the high half twice.
std::array<IR::F32, 2> HalfUnpack(IR::IREmitter& ir, const IR::U32& value, int swizzle) {
    if (swizzle == 1) {
        const IR::F32 f{ir.BitCast<IR::F32>(value)};
        return {f, f};
    }
    const IR::Value halves{ir.UnpackHalf2x16(value)};
    const IR::F32 lo{ir.CompositeExtract(halves, 0)};
    const IR::F32 hi{ir.CompositeExtract(halves, 1)};
    switch (swizzle) {
    case 2:
        return {lo, lo};
    case 3:
        return {hi, hi};
    default:
        return {lo, hi};
    }
}
} // Anonymous namespace

// The FP16 fragment layout follows the PTX mma.m16n8k8 and mma.m16n8k16
// tables. Like Lichii's software expansion, use F32 FMA and round to F16
// after each group of eight products.
void Visitor::HMMA() {
    const int mode{inst.Field(72, 24)};
    const int depth{mode == 0 ? 8 : 16};
    const int a{inst.SrcA()};
    const int b{inst.SrcB()};
    const int c{inst.SrcC()};
    const int dst{inst.Dest()};
    if (env.ShaderStage() != Stage::Compute || inst.Pred() != PT || inst.PredInv() ||
        (mode != 0 && mode != 8) || inst.Field(40, 24) != 0 ||
        inst.Field(96, 9) != 0 || inst.Field(126, 2) != 0 ||
        a % (depth / 4) != 0 || a + depth / 4 > RZ ||
        b % (depth / 8) != 0 || b + depth / 8 > RZ ||
        (c != RZ && (c % 2 != 0 || c + 2 > RZ)) || dst % 2 != 0 || dst + 2 > RZ) {
        Unsupported("FP16 matrix multiply mode");
    }

    // Each lane produces two adjacent columns in rows lane/4 and lane/4 + 8.
    // For A, a group of four lanes shares a row. For B, it shares a column.
    const IR::U32 lane{ir.LaneId()};
    const IR::U32 a_group{ir.BitwiseAnd(lane, Imm(0x1c))};
    const IR::U32 b_group{ir.ShiftLeftLogical(ir.BitwiseAnd(lane, Imm(3)), Imm(3))};
    const auto gather{[&](int reg, const IR::U32& src_lane) {
        return HalfUnpack(ir, ir.ShuffleIndex(R(reg), src_lane, Imm(31), Imm(0)), 0);
    }};
    std::array<std::array<IR::F32, 2>, 2> acc{
        HalfUnpack(ir, R(c), 0), HalfUnpack(ir, R(c == RZ ? RZ : c + 1), 0)};

    for (int tile = 0; tile < depth / 8; ++tile) {
        for (int pair = 0; pair < 4; ++pair) {
            const IR::U32 a_lane{ir.BitwiseOr(a_group, Imm(pair))};
            const IR::U32 b_lane{ir.BitwiseOr(b_group, Imm(pair))};
            const std::array a_rows{
                gather(a + tile * 2, a_lane), gather(a + tile * 2 + 1, a_lane)};
            const std::array b_columns{
                gather(b + tile, b_lane), gather(b + tile, ir.BitwiseOr(b_lane, Imm(4)))};
            for (size_t row = 0; row < acc.size(); ++row) {
                for (size_t col = 0; col < acc[row].size(); ++col) {
                    for (size_t half = 0; half < a_rows[row].size(); ++half) {
                        acc[row][col] =
                            IR::F32{ir.FPFma(a_rows[row][half], b_columns[col][half], acc[row][col])};
                    }
                }
            }
        }
        for (size_t row = 0; row < acc.size(); ++row) {
            const IR::U32 packed{ir.PackHalf2x16(ir.CompositeConstruct(acc[row][0], acc[row][1]))};
            if (tile + 1 == depth / 8) {
                SetR(dst + static_cast<int>(row), packed);
            } else {
                acc[row] = HalfUnpack(ir, packed, 0);
            }
        }
    }
}

// FADD/FMUL/FFMA: saturate at bit 77. Rounding (78-79), FTZ (80) and FMZ/DNZ (76) are left to
// the host.

void Visitor::FADD() {
    const IR::F32 res{ir.FPAdd(FSrcA(), FSrcB())};
    SetRF(inst.Dest(), Saturate(res, inst.Bit(77)));
}

void Visitor::FMUL() {
    IR::F32 res{ir.FPMul(FSrcA(), FSrcB())};
    // Bits 84-86 scale the result by a power of two: D8, D4, D2, none (4), M2, M4, M8
    const int scale{inst.Field(84, 3)};
    if (scale != 0 && scale != 4) {
        static constexpr std::array<f32, 8> factors{1.0f, 1.0f / 8, 1.0f / 4, 1.0f / 2,
                                                    1.0f, 2.0f,     4.0f,     8.0f};
        res = IR::F32{ir.FPMul(res, ImmF(factors[scale]))};
    }
    SetRF(inst.Dest(), Saturate(res, inst.Bit(77)));
}

void Visitor::FFMA() {
    auto [b, c] = Src12();
    IR::F32 src1{ir.BitCast<IR::F32>(b)};
    IR::F32 src2{ir.BitCast<IR::F32>(c)};
    // Modifiers of slot B (62 abs, 63 neg, none for immediates) and of C (74 abs, 75 neg)
    const bool slot_b_imm{SlotBIsImm()};
    const bool neg_b{!slot_b_imm && inst.Bit(63)};
    const bool abs_b{!slot_b_imm && inst.Bit(62)};
    const bool neg_c{inst.Bit(75)};
    const bool abs_c{inst.Bit(74)};
    if (SwapsBC()) {
        src1 = FAbsNeg(src1, abs_c, neg_c);
        src2 = FAbsNeg(src2, abs_b, neg_b);
    } else {
        src1 = FAbsNeg(src1, abs_b, neg_b);
        src2 = FAbsNeg(src2, abs_c, neg_c);
    }
    const IR::F32 res{ir.FPFma(FSrcA(), src1, src2)};
    SetRF(inst.Dest(), Saturate(res, inst.Bit(77)));
}

// HADD2/HMUL2/HFMA2: A with negate 72, absolute 73 and swizzle 74-75; register, uniform and
// constant B with swizzle 60-61, absolute 62 and negate 63; register C (fp16) with swizzle 81-82,
// absolute 83 and negate 84. Immediates hold two halves. Saturate 77, F32 output 78.
void Visitor::HALF_BINARY(bool is_add, bool is_fma) {
    if (inst.Bit(85)) {
        Unsupported("BF16");
    }
    const Form form{GetForm()};
    const auto read_b_slot{[&](bool modifiers) {
        const IR::U32 raw{SlotB()};
        if (SlotBIsImm()) {
            return HalfUnpack(ir, raw, 0);
        }
        auto halves{HalfUnpack(ir, raw, inst.Field(60, 2))};
        if (modifiers) {
            for (auto& h : halves) {
                h = FAbsNeg(h, inst.Bit(62), inst.Bit(63));
            }
        }
        return halves;
    }};
    const auto read_c_reg{[&] {
        auto halves{HalfUnpack(ir, R(inst.SrcC()), inst.Field(81, 2))};
        for (auto& h : halves) {
            h = FAbsNeg(h, inst.Bit(83), inst.Bit(84));
        }
        return halves;
    }};
    const bool f32_output{inst.Bit(78)};
    const bool sat{inst.Bit(77)};

    if (is_fma) {
        // Moving constants with HFMA2.MMA Rd, -RZ, RZ, imm: 0 * 0 + C is exactly C
        const bool zero_product{inst.SrcA() == RZ &&
                                ((!SwapsBC() && form == Form::RegReg && inst.SrcB() == RZ) ||
                                 (SwapsBC() && inst.SrcC() == RZ))};
        if (zero_product && !sat && !f32_output) {
            if (SwapsBC() && SlotBIsImm()) {
                SetR(inst.Dest(), Imm(inst.Imm32()));
                return;
            }
            if (!SwapsBC() && inst.Field(81, 2) == 0 && !inst.Bit(83) && !inst.Bit(84)) {
                SetR(inst.Dest(), R(inst.SrcC()));
                return;
            }
        }
    }

    std::array<IR::F32, 2> a{HalfUnpack(ir, R(inst.SrcA()), inst.Field(74, 2))};
    for (auto& h : a) {
        h = FAbsNeg(h, inst.Bit(73), inst.Bit(72));
    }
    std::array<IR::F32, 2> b;
    std::array<IR::F32, 2> c;
    if (is_fma) {
        if (SwapsBC()) {
            // Second source in C (register), third in slot B
            b = read_c_reg();
            c = read_b_slot(true);
        } else {
            b = read_b_slot(true);
            c = read_c_reg();
        }
    } else {
        b = read_b_slot(true);
    }
    std::array<IR::F32, 2> res;
    for (size_t i = 0; i < 2; ++i) {
        if (is_fma) {
            res[i] = IR::F32{ir.FPFma(a[i], b[i], c[i])};
        } else if (is_add) {
            res[i] = IR::F32{ir.FPAdd(a[i], b[i])};
        } else {
            res[i] = IR::F32{ir.FPMul(a[i], b[i])};
        }
        res[i] = Saturate(res[i], sat);
    }
    if (f32_output) {
        SetRF(inst.Dest(), res[0]);
    } else {
        SetR(inst.Dest(), ir.PackHalf2x16(ir.CompositeConstruct(res[0], res[1])));
    }
}

/// FSWZADD: per-lane add/subtract within a quad. A at 24, B at 64, the operation of each quad
/// lane at 32-39.
void Visitor::FSWZADD() {
    const int ops{inst.Field(32, 8)};
    u32 mask{};
    for (int lane = 0; lane < 4; ++lane) {
        const int lane_op{(ops >> ((3 - lane) * 2)) & 3};
        mask |= static_cast<u32>(lane_op == 1 || lane_op == 2 ? lane_op ^ 3 : lane_op)
                << (lane * 2);
    }
    SetRF(inst.Dest(), ir.FSwizzleAdd(RF(inst.SrcA()), RF(inst.Field(64, 8)), Imm(mask)));
}

void Visitor::FMNMX() {
    const IR::F32 a{FSrcA()};
    const IR::F32 b{FSrcB()};
    const IR::U1 is_min{PredSrc(87, 90)};
    SetRF(inst.Dest(), IR::F32{ir.Select(is_min, ir.FPMin(a, b), ir.FPMax(a, b))});
}

void Visitor::HMNMX2() {
    const bool register_form{inst.Opcode() == 0x240};
    if ((register_form ? inst.Field(40, 20) != 0 : inst.Field(32, 6) != 0) ||
        inst.Field(64, 8) != 0 || (inst.Field(76, 11) & ~(1 << 5)) != 0 || inst.Bit(91)) {
        Unsupported("packed min/max mode");
    }
    const auto a{HalfUnpack(ir, R(inst.SrcA()), inst.Field(74, 2))};
    const auto b{HalfUnpack(ir, SlotB(), inst.Field(60, 2))};
    const IR::U1 is_min{PredSrc(87, 90)};
    std::array<IR::F32, 2> result;
    for (size_t i = 0; i < result.size(); ++i) {
        const IR::F32 lhs{FAbsNeg(a[i], inst.Bit(73), inst.Bit(72))};
        const IR::F32 rhs{FAbsNeg(b[i], inst.Bit(62), inst.Bit(63))};
        result[i] = IR::F32{ir.Select(is_min, ir.FPMin(lhs, rhs), ir.FPMax(lhs, rhs))};
        if (inst.Bit(81)) {
            const IR::U1 has_nan{ir.LogicalOr(ir.FPIsNan(lhs), ir.FPIsNan(rhs))};
            result[i] = IR::F32{ir.Select(has_nan, ImmF(std::numeric_limits<float>::quiet_NaN()),
                                           result[i])};
        }
    }
    SetR(inst.Dest(), ir.PackHalf2x16(ir.CompositeConstruct(result[0], result[1])));
}

void Visitor::FSEL() {
    SetRF(inst.Dest(), IR::F32{ir.Select(PredSrc(87, 90), FSrcA(), FSrcB())});
}

void Visitor::FSET() {
    const IR::U1 cmp{Maxwell::FloatingPointCompare(ir, FSrcA(), FSrcB(),
                                                   static_cast<FPCompareOp>(inst.Field(76, 4)))};
    const IR::U1 res{Maxwell::PredicateCombine(ir, cmp, PredSrc(87, 90),
                                               static_cast<BooleanOp>(inst.Field(74, 2)))};
    // Volta and later always produce 1.0 or 0.0 (.BF)
    SetRF(inst.Dest(), IR::F32{ir.Select(res, ImmF(1.0f), ImmF(0.0f))});
}

void Visitor::FSETP() {
    const IR::U1 cmp{Maxwell::FloatingPointCompare(ir, FSrcA(), FSrcB(),
                                                   static_cast<FPCompareOp>(inst.Field(76, 4)))};
    const BooleanOp bop{static_cast<BooleanOp>(inst.Field(74, 2))};
    const IR::U1 pred{PredSrc(87, 90)};
    SetP(inst.Field(81, 3), Maxwell::PredicateCombine(ir, cmp, pred, bop));
    SetP(inst.Field(84, 3), Maxwell::PredicateCombine(ir, ir.LogicalNot(cmp), pred, bop));
}

void Visitor::MUFU() {
    if (inst.Bit(73)) {
        Unsupported("F16 operation");
    }
    const IR::F32 src{FSrcB()};
    constexpr f32 two_pi{2.0f * std::numbers::pi_v<f32>};
    IR::F32 res;
    switch (inst.Field(74, 6)) {
    case 0: // Volta and later take the sine/cosine input in revolutions
        res = ir.FPCos(IR::F32{ir.FPMul(src, ImmF(two_pi))});
        break;
    case 1:
        res = ir.FPSin(IR::F32{ir.FPMul(src, ImmF(two_pi))});
        break;
    case 2:
        res = ir.FPExp2(src);
        break;
    case 3:
        res = ir.FPLog2(src);
        break;
    case 4:
        res = IR::F32{ir.FPRecip(src)};
        break;
    case 5:
        res = IR::F32{ir.FPRecipSqrt(src)};
        break;
    case 8:
        res = ir.FPSqrt(src);
        break;
    case 9: {
        // tanh(x) = 1 - 2 / (exp(2x) + 1); exp2 saturates to 0 or infinity at the ends
        const IR::F32 exp2x{ir.FPExp2(IR::F32{ir.FPMul(src, ImmF(2.0f * std::numbers::log2e_v<f32>))})};
        const IR::F32 denom{ir.FPAdd(exp2x, ImmF(1.0f))};
        res = IR::F32{ir.FPAdd(ImmF(1.0f), ir.FPMul(ImmF(-2.0f), ir.FPRecip(denom)))};
        break;
    }
    default:
        Unsupported("function");
    }
    SetRF(inst.Dest(), res);
}

void Visitor::FRND() {
    if (inst.Field(75, 2) != 2 || inst.Field(84, 2) != 2) {
        Unsupported("64-bit or 16-bit operation");
    }
    SetRF(inst.Dest(), RoundMode(ir, FSrcB(), inst.Field(78, 2)));
}

void Visitor::F2I() {
    // Destination size at 75-76, source size at 84-85, signed destination at 72
    const int dst_size{inst.Field(75, 2)};
    const int src_size{inst.Field(84, 2)};
    if (dst_size > 2 || (src_size != 1 && src_size != 2)) {
        Unsupported("64-bit float conversion");
    }
    IR::F32 src{RoundMode(ir, src_size == 1 ? HalfSrcB() : FSrcB(), inst.Field(78, 2))};
    const bool is_signed{inst.Bit(72)};
    if (!is_signed) {
        // Negative float to uint conversion is undefined on the host
        src = IR::F32{ir.FPMax(src, ImmF(0.0f))};
    }
    IR::U32 res{ir.ConvertFToI(32, is_signed, src)};
    if (dst_size < 2) {
        const int bits{8 << dst_size};
        res = is_signed ? ir.SClamp(res, Imm(static_cast<u32>(-(1 << (bits - 1)))),
                                    Imm(static_cast<u32>((1 << (bits - 1)) - 1)))
                        : ir.UClamp(res, Imm(0), Imm((1u << bits) - 1));
    }
    SetR(inst.Dest(), res);
}

void Visitor::I2F() {
    // Destination size at 75-76, source size at 84-85 (log2 of bytes), byte/half select at
    // 60-61, signed source at 74
    const int src_size{inst.Field(84, 2)};
    const int dst_size{inst.Field(75, 2)};
    if ((dst_size != 1 && dst_size != 2) || src_size > 2) {
        Unsupported("64-bit conversion");
    }
    const bool is_signed{inst.Bit(74)};
    IR::U32 src{SlotB()};
    if (src_size < 2) {
        const u32 bits{8u << src_size};
        src = ir.BitFieldExtract(src, Imm(static_cast<u32>(inst.Field(60, 2)) * bits), Imm(bits),
                                 is_signed);
    }
    const IR::F32 res{ir.ConvertIToF(32, 32, is_signed, src)};
    if (dst_size == 1) {
        SetR(inst.Dest(), ir.PackHalf2x16(ir.CompositeConstruct(res, ImmF(0.0f))));
    } else {
        SetRF(inst.Dest(), res);
    }
}

/// I2FP.F32.S32/U32, signed source at bit 74
void Visitor::I2FP() {
    SetRF(inst.Dest(), IR::F32{ir.ConvertIToF(32, 32, inst.Bit(74), SlotB())});
}

/// Slot B as one FP16 value: the high half with bit 60 (.H1), absolute 62 and negate 63.
IR::F32 Visitor::HalfSrcB() {
    if (SlotBIsImm()) {
        return HalfUnpack(ir, SlotB(), 0)[0];
    }
    const size_t half{inst.Bit(60) ? 1U : 0U};
    return FAbsNeg(HalfUnpack(ir, SlotB(), 0)[half], inst.Bit(62), inst.Bit(63));
}

void Visitor::F2F() {
    const int dst_size{inst.Field(75, 2)};
    const int src_size{inst.Field(84, 2)};
    if (dst_size == 1 && src_size == 2) {
        // F32 to F16, in the low half
        SetR(inst.Dest(),
             ir.PackHalf2x16(ir.CompositeConstruct(FSrcB(), ImmF(0.0f))));
    } else if (dst_size == 2 && src_size == 1) {
        // One half to F32
        SetRF(inst.Dest(), HalfSrcB());
    } else if (dst_size == 2 && src_size == 2) {
        SetRF(inst.Dest(), FSrcB());
    } else {
        Unsupported("size");
    }
}

/// Packed FP16 comparisons share the operand swizzles and sign modifiers.
std::pair<IR::U1, IR::U1> Visitor::CompareHalves() {
    std::array<IR::F32, 2> a{HalfUnpack(ir, R(inst.SrcA()), inst.Field(74, 2))};
    for (auto& h : a) {
        h = FAbsNeg(h, inst.Bit(73), inst.Bit(72));
    }
    std::array<IR::F32, 2> b;
    if (SlotBIsImm()) {
        b = HalfUnpack(ir, SlotB(), 0);
    } else {
        b = HalfUnpack(ir, SlotB(), inst.Field(60, 2));
        for (auto& h : b) {
            h = FAbsNeg(h, inst.Bit(62), inst.Bit(63));
        }
    }
    const FPCompareOp cmp_op{static_cast<FPCompareOp>(inst.Field(76, 4))};
    return {Maxwell::FloatingPointCompare(ir, a[0], b[0], cmp_op),
            Maxwell::FloatingPointCompare(ir, a[1], b[1], cmp_op)};
}

void Visitor::HSET2() {
    if (inst.Field(40, 20) != 0 || inst.Field(64, 5) != 0 || inst.Field(69, 2) > 2 ||
        inst.Field(80, 7) != 0 || inst.Bit(91)) {
        Unsupported("register comparison mode");
    }
    const auto [lo, hi]{CompareHalves()};
    const IR::U1 pred{PredSrc(87, 90)};
    const BooleanOp bop{static_cast<BooleanOp>(inst.Field(69, 2))};
    const u32 true_half{inst.Bit(71) ? 0x3c00U : 0xffffU};
    const IR::U32 low{ir.Select(Maxwell::PredicateCombine(ir, lo, pred, bop),
                              Imm(true_half), Imm(0))};
    const IR::U32 high{ir.Select(Maxwell::PredicateCombine(ir, hi, pred, bop),
                               Imm(true_half << 16), Imm(0))};
    SetR(inst.Dest(), ir.BitwiseOr(low, high));
}

void Visitor::HSETP2() {
    const BooleanOp bop{static_cast<BooleanOp>(inst.Field(69, 2))};
    const IR::U1 pred{PredSrc(87, 90)};
    auto [lo, hi]{CompareHalves()};
    if (inst.Bit(71)) {
        lo = ir.LogicalAnd(lo, hi);
        hi = ir.LogicalNot(lo);
    }
    SetP(inst.Field(81, 3), Maxwell::PredicateCombine(ir, lo, pred, bop));
    SetP(inst.Field(84, 3), Maxwell::PredicateCombine(ir, hi, pred, bop));
}

/// FCHK P, Ra, Rb: whether Ra / Rb needs the slow (IEEE) division path. The host's
/// division is precise enough, so the fast path is always taken.
void Visitor::FCHK() {
    SetP(inst.Field(81, 3), ir.Imm1(false));
}

/// F2FP.PACK_AB Rd, Ra, Rb: Ra goes to the high half, slot B to the low half. RELU (75)
/// clamps negative values to zero.
void Visitor::F2FP() {
    if (inst.Field(86, 2) != 0 || inst.Bit(78) || inst.SrcC() != RZ) {
        Unsupported("form");
    }
    IR::F32 high{RF(inst.SrcA())};
    IR::F32 low{ir.BitCast<IR::F32>(SlotB())};
    if (inst.Bit(75)) {
        high = IR::F32{ir.FPMax(high, ImmF(0.0f))};
        low = IR::F32{ir.FPMax(low, ImmF(0.0f))};
    }
    SetR(inst.Dest(), ir.PackHalf2x16(ir.CompositeConstruct(low, high)));
}

} // namespace Shader::Sm80
