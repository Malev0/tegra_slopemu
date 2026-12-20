/*
 * Tegra X1 GM20B GPU core: MME (macro method expander) interpreter.
 *
 * Based on yuzu's video_core/macro/macro_interpreter.cpp
 * (Copyright 2020 yuzu Emulator Project, GPL-2.0-or-later).
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#pragma once

#include <cstdint>
#include <functional>
#include <vector>

#include "snapshot.h"

namespace tegra_gpu {

class Mme {
public:
    /* Instruction RAM, in words. */
    static constexpr uint32_t kCodeSize = 0x10000;
    /* Entries of the start address table, selected by the macro method. */
    static constexpr uint32_t kMacroCount = 0x80;

    using SendFn = std::function<void(uint32_t method, uint32_t value)>;
    using ReadFn = std::function<uint32_t(uint32_t method)>;
    using LogFn = std::function<void(const char *msg)>;

    Mme() : code_(kCodeSize) {}

    /* Upload, through the LOAD_MME_* methods. */
    void set_code_pointer(uint32_t ptr) { code_ptr_ = ptr; }
    void load_code(uint32_t word) { code_[code_ptr_++ % kCodeSize] = word; }
    void set_start_pointer(uint32_t ptr) { start_ptr_ = ptr; }
    void load_start(uint32_t addr) { starts_[start_ptr_++ % kMacroCount] = addr; }

    void save(SnapWriter &w) const;
    bool load(SnapReader &r);

    /* Run macro @index with @params. Returns false on a malformed macro. */
    bool execute(uint32_t index, const std::vector<uint32_t> &params, const SendFn &send,
                 const ReadFn &read, const LogFn &log);

private:
    std::vector<uint32_t> code_;
    uint32_t code_ptr_ = 0;
    uint32_t start_ptr_ = 0;
    uint32_t starts_[kMacroCount] = {};
};

} // namespace tegra_gpu
