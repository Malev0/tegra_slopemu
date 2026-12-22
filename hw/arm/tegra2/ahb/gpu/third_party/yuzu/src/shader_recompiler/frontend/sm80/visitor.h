// SPDX-FileCopyrightText: Copyright 2026 tegra_slopemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Translation of SM 7.0+ instructions to the yuzu IR. Instruction semantics
// follow seriyounce's emitters (Ryujinx fork, Instructions/Sm80/*.cs, MIT),
// rewritten against yuzu IR operations.

#pragma once

#include <utility>

#include "shader_recompiler/environment.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/sm80/instruction.h"

namespace Shader::Sm80 {

class Visitor {
public:
    Visitor(Environment& env_, IR::Block& block) : env{env_}, ir(block) {}

    void Run(u32 index, bool zero_copy = false);

    Environment& env;
    IR::IREmitter ir;
    Inst inst;
    u32 index{};
    Op op{};

    // Registers
    IR::U32 R(int reg);
    IR::F32 RF(int reg) {
        return ir.BitCast<IR::F32>(R(reg));
    }
    void SetR(int reg, const IR::U32& value);
    void SetRF(int reg, const IR::F32& value) {
        SetR(reg, ir.BitCast<IR::U32>(value));
    }
    IR::U32 UR(int reg);
    void SetUR(int reg, const IR::U32& value);
    IR::U1 P(int pred, bool negated = false);
    void SetP(int pred, const IR::U1& value);
    IR::U1 UP(int pred, bool negated = false);
    void SetUP(int pred, const IR::U1& value);
    IR::U1 PredSrc(int start, int not_bit) {
        return P(inst.Field(start, 3), inst.Bit(not_bit));
    }

    IR::U32 Imm(u32 value) {
        return ir.Imm32(value);
    }
    IR::F32 ImmF(f32 value) {
        return ir.Imm32(value);
    }
    IR::U32 Cbuf(u32 slot, u32 byte_offset);
    IR::U32 BoolToInt(const IR::U1& value) {
        return IR::U32{ir.Select(value, Imm(1), Imm(0))};
    }
    IR::U32 BoolToMask(const IR::U1& value) {
        return IR::U32{ir.Select(value, Imm(0xffffffff), Imm(0))};
    }

    // Operands
    [[nodiscard]] Form GetForm() const {
        return static_cast<Form>(inst.Form());
    }
    [[nodiscard]] bool SlotBIsImm() const {
        return GetForm() == Form::RegImm || GetForm() == Form::ImmReg;
    }
    [[nodiscard]] bool SwapsBC() const {
        const Form form{GetForm()};
        return form == Form::RegImm || form == Form::RegCbuf || form == Form::RegUreg;
    }
    IR::U32 SlotB();
    std::pair<IR::U32, IR::U32> Src12();
    IR::F32 FSrcA();
    IR::F32 FSrcB();
    IR::F32 HalfSrcB();
    IR::F32 FAbsNeg(const IR::F32& value, bool abs, bool neg) {
        return IR::F32{ir.FPAbsNeg(value, abs, neg)};
    }
    IR::F32 Saturate(const IR::F32& value, bool sat) {
        return sat ? IR::F32{ir.FPSaturate(value)} : value;
    }

    // Uniform datapath integer forms (opcode bit 7)
    [[nodiscard]] bool IsUniform() const {
        return (inst.AluOp() & 0x80) != 0;
    }
    IR::U32 IntSrcA();
    IR::U32 IntSrcB();
    IR::U32 IntSrcC();
    std::pair<IR::U32, IR::U32> IntSrc12();
    void SetIntDest(const IR::U32& value);
    IR::U1 IntPredSrc(int start, int not_bit);
    void SetIntPred(int pred, const IR::U1& value);

    // 64-bit helpers
    IR::U64 Pack64(const IR::U32& lo, const IR::U32& hi) {
        return IR::U64{ir.PackUint2x32(ir.CompositeConstruct(lo, hi))};
    }
    std::pair<IR::U32, IR::U32> MulWide(const IR::U32& a, const IR::U32& b, bool is_signed);

    [[noreturn]] void Unsupported(const char* what);

    // Emitters
    void FADD();
    void FMUL();
    void FFMA();
    void HALF_BINARY(bool is_add, bool is_fma);
    void FSWZADD();
    void FMNMX();
    void FSEL();
    void FSET();
    void FSETP();
    void MUFU();
    void FRND();
    void F2I();
    void I2F();
    void I2FP();
    void F2F();
    void F2FP();
    void FCHK();
    std::pair<IR::U1, IR::U1> CompareHalves();
    void HSETP2();
    void HSET2();
    void HMNMX2();
    void HMMA();

    void MOV();
    void IADD3();
    void IMAD();
    void IMAD_HI();
    void IMAD_WIDE();
    void LOP3();
    void PLOP3();
    void LOP3_SIGN();
    void PLOP3_SIGN();
    void ISETP();
    void SEL();
    void IMNMX();
    void IABS();
    void SHF();
    void LEA();
    void PRMT();
    void SGXT();
    void BMSK();
    void POPC();
    void FLO();
    void BREV();
    void P2R();
    void R2P();

    void S2R();
    void CS2R();
    void R2UR();
    void LDC();
    void IPA();
    void ALD();
    void AST();
    void ISBERD();
    void OUT_(); // OUT is a macro in the Windows headers
    void EXIT();
    void BAR();
    void MEMBAR();
    void LEPC();

    IR::U64 GlobalAddress64(int uniform_start, int wide_bit, bool has_uniform);
    void LDG();
    void LDGSTS(bool zero_copy);
    void LDSM();
    void STG();
    void ATOMG();
    void RED();
    void ATOMS();
    IR::U32 LocalAddress(int uniform_start, bool shared);
    void LocalLoad(bool shared);
    void LocalStore(bool shared);

    void VOTE();
    void SHFL();
    void MATCH();
    void REDUX();
    void UP2UR();

    void TEX();
    void TLD();
    void TLD4();
    void TMML();
    void TXQ();
    void TXD();
    void SULD();
    void SUST();
};

} // namespace Shader::Sm80
