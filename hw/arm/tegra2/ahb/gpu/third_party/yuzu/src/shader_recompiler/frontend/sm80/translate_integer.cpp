// SPDX-FileCopyrightText: Copyright 2026 tegra_slopemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Integer and predicate instructions. After seriyounce's Sm80EmitInteger.cs.
// Integer ALU instructions exist in a vector form (registers) and a uniform form (uniform
// registers and predicates, opcode bit 7 and bit 91 set).

#include "shader_recompiler/frontend/maxwell/translate/impl/common_funcs.h"
#include "shader_recompiler/frontend/sm80/visitor.h"

namespace Shader::Sm80 {
namespace {
using Maxwell::BooleanOp;
using Maxwell::CompareOp;

IR::U32 Negate(IR::IREmitter& ir, const IR::U32& value, bool negate, bool invert) {
    if (!negate) {
        return value;
    }
    return invert ? ir.BitwiseNot(value) : IR::U32{ir.INeg(value)};
}

IR::U1 ULess(IR::IREmitter& ir, const IR::U32& a, const IR::U32& b) {
    return ir.ILessThan(a, b, false);
}
} // Anonymous namespace

void Visitor::MOV() {
    // UMOV has a uniform destination and a uniform register or immediate source
    SetIntDest(IntSrcB());
}

void Visitor::IADD3() {
    const bool extended{inst.Bit(74)};
    IR::U32 a{IntSrcA()};
    auto [b, c] = IntSrc12();
    const bool slot_b_imm{SlotBIsImm()};
    const bool neg_slot_b{!slot_b_imm && inst.Bit(63)};
    const bool neg_c{inst.Bit(75)};
    const bool neg_b1{SwapsBC() ? neg_c : neg_slot_b};
    const bool neg_c1{SwapsBC() ? neg_slot_b : neg_c};
    // .X inverts instead of negating, so that the carry completes the two's complement of
    // the high word
    a = Negate(ir, a, inst.Bit(72), extended);
    b = Negate(ir, b, neg_b1, extended);
    c = Negate(ir, c, neg_c1, extended);

    const IR::U32 sum_ab{ir.IAdd(a, b)};
    const IR::U1 carry_ab{ULess(ir, sum_ab, a)};
    IR::U32 sum{ir.IAdd(sum_ab, c)};
    const IR::U1 carry_c{ULess(ir, sum, sum_ab)};
    IR::U1 carry_low{ir.LogicalXor(carry_ab, carry_c)};
    IR::U1 carry_high{ir.LogicalAnd(carry_ab, carry_c)};
    if (extended) {
        const IR::U1 carry_in0{IntPredSrc(87, 90)};
        const IR::U1 carry_in1{IntPredSrc(77, 80)};
        const IR::U32 sum0{ir.IAdd(sum, BoolToInt(carry_in0))};
        const IR::U1 carry0{ir.LogicalAnd(carry_in0, ULess(ir, sum0, sum))};
        const IR::U32 sum1{ir.IAdd(sum0, BoolToInt(carry_in1))};
        const IR::U1 carry1{ir.LogicalAnd(carry_in1, ULess(ir, sum1, sum0))};
        const IR::U1 extra{ir.LogicalOr(carry0, carry1)};
        carry_high = ir.LogicalOr(carry_high, ir.LogicalAnd(carry_low, extra));
        carry_low = ir.LogicalXor(carry_low, extra);
        sum = sum1;
    }
    SetIntPred(inst.Field(81, 3), carry_low);
    SetIntPred(inst.Field(84, 3), carry_high);
    SetIntDest(sum);
}

namespace {
/// The addend of IMAD and IMAD.HI is negated by bit 75 for register addends, by bit 63 when
/// it is in slot B (constant buffer or uniform register).
bool ImadNegC(const Inst& inst, Form form) {
    switch (form) {
    case Form::RegImm:
        return false;
    case Form::RegCbuf:
    case Form::RegUreg:
        return inst.Bit(63);
    default:
        return inst.Bit(75);
    }
}
} // Anonymous namespace

void Visitor::IMAD() {
    const IR::U32 a{IntSrcA()};
    auto [b, c] = IntSrc12();
    if (ImadNegC(inst, GetForm())) {
        c = IR::U32{ir.INeg(c)};
    }
    SetIntDest(IR::U32{ir.IAdd(ir.IMul(a, b), c)});
}

void Visitor::IMAD_HI() {
    const IR::U32 a{IntSrcA()};
    auto [b, c] = IntSrc12();
    if (ImadNegC(inst, GetForm())) {
        c = IR::U32{ir.INeg(c)};
    }
    const IR::U32 high{MulWide(a, b, inst.Bit(73)).second};
    SetIntDest(IR::U32{ir.IAdd(high, c)});
}

/// IMAD.WIDE: a 32x32 to 64-bit multiply added to a 64-bit register pair. The uniform form
/// (UIMAD.WIDE) has uniform registers in place of registers.
void Visitor::IMAD_WIDE() {
    const bool uniform{IsUniform()};
    const int zero{uniform ? URZ : RZ};
    const auto reg{[&](int r) { return uniform ? UR(r) : R(r); }};
    const auto high_of{[&](int r) { return r >= zero ? Imm(0) : reg(r + 1); }};
    const int src_c{uniform ? inst.Field(64, 6) : inst.SrcC()};
    const bool is_signed{inst.Bit(73)};
    const IR::U32 a{IntSrcA()};
    IR::U32 b;
    IR::U32 add_lo;
    IR::U32 add_hi;
    if (SwapsBC()) {
        // The 64-bit addend is an immediate (sign extended), a constant buffer pair or a
        // uniform register pair
        b = reg(src_c);
        switch (GetForm()) {
        case Form::RegImm:
            add_lo = Imm(inst.Imm32());
            add_hi = Imm(static_cast<s32>(inst.Imm32()) < 0 ? 0xffffffffu : 0u);
            break;
        case Form::RegCbuf:
            add_lo = Cbuf(inst.CbufSlot(), inst.CbufOffset());
            add_hi = Cbuf(inst.CbufSlot(), inst.CbufOffset() + 4);
            break;
        default:
            add_lo = UR(inst.UniformSrcB());
            add_hi = inst.UniformSrcB() >= URZ ? Imm(0) : UR(inst.UniformSrcB() + 1);
            break;
        }
    } else {
        b = IntSrcB();
        add_lo = reg(src_c);
        add_hi = high_of(src_c);
    }
    const auto [low, high] = MulWide(a, b, is_signed);
    const IR::U32 res_lo{ir.IAdd(low, add_lo)};
    const IR::U32 carry{BoolToInt(ULess(ir, res_lo, low))};
    const IR::U32 res_hi{ir.IAdd(IR::U32{ir.IAdd(high, add_hi)}, carry)};
    const int dest{uniform ? inst.Field(16, 6) : inst.Dest()};
    if (uniform) {
        SetUR(dest, res_lo);
        if (dest < URZ) {
            SetUR(dest + 1, res_hi);
        }
    } else {
        SetR(dest, res_lo);
        if (dest < RZ) {
            SetR(dest + 1, res_hi);
        }
    }
}

void Visitor::LOP3() {
    const IR::U32 a{IntSrcA()};
    const auto [b, c] = IntSrc12();
    const IR::U32 res{Maxwell::ApplyLUT(ir, a, b, c, static_cast<u64>(inst.Field(72, 8)))};
    // Predicate output: result != 0 combined with the predicate source (87-89, negated by 90)
    // using OR, or AND with .PAND (bit 80)
    const int pred_dest{inst.Field(81, 3)};
    if (pred_dest != PT) {
        const IR::U1 non_zero{ir.INotEqual(res, Imm(0))};
        const IR::U1 pred_src{IntPredSrc(87, 90)};
        SetIntPred(pred_dest, inst.Bit(80) ? ir.LogicalAnd(non_zero, pred_src)
                                           : ir.LogicalOr(non_zero, pred_src));
    }
    SetIntDest(res);
}

void Visitor::PLOP3() {
    const bool uniform{inst.Opcode() == 0x89c};
    const IR::U1 a{uniform ? UP(inst.Field(87, 3), inst.Bit(90)) : PredSrc(87, 90)};
    const IR::U1 b{uniform ? UP(inst.Field(77, 3), inst.Bit(80)) : PredSrc(77, 80)};
    const IR::U1 c{uniform || inst.Bit(67) ? UP(inst.Field(68, 3), inst.Bit(71))
                                           : PredSrc(68, 71)};
    const u64 lut0{static_cast<u64>(inst.Field(64, 3) | (inst.Field(72, 5) << 3))};
    const u64 lut1{static_cast<u64>(inst.Field(16, 8))};
    const IR::U32 ma{BoolToMask(a)};
    const IR::U32 mb{BoolToMask(b)};
    const IR::U32 mc{BoolToMask(c)};
    const IR::U1 res0{ir.INotEqual(Maxwell::ApplyLUT(ir, ma, mb, mc, lut0), Imm(0))};
    const IR::U1 res1{ir.INotEqual(Maxwell::ApplyLUT(ir, ma, mb, mc, lut1), Imm(0))};
    if (uniform) {
        SetUP(inst.Field(81, 3), res0);
        SetUP(inst.Field(84, 3), res1);
    } else {
        SetP(inst.Field(81, 3), res0);
        SetP(inst.Field(84, 3), res1);
    }
}

// Our name: a LOP3 whose only result is a predicate, the sign of the LUT's value. Shaders converted
// from Maxwell compute the overflow flag of an addition with it: LUT 0x42 of both addends and the
// sum is set when the addends have one sign and the sum the other.
void Visitor::LOP3_SIGN() {
    if (inst.Field(84, 3) != PT || inst.Field(87, 4) != 0 || inst.Bit(80)) {
        throw NotImplementedException("SM80 LOP3_SIGN modifiers");
    }
    const IR::U32 a{IntSrcA()};
    const auto [b, c] = IntSrc12();
    const IR::U32 res{Maxwell::ApplyLUT(ir, a, b, c, static_cast<u64>(inst.Field(72, 8)))};
    SetIntPred(inst.Field(81, 3), ir.ILessThan(res, Imm(0), true));
}

// Our name: PLOP3 with the sign of a register as its middle source. Shaders converted from Maxwell
// flip a predicate with it when the angle that RRO.SINCOS reduces is negative.
void Visitor::PLOP3_SIGN() {
    if (inst.Bit(67) || inst.Bit(63) || inst.Bit(62)) {
        throw NotImplementedException("SM80 PLOP3_SIGN modifiers");
    }
    const IR::U32 ma{BoolToMask(PredSrc(87, 90))};
    const IR::U32 mb{BoolToMask(ir.ILessThan(IntSrcB(), Imm(0), true))};
    const IR::U32 mc{BoolToMask(PredSrc(68, 71))};
    const u64 lut0{static_cast<u64>(inst.Field(64, 3) | (inst.Field(72, 5) << 3))};
    const u64 lut1{static_cast<u64>(inst.Field(16, 8))};
    SetP(inst.Field(81, 3), ir.INotEqual(Maxwell::ApplyLUT(ir, ma, mb, mc, lut0), Imm(0)));
    SetP(inst.Field(84, 3), ir.INotEqual(Maxwell::ApplyLUT(ir, ma, mb, mc, lut1), Imm(0)));
}

void Visitor::ISETP() {
    const bool is_signed{inst.Bit(73)};
    const CompareOp cmp_op{static_cast<CompareOp>(inst.Field(76, 3))};
    const IR::U32 a{IntSrcA()};
    const IR::U32 b{IntSrcB()};
    IR::U1 cmp;
    if (inst.Bit(72)) {
        // .EX: high half of a 64-bit compare, the low half's result is the predicate at 68-70
        const IR::U1 low_cmp{IntPredSrc(68, 71)};
        const IR::U1 high_equal{ir.IEqual(a, b)};
        const IR::U1 high_cmp{Maxwell::IntegerCompare(ir, a, b, cmp_op, is_signed)};
        switch (cmp_op) {
        case CompareOp::Equal:
            cmp = ir.LogicalAnd(high_equal, low_cmp);
            break;
        case CompareOp::NotEqual:
            cmp = ir.LogicalOr(ir.LogicalNot(high_equal), low_cmp);
            break;
        case CompareOp::False:
        case CompareOp::True:
            cmp = high_cmp;
            break;
        default:
            cmp = ir.LogicalOr(ir.LogicalAnd(high_cmp, ir.LogicalNot(high_equal)),
                               ir.LogicalAnd(high_equal, low_cmp));
            break;
        }
    } else {
        cmp = Maxwell::IntegerCompare(ir, a, b, cmp_op, is_signed);
    }
    const BooleanOp bop{static_cast<BooleanOp>(inst.Field(74, 2))};
    const IR::U1 pred{IntPredSrc(87, 90)};
    SetIntPred(inst.Field(81, 3), Maxwell::PredicateCombine(ir, cmp, pred, bop));
    SetIntPred(inst.Field(84, 3), Maxwell::PredicateCombine(ir, ir.LogicalNot(cmp), pred, bop));
}

void Visitor::SEL() {
    SetIntDest(IR::U32{ir.Select(IntPredSrc(87, 90), IntSrcA(), IntSrcB())});
}

void Visitor::IMNMX() {
    const bool is_signed{inst.Bit(73)};
    const IR::U32 a{IntSrcA()};
    const IR::U32 b{IntSrcB()};
    SetIntDest(IR::U32{
        ir.Select(IntPredSrc(87, 90), ir.IMin(a, b, is_signed), ir.IMax(a, b, is_signed))});
}

void Visitor::IABS() {
    SetIntDest(ir.IAbs(IntSrcB()));
}

namespace {
/// Shifts the 64-bit value high:low right, returning its low or high word
IR::U32 FunnelShiftRight(IR::IREmitter& ir, const IR::U32& low, const IR::U32& high,
                         const IR::U32& shift, bool is_signed, bool is64, bool dst_high) {
    const auto hi_shifted{[&](const IR::U32& amount) {
        return is_signed ? IR::U32{ir.ShiftRightArithmetic(high, amount)}
                         : IR::U32{ir.ShiftRightLogical(high, amount)};
    }};
    const IR::U32 c32{ir.Imm32(32u)};
    const IR::U32 c0{ir.Imm32(0u)};
    const IR::U1 below32{ir.ILessThan(shift, c32, false)};
    const IR::U1 is_zero{ir.IEqual(shift, c0)};
    const IR::U32 shift_minus32{ir.ISub(shift, c32)};
    const IR::U32 inverse{ir.ISub(c32, shift)};
    const IR::U32 fill{is_signed ? IR::U32{ir.ShiftRightArithmetic(high, ir.Imm32(31u))} : c0};
    if (dst_high) {
        return is64 ? IR::U32{ir.Select(below32, hi_shifted(shift), fill)}
                    : hi_shifted(ir.UMin(shift, ir.Imm32(31u)));
    }
    const IR::U32 low_part{ir.BitwiseOr(
        IR::U32{ir.ShiftRightLogical(low, shift)},
        IR::U32{ir.Select(is_zero, c0, IR::U32{ir.ShiftLeftLogical(high, inverse)})})};
    const IR::U32 past_word{ir.Select(ir.ILessThan(shift_minus32, c32, false),
                                      hi_shifted(shift_minus32), fill)};
    return IR::U32{ir.Select(below32, low_part, past_word)};
}

/// Shifts the 64-bit value high:low left, returning its low or high word
IR::U32 FunnelShiftLeft(IR::IREmitter& ir, const IR::U32& low, const IR::U32& high,
                        const IR::U32& shift, bool dst_high) {
    const IR::U32 c32{ir.Imm32(32u)};
    const IR::U32 c0{ir.Imm32(0u)};
    const IR::U1 below32{ir.ILessThan(shift, c32, false)};
    const IR::U1 is_zero{ir.IEqual(shift, c0)};
    const IR::U32 shift_minus32{ir.ISub(shift, c32)};
    const IR::U32 inverse{ir.ISub(c32, shift)};
    if (!dst_high) {
        return IR::U32{ir.Select(below32, IR::U32{ir.ShiftLeftLogical(low, shift)}, c0)};
    }
    const IR::U32 high_part{ir.BitwiseOr(
        IR::U32{ir.ShiftLeftLogical(high, shift)},
        IR::U32{ir.Select(is_zero, c0, IR::U32{ir.ShiftRightLogical(low, inverse)})})};
    const IR::U32 past_word{ir.Select(ir.ILessThan(shift_minus32, c32, false),
                                      IR::U32{ir.ShiftLeftLogical(low, shift_minus32)}, c0)};
    return IR::U32{ir.Select(below32, high_part, past_word)};
}
} // Anonymous namespace

void Visitor::SHF() {
    const IR::U32 low{IntSrcA()};
    auto [shift, high] = IntSrc12();
    // Data type at 73-74: I64, U64, I32, U32. Right shift at 76, high half at 80, wrap at 75
    const int data_type{inst.Field(73, 2)};
    const bool is64{data_type < 2};
    const bool is_signed{data_type == 0 || data_type == 2};
    const bool right{inst.Bit(76)};
    const bool dst_high{inst.Bit(80)};
    const u32 max_shift{is64 ? 64u : 32u};
    shift = inst.Bit(75) ? ir.BitwiseAnd(shift, Imm(max_shift - 1)) : ir.UMin(shift, Imm(max_shift));
    SetIntDest(right ? FunnelShiftRight(ir, low, high, shift, is_signed, is64, dst_high)
                     : FunnelShiftLeft(ir, low, high, shift, dst_high));
}

void Visitor::LEA() {
    const bool extended{inst.Bit(74)};
    const bool dst_high{inst.Bit(80)};
    const u32 shift{static_cast<u32>(inst.Field(75, 5))};
    IR::U32 a{IntSrcA()};
    const auto [b, a_high] = IntSrc12();
    // Bit 72 negates A (inverts it with .X)
    a = Negate(ir, a, inst.Bit(72), extended);
    IR::U32 shifted;
    if (dst_high) {
        // (A_high:A << shift) >> 32
        shifted = shift == 0 ? a_high
                             : ir.BitwiseOr(IR::U32{ir.ShiftLeftLogical(a_high, Imm(shift))},
                                            IR::U32{ir.ShiftRightLogical(a, Imm(32 - shift))});
    } else {
        shifted = IR::U32{ir.ShiftLeftLogical(a, Imm(shift))};
    }
    IR::U32 sum{ir.IAdd(shifted, b)};
    IR::U1 carry{ULess(ir, sum, shifted)};
    if (extended) {
        const IR::U1 carry_in{IntPredSrc(87, 90)};
        const IR::U32 sum_with_carry{ir.IAdd(sum, BoolToInt(carry_in))};
        carry = ir.LogicalOr(carry, ir.LogicalAnd(carry_in, ULess(ir, sum_with_carry, sum)));
        sum = sum_with_carry;
    }
    SetIntPred(inst.Field(81, 3), carry);
    SetIntDest(sum);
}

void Visitor::PRMT() {
    if (inst.Field(72, 3) != 0) {
        Unsupported("mode");
    }
    const IR::U32 a{IntSrcA()};
    const auto [sel, c] = IntSrc12();
    // Each result byte picks one of the 8 bytes of C:A (selector nibble bits 0-2), optionally
    // replicating its sign (bit 3)
    if (sel.IsImmediate()) {
        const u32 s{sel.U32()};
        IR::U32 res{Imm(0)};
        for (u32 byte = 0; byte < 4; ++byte) {
            const u32 nibble{(s >> (byte * 4)) & 0xf};
            const u32 index{nibble & 7};
            const IR::U32 word{index >= 4 ? c : a};
            IR::U32 value{ir.BitFieldExtract(word, Imm((index & 3) * 8), Imm(8), false)};
            if (nibble & 8) {
                value = ir.BitwiseAnd(IR::U32{ir.ShiftRightArithmetic(
                                          IR::U32{ir.ShiftLeftLogical(value, Imm(24))}, Imm(31))},
                                      Imm(0xff));
            }
            res = ir.BitwiseOr(res, IR::U32{ir.ShiftLeftLogical(value, Imm(byte * 8))});
        }
        SetIntDest(res);
        return;
    }
    IR::U32 res{Imm(0)};
    for (u32 byte = 0; byte < 4; ++byte) {
        const IR::U32 nibble{ir.BitFieldExtract(sel, Imm(byte * 4), Imm(4), false)};
        const IR::U32 index{ir.BitwiseAnd(nibble, Imm(7))};
        const IR::U1 from_c{ir.IGreaterThanEqual(index, Imm(4), false)};
        const IR::U32 word{ir.Select(from_c, c, a)};
        const IR::U32 bit_offset{
            IR::U32{ir.ShiftLeftLogical(ir.BitwiseAnd(index, Imm(3)), Imm(3))}};
        IR::U32 value{ir.BitFieldExtract(word, bit_offset, Imm(8), false)};
        const IR::U1 sign_rep{ir.INotEqual(ir.BitwiseAnd(nibble, Imm(8)), Imm(0))};
        const IR::U32 sign{IR::U32{ir.ShiftRightArithmetic(
            IR::U32{ir.ShiftLeftLogical(value, Imm(24))}, Imm(31))}};
        value = IR::U32{ir.Select(sign_rep, ir.BitwiseAnd(sign, Imm(0xff)), value)};
        res = ir.BitwiseOr(res, IR::U32{ir.ShiftLeftLogical(value, Imm(byte * 8))});
    }
    SetIntDest(res);
}

void Visitor::SGXT() {
    const IR::U32 src{IntSrcA()};
    const IR::U32 bits{ir.UMin(IntSrcB(), Imm(32))};
    const IR::U32 res{ir.BitFieldExtract(src, Imm(0), bits, inst.Bit(73))};
    // A width of 0 yields 0
    SetIntDest(IR::U32{ir.Select(ir.IEqual(bits, Imm(0)), Imm(0), res)});
}

void Visitor::BMSK() {
    const IR::U32 position{ir.BitwiseAnd(IntSrcA(), Imm(31))};
    const IR::U32 width{ir.UMin(IntSrcB(), Imm(32))};
    // ((1 << width) - 1) << position, a width of 32 giving all ones
    const IR::U32 mask{ir.Select(ir.IEqual(width, Imm(32)), Imm(0xffffffff),
                                 IR::U32{ir.ISub(IR::U32{ir.ShiftLeftLogical(Imm(1), width)},
                                                 Imm(1))})};
    SetIntDest(IR::U32{ir.ShiftLeftLogical(mask, position)});
}

void Visitor::POPC() {
    IR::U32 src{IntSrcB()};
    if (!SlotBIsImm() && inst.Bit(63)) {
        src = ir.BitwiseNot(src);
    }
    SetIntDest(ir.BitCount(src));
}

void Visitor::FLO() {
    IR::U32 src{IntSrcB()};
    if (!SlotBIsImm() && inst.Bit(63)) {
        src = ir.BitwiseNot(src);
    }
    IR::U32 res{inst.Bit(73) ? ir.FindSMsb(src) : ir.FindUMsb(src)};
    if (inst.Bit(74)) {
        // .SH returns 31 - position
        res = IR::U32{ir.Select(ir.IEqual(res, Imm(0xffffffff)), res,
                                ir.BitwiseXor(res, Imm(31)))};
    }
    SetIntDest(res);
}

void Visitor::BREV() {
    SetIntDest(ir.BitReverse(IntSrcB()));
}

void Visitor::P2R() {
    if (inst.Dest() == RZ) {
        return;
    }
    // Value at 24, mask in slot B, byte select at 76-77
    const u32 shift{static_cast<u32>(inst.Field(76, 2)) * 8};
    const IR::U32 mask{ir.BitwiseAnd(SlotB(), Imm(0xff))};
    IR::U32 insert{Imm(0)};
    for (int i = 0; i < 7; ++i) {
        insert = ir.BitwiseOr(insert, IR::U32{ir.Select(P(i), Imm(1u << (i + shift)), Imm(0))});
    }
    const IR::U32 mask_shifted{IR::U32{ir.ShiftLeftLogical(mask, Imm(shift))}};
    const IR::U32 masked{ir.BitwiseAnd(R(inst.SrcA()), ir.BitwiseNot(mask_shifted))};
    SetR(inst.Dest(), ir.BitwiseOr(masked, ir.BitwiseAnd(insert, mask_shifted)));
}

void Visitor::R2P() {
    const IR::U32 value{R(inst.SrcA())};
    const IR::U32 mask{SlotB()};
    const u32 shift{static_cast<u32>(inst.Field(76, 2)) * 8};
    const auto test{[&](const IR::U32& v, u32 bit) {
        return ir.INotEqual(ir.BitwiseAnd(v, Imm(1u << bit)), Imm(0));
    }};
    for (int bit = 0; bit < 7; ++bit) {
        const IR::U1 res{ir.Select(test(mask, bit), test(value, bit + shift), P(bit))};
        SetP(bit, res);
    }
}

} // namespace Shader::Sm80
