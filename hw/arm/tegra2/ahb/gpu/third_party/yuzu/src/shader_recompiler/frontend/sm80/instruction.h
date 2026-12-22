// SPDX-FileCopyrightText: Copyright 2026 tegra_slopemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Volta-and-later (SM 7.0+, here used for Ampere SM 8.x) instruction encoding.
//
// Encodings follow the SM80 frontend of seriyounce (Ryujinx fork,
// src/Ryujinx.Graphics.Shader/Decoders/Sm80, MIT) and Mesa NAK's sm70 encoder.
//
// Register mapping onto the yuzu IR (see frontend/ir/reg.h and pred.h):
//   R0-R254 -> IR::Reg::R0-R254, RZ (255) -> IR::Reg::RZ (reads zero)
//   UR0-UR62 -> IR::Reg::UR0-UR62 (after RZ), URZ (63) reads zero, writes dropped
//   P0-P6 -> IR::Pred::P0-P6, PT (7) -> IR::Pred::PT
//   UP0-UP6 -> IR::Pred::UP0-UP6 (after PT), UPT (7) reads true, writes dropped
//
// Locations: the control flow graph and the structured control flow pass are
// shared with the Maxwell frontend, which addresses instructions with
// Maxwell::Location (8-byte instructions, every fourth slot a scheduling word).
// SM80 instruction i is given the i-th valid Maxwell location; the byte
// address of the instruction is Environment::StartAddress() + 16 * i.

#pragma once

#include "common/common_types.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/maxwell/location.h"

namespace Shader::Sm80 {

constexpr u32 INST_SIZE = 16;
constexpr int RZ = 255;
constexpr int URZ = 63;
constexpr int PT = 7;

struct Inst {
    u64 lo{};
    u64 hi{};

    [[nodiscard]] u64 Bits(int start, int count) const {
        u64 value;
        if (start >= 64) {
            value = hi >> (start - 64);
        } else if (start + count <= 64) {
            value = lo >> start;
        } else {
            value = (lo >> start) | (hi << (64 - start));
        }
        return count == 64 ? value : value & ((u64{1} << count) - 1);
    }
    [[nodiscard]] int Field(int start, int count) const {
        return static_cast<int>(Bits(start, count));
    }
    [[nodiscard]] s32 SField(int start, int count) const {
        const u64 v{Bits(start, count)};
        const int shift{64 - count};
        return static_cast<s32>(static_cast<s64>(v << shift) >> shift);
    }
    [[nodiscard]] bool Bit(int bit) const {
        return Bits(bit, 1) != 0;
    }

    /// Full 12-bit opcode including the operand form
    [[nodiscard]] int Opcode() const {
        return static_cast<int>(lo & 0xfff);
    }
    /// ALU operation (bits 0-8)
    [[nodiscard]] int AluOp() const {
        return static_cast<int>(lo & 0x1ff);
    }
    /// ALU operand form (bits 9-11)
    [[nodiscard]] int Form() const {
        return static_cast<int>((lo >> 9) & 7);
    }
    [[nodiscard]] bool UniformBit() const {
        return Bit(91);
    }
    [[nodiscard]] int Pred() const {
        return Field(12, 3);
    }
    [[nodiscard]] bool PredInv() const {
        return Bit(15);
    }
    [[nodiscard]] int Dest() const {
        return Field(16, 8);
    }
    [[nodiscard]] int SrcA() const {
        return Field(24, 8);
    }
    [[nodiscard]] int SrcB() const {
        return Field(32, 8);
    }
    [[nodiscard]] int SrcC() const {
        return Field(64, 8);
    }
    [[nodiscard]] int UniformSrcB() const {
        return Field(32, 6);
    }
    [[nodiscard]] u32 Imm32() const {
        return static_cast<u32>(Bits(32, 32));
    }
    [[nodiscard]] u32 CbufOffset() const {
        return static_cast<u32>(Field(38, 16));
    }
    [[nodiscard]] u32 CbufSlot() const {
        return static_cast<u32>(Field(54, 5));
    }
    /// Relative branch target in bytes from the next instruction (bits 34-81, words)
    [[nodiscard]] s64 BranchOffset() const {
        return (static_cast<s64>(Bits(34, 48) << 16) >> 16) * 4;
    }
};

/// Operand forms of ALU instructions (bits 9-11)
enum class Form {
    RegReg = 1,
    RegImm = 2,  ///< B is an immediate holding the third source, second source in C
    RegCbuf = 3, ///< B is a constant buffer holding the third source, second source in C
    ImmReg = 4,  ///< B is an immediate holding the second source
    CbufReg = 5, ///< B is a constant buffer holding the second source
    UregReg = 6, ///< B is a uniform register holding the second source
    RegUreg = 7, ///< B is a uniform register holding the third source, second source in C
};

enum class Op {
    Invalid,
    MOV, UMOV, P2R, R2P, SEL, FSEL, FMNMX, FSET, FSETP, ISETP, IADD3, LEA, LOP3, IABS, PRMT,
    IMNMX, SHF, SGXT, BMSK, PLOP3, LOP3_SIGN, PLOP3_SIGN, FMUL, FADD, FFMA, IMAD, IMAD_WIDE, IMAD_HI, HADD2, HMUL2,
    HFMA2, HMMA, HSET2, HMNMX2, I2FP, FLO, BREV, F2F, F2I, I2F, FRND, MUFU, POPC, OUT_, CS2R, FSWZADD, VOTE, VOTEU,
    S2R, S2UR, R2UR, LDC, ULDC, IPA, ALD, AST, ISBERD, ISBEWR, TEX, TLD, TLD4, TMML, TXD, TXQ,
    SULD, SUST, SURED, SUATOM, LDG, LDGSTS, LDGDEPBAR, STG, LDL, STL, LDS, LDSM, STS, ATOMG, RED, ATOMS, SHFL, MATCH,
    REDUX, UP2UR, F2FP, BRA, BRX, EXIT, KILL, CALL, RET, BSSY, BSYNC, BREAK, BMOV, LEPC,
    WARPSYNC, FCHK, HSETP2, YIELD, NOP, DEPBAR, ERRBAR, BAR, MEMBAR, CCTL,
};

[[nodiscard]] Op Decode(const Inst& inst);
[[nodiscard]] const char* NameOf(Op op);

/// True for instructions that end a block (branches, exits, calls...)
[[nodiscard]] bool IsBranch(Op op);

[[nodiscard]] constexpr u32 IndexToOffset(u32 index) {
    return 32 * (index / 3) + 8 * (index % 3 + 1);
}

[[nodiscard]] constexpr u32 OffsetToIndex(u32 offset) {
    return (offset / 32) * 3 + (offset % 32) / 8 - 1;
}

[[nodiscard]] inline Maxwell::Location IndexToLocation(u32 index) {
    return Maxwell::Location{IndexToOffset(index)};
}

[[nodiscard]] inline u32 LocationToIndex(Maxwell::Location location) {
    return OffsetToIndex(location.Offset());
}

[[nodiscard]] inline Inst Read(Environment& env, u32 index) {
    const u32 address{env.StartAddress() + INST_SIZE * index};
    return Inst{env.ReadInstruction(address), env.ReadInstruction(address + 8)};
}

/// Instruction index of the target of a relative branch or call at @index
[[nodiscard]] inline u32 BranchTarget(const Inst& inst, u32 index) {
    return static_cast<u32>(static_cast<s64>(index) + 1 + inst.BranchOffset() / INST_SIZE);
}

} // namespace Shader::Sm80
