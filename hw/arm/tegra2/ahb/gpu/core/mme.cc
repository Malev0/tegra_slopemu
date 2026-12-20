/*
 * Tegra X1 GM20B GPU core: MME (macro method expander) interpreter.
 *
 * Based on yuzu's video_core/macro/macro_interpreter.cpp
 * (Copyright 2020 yuzu Emulator Project, GPL-2.0-or-later).
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#include "mme.h"

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdio>
#include <optional>

namespace tegra_gpu {

namespace {

enum Operation : uint32_t {
    kOpAlu = 0,
    kOpAddImmediate = 1,
    kOpExtractInsert = 2,
    kOpExtractShiftLeftImmediate = 3,
    kOpExtractShiftLeftRegister = 4,
    kOpRead = 5,
    kOpBranch = 7,
};

enum AluOperation : uint32_t {
    kAluAdd = 0,
    kAluAddWithCarry = 1,
    kAluSubtract = 2,
    kAluSubtractWithBorrow = 3,
    kAluXor = 8,
    kAluOr = 9,
    kAluAnd = 10,
    kAluAndNot = 11,
    kAluNand = 12,
};

enum ResultOperation : uint32_t {
    kResIgnoreAndFetch = 0,
    kResMove = 1,
    kResMoveAndSetMethod = 2,
    kResFetchAndSend = 3,
    kResMoveAndSend = 4,
    kResFetchAndSetMethod = 5,
    kResMoveAndSetMethodFetchAndSend = 6,
    kResMoveAndSetMethodSend = 7,
};

struct Opcode {
    uint32_t raw;

    uint32_t operation() const { return raw & 0x7; }
    uint32_t result_operation() const { return (raw >> 4) & 0x7; }
    bool branch_not_zero() const { return (raw >> 4) & 0x1; }
    /* A branch with the annul bit has no delay slot. */
    bool branch_annul() const { return (raw >> 5) & 0x1; }
    bool is_exit() const { return (raw >> 7) & 0x1; }
    uint32_t dst() const { return (raw >> 8) & 0x7; }
    uint32_t src_a() const { return (raw >> 11) & 0x7; }
    uint32_t src_b() const { return (raw >> 14) & 0x7; }
    /* Signed 18-bit immediate, overlapping src_b and the ALU operation. */
    int32_t immediate() const { return int32_t(raw) >> 14; }
    uint32_t alu_operation() const { return (raw >> 17) & 0x1f; }
    uint32_t bf_src_bit() const { return (raw >> 17) & 0x1f; }
    uint32_t bf_size() const { return (raw >> 22) & 0x1f; }
    uint32_t bf_dst_bit() const { return (raw >> 27) & 0x1f; }
    uint32_t bf_mask() const { return (1u << bf_size()) - 1; }
};

/* Upper bound on executed instructions, against runaway macros. */
constexpr uint64_t kMaxSteps = 1u << 24;

class Interpreter {
public:
    Interpreter(const std::vector<uint32_t> &code, uint32_t start,
                const std::vector<uint32_t> &params, const Mme::SendFn &send,
                const Mme::ReadFn &read, const Mme::LogFn &log)
        : code_(code), pc_(start), params_(params), send_(send), read_(read), log_(log)
    {
        regs_[1] = params.empty() ? 0 : params[0];
    }

    bool run()
    {
        while (!failed_ && step(false)) {
            if (++steps_ > kMaxSteps) {
                fail("macro at 0x%x does not terminate", start_);
            }
        }
        return !failed_;
    }

private:
    bool step(bool is_delay_slot)
    {
        const uint32_t base = pc_;
        const Opcode op{ code_[pc_ % code_.size()] };
        pc_++;
        if (delayed_pc_) {
            pc_ = *delayed_pc_;
            delayed_pc_.reset();
        }

        switch (op.operation()) {
        case kOpAlu:
            result(op.result_operation(), op.dst(),
                   alu(op.alu_operation(), reg(op.src_a()), reg(op.src_b())));
            break;
        case kOpAddImmediate:
            result(op.result_operation(), op.dst(), reg(op.src_a()) + op.immediate());
            break;
        case kOpExtractInsert: {
            uint32_t dst = reg(op.src_a());
            const uint32_t src = (reg(op.src_b()) >> op.bf_src_bit()) & op.bf_mask();
            dst &= ~(op.bf_mask() << op.bf_dst_bit());
            dst |= src << op.bf_dst_bit();
            result(op.result_operation(), op.dst(), dst);
            break;
        }
        case kOpExtractShiftLeftImmediate: {
            const uint32_t shift = reg(op.src_a());
            const uint32_t src = reg(op.src_b());
            result(op.result_operation(), op.dst(),
                   ((src >> shift) & op.bf_mask()) << op.bf_dst_bit());
            break;
        }
        case kOpExtractShiftLeftRegister: {
            const uint32_t shift = reg(op.src_a());
            const uint32_t src = reg(op.src_b());
            result(op.result_operation(), op.dst(),
                   ((src >> op.bf_src_bit()) & op.bf_mask()) << shift);
            break;
        }
        case kOpRead:
            result(op.result_operation(), op.dst(), read_(reg(op.src_a()) + op.immediate()));
            break;
        case kOpBranch: {
            if (is_delay_slot) {
                fail("branch in a delay slot at 0x%x", base);
                return false;
            }
            const uint32_t value = reg(op.src_a());
            const bool taken = op.branch_not_zero() ? value != 0 : value == 0;
            if (taken) {
                const uint32_t target = base + op.immediate();
                if (op.branch_annul()) {
                    pc_ = target;
                    return true;
                }
                delayed_pc_ = target;
                return step(true);
            }
            break;
        }
        default:
            fail("invalid macro operation %u at 0x%x", op.operation(), base);
            return false;
        }

        /* Exit has a delay slot; inside a delay slot it does not exit. */
        if (op.is_exit() && !is_delay_slot) {
            step(true);
            return false;
        }
        return true;
    }

    uint32_t alu(uint32_t operation, uint32_t a, uint32_t b)
    {
        switch (operation) {
        case kAluAdd: {
            const uint64_t r = uint64_t(a) + b;
            carry_ = r > 0xffffffffu;
            return uint32_t(r);
        }
        case kAluAddWithCarry: {
            const uint64_t r = uint64_t(a) + b + (carry_ ? 1 : 0);
            carry_ = r > 0xffffffffu;
            return uint32_t(r);
        }
        case kAluSubtract: {
            const uint64_t r = uint64_t(a) - b;
            carry_ = r < 0x100000000ull;
            return uint32_t(r);
        }
        case kAluSubtractWithBorrow: {
            const uint64_t r = uint64_t(a) - b - (carry_ ? 0 : 1);
            carry_ = r < 0x100000000ull;
            return uint32_t(r);
        }
        case kAluXor: return a ^ b;
        case kAluOr: return a | b;
        case kAluAnd: return a & b;
        case kAluAndNot: return a & ~b;
        case kAluNand: return ~(a & b);
        default:
            fail("invalid ALU operation %u", operation);
            return 0;
        }
    }

    void result(uint32_t operation, uint32_t dst, uint32_t value)
    {
        switch (operation) {
        case kResIgnoreAndFetch:
            set_reg(dst, fetch());
            break;
        case kResMove:
            set_reg(dst, value);
            break;
        case kResMoveAndSetMethod:
            set_reg(dst, value);
            method_ = value;
            break;
        case kResFetchAndSend:
            set_reg(dst, fetch());
            send(value);
            break;
        case kResMoveAndSend:
            set_reg(dst, value);
            send(value);
            break;
        case kResFetchAndSetMethod:
            set_reg(dst, fetch());
            method_ = value;
            break;
        case kResMoveAndSetMethodFetchAndSend:
            set_reg(dst, value);
            method_ = value;
            send(fetch());
            break;
        case kResMoveAndSetMethodSend:
            set_reg(dst, value);
            method_ = value;
            send((value >> 12) & 0x3f);
            break;
        }
    }

    /* Method address register: method in bits 0-11, increment in 12-17. */
    void send(uint32_t value)
    {
        send_(method_ & 0xfff, value);
        const uint32_t next = ((method_ & 0xfff) + ((method_ >> 12) & 0x3f)) & 0xfff;
        method_ = (method_ & ~0xfffu) | next;
    }

    uint32_t fetch()
    {
        if (next_param_ >= params_.size()) {
            fail("macro at 0x%x fetched more than %zu parameters", start_, params_.size());
            return 0;
        }
        return params_[next_param_++];
    }

    uint32_t reg(uint32_t r) const { return regs_[r]; }
    void set_reg(uint32_t r, uint32_t value)
    {
        if (r != 0) {
            regs_[r] = value;
        }
    }

    void fail(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
    {
        if (failed_) {
            return;
        }
        char buf[200];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        log_(buf);
        failed_ = true;
    }

    const std::vector<uint32_t> &code_;
    uint32_t pc_;
    const uint32_t start_ = pc_;
    const std::vector<uint32_t> &params_;
    const Mme::SendFn &send_;
    const Mme::ReadFn &read_;
    const Mme::LogFn &log_;

    std::array<uint32_t, 8> regs_{};
    std::optional<uint32_t> delayed_pc_;
    uint32_t method_ = 0;
    size_t next_param_ = 1; /* $r1 already holds the first parameter. */
    bool carry_ = false;
    bool failed_ = false;
    uint64_t steps_ = 0;
};

} // namespace

namespace {

/* The instruction RAM without its zero tail. */
void save_code(SnapWriter &w, const std::vector<uint32_t> &code)
{
    size_t n = code.size();
    while (n > 0 && code[n - 1] == 0) {
        n--;
    }
    w.u64(n);
    w.u32s(code.data(), n);
}

bool load_code_ram(SnapReader &r, std::vector<uint32_t> &code)
{
    const size_t n = r.count(code.size(), 4);
    std::fill(code.begin(), code.end(), 0);
    r.u32s(code.data(), n);
    return r.ok();
}

} // namespace

void Mme::save(SnapWriter &w) const
{
    save_code(w, code_);
    w.u32(code_ptr_);
    w.u32(start_ptr_);
    w.u32s(starts_, kMacroCount);
}

bool Mme::load(SnapReader &r)
{
    if (!load_code_ram(r, code_)) {
        return false;
    }
    code_ptr_ = r.u32();
    start_ptr_ = r.u32();
    r.u32s(starts_, kMacroCount);
    return r.ok();
}

bool Mme::execute(uint32_t index, const std::vector<uint32_t> &params, const SendFn &send,
                  const ReadFn &read, const LogFn &log)
{
    return Interpreter(code_, starts_[index % kMacroCount], params, send, read, log).run();
}

} // namespace tegra_gpu
