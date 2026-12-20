/*
 * Tegra/Turing GPU core: MME (macro method expander) interpreter for the
 * TU104 96-bit instruction set, plus the Turing MME data RAM / DMA engine.
 *
 * Ported from Ryujinx/Seriyounce MacroTu104Interpreter.cs and MmeDma.cs (MIT);
 * semantics follow Mesa's src/nouveau/mme/mme_tu104_sim.c (MIT,
 * Copyright 2022 Collabora Ltd.).
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <vector>

#include "snapshot.h"

namespace tegra_gpu {

class MmeTu104 {
public:
    /* Instruction RAM, in 32-bit words (3 words per instruction). */
    static constexpr uint32_t kCodeWords = 0x10000;
    static constexpr uint32_t kWordsPerInstruction = 3;
    static constexpr uint32_t kInstructionCount = kCodeWords / kWordsPerInstruction;
    /* Entries of the start address table, selected by the macro method. */
    static constexpr uint32_t kMacroCount = 0x80;
    static constexpr uint32_t kDataRamWords = 0xC00;
    /* Upper bound on executed instructions per call. */
    static constexpr uint32_t kMaxInstructionsPerCall = 1u << 24;

    using SendFn = std::function<void(uint32_t method, uint32_t value)>; /* word address */
    using ReadFn = std::function<uint32_t(uint32_t method)>;             /* word address */
    using MemReadFn = std::function<bool(uint64_t va, uint32_t &value)>;
    using MemWriteFn = std::function<bool(uint64_t va, uint32_t value)>;
    using LogFn = std::function<void(const char *msg)>;

    MmeTu104();

    /* Upload, through the LOAD_MME_* methods.
     * The instruction RAM pointer and the start addresses are in
     * instruction units (word pointer = instr_index * 3). */
    void set_code_pointer(uint32_t instr_index) {
        code_ptr_ = instr_index * kWordsPerInstruction;
    }
    void load_code(uint32_t word);
    void set_start_pointer(uint32_t ptr) { start_ptr_ = ptr; }
    void load_start(uint32_t addr) { starts_[start_ptr_++ % kMacroCount] = addr; }

    /* MME DMA methods (3D class word addresses 0x550/4 .. 0x574/4). */
    static bool is_dma_method(uint32_t method) {
        return method >= kDmaFirst && method <= kDmaLast;
    }
    /* Handle a DMA method written outside a macro (data FIFO is the one of
     * the running macro, so DMA_READ_FIFOED has no effect there). */
    void dma_method(uint32_t method, uint32_t value, const MemReadFn &mem_read,
                    const MemWriteFn &mem_write, const LogFn &log);

    /* Run macro @index; params[0] is the first call word, the rest are the
     * argument FIFO. Returns false on a malformed macro (bad index, pc out
     * of range, instruction limit). */
    bool execute(uint32_t index, const std::vector<uint32_t> &params, const SendFn &send,
                 const ReadFn &read, const MemReadFn &mem_read, const MemWriteFn &mem_write,
                 const LogFn &log);

    void save(SnapWriter &w) const;
    bool load(SnapReader &r);

    /* Data RAM (persists across calls). */
    uint32_t data_ram(uint32_t i) const { return i < kDataRamWords ? data_ram_[i] : 0; }

    struct Instruction {
        bool end_next;
        bool has_load0, has_load1;
        uint8_t pred_mask_true, pred_mask_false;
        uint32_t pred_mode;
        uint32_t pred;
        uint32_t alu_op[2], alu_dst[2], alu_src0[2], alu_src1[2];
        uint16_t imm[2];
        uint32_t out_mthd[2], out_emit[2];
    };

private:
    static constexpr uint32_t kDmaFirst = 0x550 / 4;
    static constexpr uint32_t kDmaLast = 0x574 / 4;

    struct Ctx;
    const Instruction &get(uint32_t index);
    void dma_write(uint32_t method, uint32_t data, std::deque<uint32_t> *fifo,
                   const MemReadFn &mem_read, const MemWriteFn &mem_write, const LogFn &log);

    std::vector<uint32_t> code_;
    std::vector<Instruction> decoded_;
    std::vector<uint8_t> valid_;
    uint32_t code_ptr_ = 0;
    uint32_t start_ptr_ = 0;
    uint32_t starts_[kMacroCount] = {};

    uint32_t data_ram_[kDataRamWords] = {};
    uint32_t dma_addr_upper_ = 0;
    uint32_t dma_addr_lower_ = 0;
    uint32_t dma_ram_addr_ = 0;
    std::deque<uint32_t> fifo_;
};

} // namespace tegra_gpu
