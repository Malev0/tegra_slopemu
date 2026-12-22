// SPDX-FileCopyrightText: Copyright 2026 tegra_slopemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <format>

#include "common/logging/log.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/sm80/translate.h"
#include "shader_recompiler/frontend/sm80/visitor.h"

namespace Shader::Sm80 {

void Translate(Environment& env, IR::Block* block, u32 location_begin, u32 location_end) {
    if (location_begin == location_end) {
        return;
    }
    Visitor visitor{env, *block};
    const u32 end{OffsetToIndex(location_end)};
    for (u32 index = OffsetToIndex(location_begin); index != end; ++index) {
        visitor.Run(index);
    }
}

void TranslateZeroCopy(Environment& env, IR::Block* block, u32 index) {
    Visitor{env, *block}.Run(index, true);
}

void Visitor::Unsupported(const char* what) {
    throw NotImplementedException("SM80 {} {} at 0x{:x} ({:016x}{:016x})", NameOf(op), what,
                                  index * INST_SIZE, inst.hi, inst.lo);
}

IR::U32 Visitor::R(int reg) {
    if (reg >= RZ) {
        return Imm(0);
    }
    return ir.GetReg(static_cast<IR::Reg>(reg));
}

void Visitor::SetR(int reg, const IR::U32& value) {
    if (reg < RZ) {
        ir.SetReg(static_cast<IR::Reg>(reg), value);
    }
}

IR::U32 Visitor::UR(int reg) {
    if (reg >= URZ) {
        return Imm(0);
    }
    return ir.GetReg(IR::Reg::UR0 + reg);
}

void Visitor::SetUR(int reg, const IR::U32& value) {
    if (reg < URZ) {
        ir.SetReg(IR::Reg::UR0 + reg, value);
    }
}

IR::U1 Visitor::P(int pred, bool negated) {
    return ir.GetPred(static_cast<IR::Pred>(pred), negated);
}

void Visitor::SetP(int pred, const IR::U1& value) {
    if (pred != PT) {
        ir.SetPred(static_cast<IR::Pred>(pred), value);
    }
}

IR::U1 Visitor::UP(int pred, bool negated) {
    if (pred == PT) {
        return ir.Imm1(!negated);
    }
    return ir.GetPred(static_cast<IR::Pred>(8 + pred), negated);
}

void Visitor::SetUP(int pred, const IR::U1& value) {
    if (pred != PT) {
        ir.SetPred(static_cast<IR::Pred>(8 + pred), value);
    }
}

IR::U32 Visitor::Cbuf(u32 slot, u32 byte_offset) {
    return ir.GetCbuf(Imm(slot), Imm(byte_offset));
}

IR::U32 Visitor::SlotB() {
    switch (GetForm()) {
    case Form::RegImm:
    case Form::ImmReg:
        return Imm(inst.Imm32());
    case Form::RegCbuf:
    case Form::CbufReg:
        if (inst.UniformBit() && !IsUniform()) {
            Unsupported("constant buffer indexed by a uniform register");
        }
        return Cbuf(inst.CbufSlot(), inst.CbufOffset());
    case Form::UregReg:
    case Form::RegUreg:
        return UR(inst.UniformSrcB());
    default:
        return R(inst.SrcB());
    }
}

std::pair<IR::U32, IR::U32> Visitor::Src12() {
    const IR::U32 b{SlotB()};
    const IR::U32 c{R(inst.SrcC())};
    return SwapsBC() ? std::pair{c, b} : std::pair{b, c};
}

IR::F32 Visitor::FSrcA() {
    return FAbsNeg(RF(inst.SrcA()), inst.Bit(73), inst.Bit(72));
}

IR::F32 Visitor::FSrcB() {
    const IR::F32 value{ir.BitCast<IR::F32>(SlotB())};
    if (SlotBIsImm()) {
        return value;
    }
    return FAbsNeg(value, inst.Bit(62), inst.Bit(63));
}

IR::U32 Visitor::IntSrcA() {
    return IsUniform() ? UR(inst.Field(24, 6)) : R(inst.SrcA());
}

IR::U32 Visitor::IntSrcB() {
    if (IsUniform() && GetForm() == Form::RegReg) {
        return UR(inst.UniformSrcB());
    }
    return SlotB();
}

IR::U32 Visitor::IntSrcC() {
    return IsUniform() ? UR(inst.Field(64, 6)) : R(inst.SrcC());
}

std::pair<IR::U32, IR::U32> Visitor::IntSrc12() {
    const IR::U32 b{IntSrcB()};
    const IR::U32 c{IntSrcC()};
    return SwapsBC() ? std::pair{c, b} : std::pair{b, c};
}

void Visitor::SetIntDest(const IR::U32& value) {
    if (IsUniform()) {
        SetUR(inst.Field(16, 6), value);
    } else {
        SetR(inst.Dest(), value);
    }
}

IR::U1 Visitor::IntPredSrc(int start, int not_bit) {
    return IsUniform() ? UP(inst.Field(start, 3), inst.Bit(not_bit))
                       : P(inst.Field(start, 3), inst.Bit(not_bit));
}

void Visitor::SetIntPred(int pred, const IR::U1& value) {
    if (IsUniform()) {
        SetUP(pred, value);
    } else {
        SetP(pred, value);
    }
}

std::pair<IR::U32, IR::U32> Visitor::MulWide(const IR::U32& a, const IR::U32& b,
                                             bool is_signed) {
    // The IR has no 64-bit or high multiply: build it from 16-bit partial products
    const IR::U32 mask{Imm(0xffff)};
    const IR::U32 sixteen{Imm(16)};
    const IR::U32 a_lo{ir.BitwiseAnd(a, mask)};
    const IR::U32 a_hi{IR::U32{ir.ShiftRightLogical(a, sixteen)}};
    const IR::U32 b_lo{ir.BitwiseAnd(b, mask)};
    const IR::U32 b_hi{IR::U32{ir.ShiftRightLogical(b, sixteen)}};
    const IR::U32 p0{ir.IMul(a_lo, b_lo)};
    const IR::U32 p1{ir.IMul(a_lo, b_hi)};
    const IR::U32 p2{ir.IMul(a_hi, b_lo)};
    const IR::U32 p3{ir.IMul(a_hi, b_hi)};
    const IR::U32 mid{IR::U32{ir.IAdd(
        IR::U32{ir.IAdd(IR::U32{ir.ShiftRightLogical(p0, sixteen)}, ir.BitwiseAnd(p1, mask))},
        ir.BitwiseAnd(p2, mask))}};
    IR::U32 high{IR::U32{ir.IAdd(
        IR::U32{ir.IAdd(IR::U32{ir.IAdd(p3, IR::U32{ir.ShiftRightLogical(p1, sixteen)})},
                        IR::U32{ir.ShiftRightLogical(p2, sixteen)})},
        IR::U32{ir.ShiftRightLogical(mid, sixteen)})}};
    const IR::U32 low{ir.IMul(a, b)};
    if (is_signed) {
        // high_s = high_u - (a < 0 ? b : 0) - (b < 0 ? a : 0)
        const IR::U32 a_neg{IR::U32{ir.ShiftRightArithmetic(a, Imm(31))}};
        const IR::U32 b_neg{IR::U32{ir.ShiftRightArithmetic(b, Imm(31))}};
        high = IR::U32{ir.ISub(high, ir.BitwiseAnd(a_neg, b))};
        high = IR::U32{ir.ISub(high, ir.BitwiseAnd(b_neg, a))};
    }
    return {low, high};
}

void Visitor::Run(u32 index_, bool zero_copy) {
    index = index_;
    inst = Read(env, index);
    op = Decode(inst);
    if (inst.Pred() == PT && inst.PredInv()) {
        // Never executed
        return;
    }
    try {
        switch (op) {
        case Op::FADD:
            return FADD();
        case Op::FMUL:
            return FMUL();
        case Op::FFMA:
            return FFMA();
        case Op::HSET2:
            return HSET2();
        case Op::HMNMX2:
            return HMNMX2();
        case Op::HMMA:
            return HMMA();
        case Op::HADD2:
            return HALF_BINARY(true, false);
        case Op::HMUL2:
            return HALF_BINARY(false, false);
        case Op::HFMA2:
            return HALF_BINARY(false, true);
        case Op::FSWZADD:
            return FSWZADD();
        case Op::FMNMX:
            return FMNMX();
        case Op::FSEL:
            return FSEL();
        case Op::FSET:
            return FSET();
        case Op::FSETP:
            return FSETP();
        case Op::MUFU:
            return MUFU();
        case Op::FRND:
            return FRND();
        case Op::F2I:
            return F2I();
        case Op::I2F:
            return I2F();
        case Op::I2FP:
            return I2FP();
        case Op::F2F:
            return F2F();
        case Op::F2FP:
            return F2FP();
        case Op::FCHK:
            return FCHK();
        case Op::HSETP2:
            return HSETP2();
        case Op::MOV:
        case Op::UMOV:
            return MOV();
        case Op::IADD3:
            return IADD3();
        case Op::IMAD:
            return IMAD();
        case Op::IMAD_HI:
            return IMAD_HI();
        case Op::IMAD_WIDE:
            return IMAD_WIDE();
        case Op::LOP3:
            return LOP3();
        case Op::PLOP3:
            return PLOP3();
        case Op::PLOP3_SIGN:
            return PLOP3_SIGN();
        case Op::LOP3_SIGN:
            return LOP3_SIGN();
        case Op::ISETP:
            return ISETP();
        case Op::SEL:
            return SEL();
        case Op::IMNMX:
            return IMNMX();
        case Op::IABS:
            return IABS();
        case Op::SHF:
            return SHF();
        case Op::LEA:
            return LEA();
        case Op::PRMT:
            return PRMT();
        case Op::SGXT:
            return SGXT();
        case Op::BMSK:
            return BMSK();
        case Op::POPC:
            return POPC();
        case Op::FLO:
            return FLO();
        case Op::BREV:
            return BREV();
        case Op::P2R:
            return P2R();
        case Op::R2P:
            return R2P();
        case Op::S2R:
        case Op::S2UR:
            return S2R();
        case Op::CS2R:
            return CS2R();
        case Op::R2UR:
            return R2UR();
        case Op::LDC:
        case Op::ULDC:
            return LDC();
        case Op::IPA:
            return IPA();
        case Op::ALD:
            return ALD();
        case Op::AST:
            return AST();
        case Op::ISBERD:
            return ISBERD();
        case Op::OUT_:
            return OUT_();
        case Op::EXIT:
            return EXIT();
        case Op::BAR:
            return BAR();
        case Op::CCTL:
            if (inst.Dest() != 0 || inst.SrcA() != RZ || inst.Imm32() != 0 ||
                static_cast<u32>(inst.hi) != 0x02000000) {
                Unsupported("cache control mode");
            }
            // Map CCTL.IVALL to a host memory barrier. The backend does not
            // model the guest global load cache separately from host memory.
            return ir.DeviceMemoryBarrier();
        case Op::MEMBAR:
            return MEMBAR();
        case Op::LEPC:
            return LEPC();
        case Op::LDGSTS:
            return LDGSTS(zero_copy);
        case Op::LDGDEPBAR:
            // The global-to-shared writes have already completed.
            if (inst.Bits(16, 48) != 0 || inst.Bits(64, 32) != 0) {
                Unsupported("copy-group commit mode");
            }
            return;
        case Op::LDG:
            return LDG();
        case Op::STG:
            return STG();
        case Op::ATOMG:
            return ATOMG();
        case Op::RED:
            return RED();
        case Op::ATOMS:
            return ATOMS();
        case Op::LDSM:
            return LDSM();
        case Op::LDS:
            return LocalLoad(true);
        case Op::LDL:
            return LocalLoad(false);
        case Op::STS:
            return LocalStore(true);
        case Op::STL:
            return LocalStore(false);
        case Op::VOTE:
        case Op::VOTEU:
            return VOTE();
        case Op::SHFL:
            return SHFL();
        case Op::MATCH:
            return MATCH();
        case Op::REDUX:
            return REDUX();
        case Op::UP2UR:
            return UP2UR();
        case Op::TEX:
            return TEX();
        case Op::TLD:
            return TLD();
        case Op::TLD4:
            return TLD4();
        case Op::TMML:
            return TMML();
        case Op::TXQ:
            return TXQ();
        case Op::TXD:
            return TXD();
        case Op::SULD:
            return SULD();
        case Op::SUST:
            return SUST();
        // Flow control is in the CFG; reconvergence and scheduling have no IR equivalent
        case Op::BRA:
        case Op::BRX:
        case Op::KILL:
        case Op::CALL:
        case Op::RET:
        case Op::BSSY:
        case Op::BSYNC:
        case Op::BREAK:
        case Op::BMOV:
        case Op::WARPSYNC:
        case Op::YIELD:
        case Op::NOP:
        case Op::DEPBAR:
        case Op::ERRBAR:
            return;
        case Op::Invalid:
            throw NotImplementedException("SM80 invalid instruction 0x{:03x} at 0x{:x} "
                                          "({:016x}{:016x})",
                                          inst.Opcode(), index * INST_SIZE, inst.hi, inst.lo);
        default:
            Unsupported("instruction");
        }
    } catch (Exception& exception) {
        exception.Prepend(std::format("SM80 {} at 0x{:x}: ", NameOf(op), index * INST_SIZE));
        throw;
    }
}

} // namespace Shader::Sm80
