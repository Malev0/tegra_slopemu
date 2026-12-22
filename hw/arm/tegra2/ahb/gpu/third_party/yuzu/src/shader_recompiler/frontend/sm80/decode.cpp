// SPDX-FileCopyrightText: Copyright 2026 tegra_slopemu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Opcode table of SM 7.0+ programs, after seriyounce's Sm80InstTable.cs.

#include <array>

#include "shader_recompiler/frontend/sm80/instruction.h"

namespace Shader::Sm80 {
namespace {
struct Table {
    std::array<Op, 4096> ops{};

    void Alu(int op, Op name) {
        for (int form = 1; form < 8; ++form) {
            ops[op | (form << 9)] = name;
        }
    }
    void Add(int opcode, Op name) {
        ops[opcode] = name;
    }

    Table() {
        ops.fill(Op::Invalid);
        // ALU instructions, opcode bit 7 selects the uniform datapath
        Alu(0x002, Op::MOV);
        Alu(0x082, Op::UMOV);
        Alu(0x003, Op::P2R);
        Alu(0x004, Op::R2P);
        Alu(0x007, Op::SEL);
        Alu(0x087, Op::SEL);
        Alu(0x008, Op::FSEL);
        Alu(0x009, Op::FMNMX);
        Alu(0x00a, Op::FSET);
        Alu(0x00b, Op::FSETP);
        Alu(0x00c, Op::ISETP);
        Alu(0x08c, Op::ISETP);
        Alu(0x010, Op::IADD3);
        Alu(0x090, Op::IADD3);
        Alu(0x011, Op::LEA);
        Alu(0x091, Op::LEA);
        Alu(0x012, Op::LOP3);
        Alu(0x092, Op::LOP3);
        Alu(0x013, Op::IABS);
        Alu(0x016, Op::PRMT);
        Alu(0x096, Op::PRMT);
        Alu(0x017, Op::IMNMX);
        Alu(0x097, Op::IMNMX);
        Alu(0x019, Op::SHF);
        Alu(0x099, Op::SHF);
        Alu(0x01a, Op::SGXT);
        Alu(0x09a, Op::SGXT);
        Alu(0x01b, Op::BMSK);
        Alu(0x09b, Op::BMSK);
        Alu(0x01c, Op::PLOP3);
        Alu(0x01d, Op::PLOP3_SIGN);
        Alu(0x01f, Op::LOP3_SIGN);
        Alu(0x09c, Op::PLOP3);
        Alu(0x020, Op::FMUL);
        Alu(0x021, Op::FADD);
        Alu(0x023, Op::FFMA);
        Alu(0x024, Op::IMAD);
        Alu(0x0a4, Op::IMAD);
        Alu(0x025, Op::IMAD_WIDE);
        Alu(0x0a5, Op::IMAD_WIDE);
        Alu(0x027, Op::IMAD_HI);
        Alu(0x0a7, Op::IMAD_HI);
        Alu(0x030, Op::HADD2);
        Alu(0x031, Op::HFMA2);
        Alu(0x032, Op::HMUL2);
        Alu(0x045, Op::I2FP);
        Alu(0x100, Op::FLO);
        Alu(0x0bd, Op::FLO);
        Alu(0x101, Op::BREV);
        Alu(0x0be, Op::BREV);
        Alu(0x104, Op::F2F);
        Alu(0x105, Op::F2I);
        Alu(0x106, Op::I2F);
        Alu(0x107, Op::FRND);
        Alu(0x108, Op::MUFU);
        Alu(0x109, Op::POPC);
        Alu(0x0bf, Op::POPC);
        Alu(0x124, Op::OUT_);

        // Instructions with a fixed encoding
        Add(0x233, Op::HSET2);
        Add(0x23c, Op::HMMA);
        Add(0x240, Op::HMNMX2);
        Add(0xa40, Op::HMNMX2);
        Add(0x805, Op::CS2R);
        Add(0x822, Op::FSWZADD);
        Add(0x806, Op::VOTE);
        Add(0x886, Op::VOTEU);
        Add(0x919, Op::S2R);
        Add(0x9c3, Op::S2UR);
        Add(0x3c2, Op::R2UR);
        Add(0xb82, Op::LDC);
        Add(0xab9, Op::ULDC);
        Add(0xabb, Op::ULDC);

        Add(0x326, Op::IPA);
        Add(0x526, Op::IPA);
        Add(0x321, Op::ALD);
        Add(0x322, Op::AST);
        Add(0x923, Op::ISBERD);
        Add(0x927, Op::ISBEWR);

        Add(0xb60, Op::TEX);
        Add(0x361, Op::TEX);
        Add(0xf60, Op::TEX);
        Add(0xb66, Op::TLD);
        Add(0x367, Op::TLD);
        Add(0xf66, Op::TLD);
        Add(0xb63, Op::TLD4);
        Add(0x364, Op::TLD4);
        Add(0xb69, Op::TMML);
        Add(0x36a, Op::TMML);
        Add(0xb6c, Op::TXD);
        Add(0x36d, Op::TXD);
        Add(0xb6f, Op::TXQ);
        Add(0x370, Op::TXQ);
        Add(0x998, Op::SULD);
        Add(0x99a, Op::SULD);
        Add(0xb97, Op::SULD);
        Add(0x99c, Op::SUST);
        Add(0x99e, Op::SUST);
        Add(0xb9b, Op::SUST);
        Add(0x59f, Op::SURED);
        Add(0x394, Op::SUATOM);

        Add(0x981, Op::LDG);
        Add(0xfae, Op::LDGSTS);
        Add(0x9af, Op::LDGDEPBAR);
        Add(0x381, Op::LDG);
        Add(0x980, Op::LDG);
        Add(0x986, Op::STG);
        Add(0x386, Op::STG);
        Add(0x985, Op::STG);
        Add(0x983, Op::LDL);
        Add(0x987, Op::STL);
        Add(0x387, Op::STL);
        Add(0x984, Op::LDS);
        Add(0x83b, Op::LDSM);
        Add(0x988, Op::STS);
        Add(0x388, Op::STS);
        Add(0x9a8, Op::ATOMG);
        Add(0x3a8, Op::ATOMG);
        Add(0x38a, Op::ATOMG);
        Add(0x3a9, Op::ATOMG);
        Add(0x98e, Op::RED);
        Add(0x38c, Op::ATOMS);
        Add(0x98c, Op::ATOMS);
        Add(0x38d, Op::ATOMS);

        Add(0x389, Op::SHFL);
        Add(0x589, Op::SHFL);
        Add(0x989, Op::SHFL);
        Add(0xf89, Op::SHFL);
        Add(0x3a1, Op::MATCH);
        Add(0x3c4, Op::REDUX);
        Add(0x883, Op::UP2UR);
        Add(0xc83, Op::UP2UR);
        Add(0x23e, Op::F2FP);
        Add(0x83e, Op::F2FP);
        Add(0xa3e, Op::F2FP);
        Add(0xc3e, Op::F2FP);

        // Flow control and synchronization
        Add(0x947, Op::BRA);
        Add(0x547, Op::BRA);
        Add(0x949, Op::BRX);
        Add(0x94d, Op::EXIT);
        Add(0x95b, Op::KILL);
        Add(0x944, Op::CALL);
        Add(0x950, Op::RET);
        Add(0x945, Op::BSSY);
        Add(0x941, Op::BSYNC);
        Add(0x942, Op::BREAK);
        Add(0x357, Op::BMOV);
        Add(0x34e, Op::LEPC);
        Add(0x948, Op::WARPSYNC);
        Add(0x148, Op::WARPSYNC);
        Alu(0x148, Op::WARPSYNC);
        Alu(0x102, Op::FCHK);
        Alu(0x034, Op::HSETP2);
        // Assumed NANOSLEEP (seen in a spin loop with a small immediate)
        Add(0x95c, Op::NOP);
        Add(0x946, Op::YIELD);
        Add(0x918, Op::NOP);
        Add(0x91a, Op::DEPBAR);
        Add(0x9ab, Op::ERRBAR);
        Add(0xb1d, Op::BAR);
        Add(0x992, Op::MEMBAR);
        Add(0x98f, Op::CCTL);
    }
};

const Table& GetTable() {
    static const Table table;
    return table;
}
} // Anonymous namespace

Op Decode(const Inst& inst) {
    return GetTable().ops[inst.Opcode()];
}

bool IsBranch(Op op) {
    switch (op) {
    case Op::BRA:
    case Op::BRX:
    case Op::EXIT:
    case Op::KILL:
    case Op::CALL:
    case Op::RET:
        return true;
    default:
        return false;
    }
}

const char* NameOf(Op op) {
    switch (op) {
#define N(x)                                                                                       \
    case Op::x:                                                                                    \
        return #x;
        N(Invalid) N(MOV) N(UMOV) N(P2R) N(R2P) N(SEL) N(FSEL) N(FMNMX) N(FSET) N(FSETP) N(ISETP)
        N(IADD3) N(LEA) N(LOP3) N(IABS) N(PRMT) N(IMNMX) N(SHF) N(SGXT) N(BMSK) N(PLOP3) N(LOP3_SIGN) N(PLOP3_SIGN) N(FMUL)
        N(FADD) N(FFMA) N(IMAD) N(IMAD_WIDE) N(IMAD_HI) N(HADD2) N(HMUL2) N(HFMA2) N(HMMA) N(HSET2)
        N(HMNMX2) N(I2FP) N(FLO)
        N(BREV) N(F2F) N(F2I) N(I2F) N(FRND) N(MUFU) N(POPC) N(OUT_) N(CS2R) N(FSWZADD) N(VOTE)
        N(VOTEU) N(S2R) N(S2UR) N(R2UR) N(LDC) N(ULDC) N(IPA) N(ALD) N(AST) N(ISBERD) N(ISBEWR)
        N(TEX) N(TLD) N(TLD4) N(TMML) N(TXD) N(TXQ) N(SULD) N(SUST) N(SURED) N(SUATOM) N(LDG)
        N(LDGSTS) N(LDGDEPBAR)
        N(STG) N(LDL) N(STL) N(LDS) N(LDSM) N(STS) N(ATOMG) N(RED) N(ATOMS) N(SHFL) N(MATCH) N(REDUX)
        N(UP2UR) N(F2FP) N(BRA) N(BRX) N(EXIT) N(KILL) N(CALL) N(RET) N(BSSY) N(BSYNC) N(BREAK)
        N(BMOV) N(LEPC) N(WARPSYNC) N(FCHK) N(HSETP2) N(YIELD) N(NOP) N(DEPBAR) N(ERRBAR) N(BAR) N(MEMBAR)
        N(CCTL)
#undef N
    }
    return "?";
}

} // namespace Shader::Sm80
