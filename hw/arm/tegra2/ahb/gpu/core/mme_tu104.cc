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

#include "mme_tu104.h"

#include <algorithm>
#include <cstdio>

namespace tegra_gpu {

namespace {

enum Reg : uint32_t {
    kR23 = 23,
    kZero = 24,
    kImm = 25,
    kImmPair = 26,
    kImm32 = 27,
    kLoad0 = 28,
    kLoad1 = 29,
};

enum AluOp : uint32_t {
    kAdd, kAddc, kSub, kSubb, kMul, kMulh, kMulu, kExtended,
    kClz, kSll, kSrl, kSra, kAnd, kNand, kOr, kXor,
    kMerge, kSlt, kSltu, kSle, kSleu, kSeq, kState, kLoop,
    kJal, kBlt, kBltu, kBle, kBleu, kBeq, kDread, kDwrite,
};

enum OutOp : uint32_t {
    kOutNone, kOutAlu0, kOutAlu1, kOutLoad0, kOutLoad1,
    kOutImm0, kOutImm1, kOutReserved, kOutImmHigh0, kOutImmHigh1, kOutImm32,
};

/* (ALU0, ALU1, OUT0, OUT1): 'U' always runs, 'T'/'F' depend on the predicate. */
const char *const kPredicateModes[16] = {
    "UUUU", "TTTT", "FFFF", "TTUU", "FFUU", "TFUU", "TUUU", "FUUU",
    "UUTT", "UUTF", "UUTU", "UUFT", "UUFF", "UUFU", "UUUT", "UUUF",
};

uint8_t predicate_mask(const char *mode, char expected)
{
    int mask = 0;
    for (int i = 0; i < 4; i++) {
        if (mode[i] != expected) {
            mask |= 1 << i;
        }
    }
    return (uint8_t)mask;
}

/* Bits [start, end] of the 96-bit value (w0 = bits 95:64). */
struct Raw {
    uint64_t hi; /* w0 */
    uint64_t lo; /* w1:w2 */
    uint32_t bits(int start, int end) const
    {
        int n = end - start + 1;
        uint64_t v;
        if (start >= 64) {
            v = hi >> (start - 64);
        } else if (end < 64) {
            v = lo >> start;
        } else {
            v = (lo >> start) | (hi << (64 - start));
        }
        return (uint32_t)(v & ((n >= 32) ? 0xFFFFFFFFu : ((1u << n) - 1)));
    }
};

bool eval_condition(uint32_t op, uint32_t x, uint32_t y)
{
    switch (op) {
    case kBlt: case kSlt: return (int32_t)x < (int32_t)y;
    case kBltu: case kSltu: return x < y;
    case kBle: case kSle: return (int32_t)x <= (int32_t)y;
    case kBleu: case kSleu: return x <= y;
    case kBeq: case kSeq: return x == y;
    default: return false;
    }
}

uint32_t clz32(uint32_t x)
{
    if (x == 0) {
        return 32;
    }
    uint32_t n = 0;
    while (!(x & 0x80000000u)) {
        x <<= 1;
        n++;
    }
    return n;
}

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

MmeTu104::MmeTu104()
    : code_(kCodeWords), decoded_(kInstructionCount), valid_(kInstructionCount, 0)
{
}

void MmeTu104::load_code(uint32_t word)
{
    uint32_t w = code_ptr_++;
    if (w < kCodeWords) {
        code_[w] = word;
        uint32_t idx = w / kWordsPerInstruction;
        if (idx < kInstructionCount) {
            valid_[idx] = 0;
        }
    }
}

void MmeTu104::save(SnapWriter &w) const
{
    save_code(w, code_);
    w.u32(code_ptr_);
    w.u32(start_ptr_);
    w.u32s(starts_, kMacroCount);
    w.u32s(data_ram_, kDataRamWords);
    w.u32(dma_addr_upper_);
    w.u32(dma_addr_lower_);
    w.u32(dma_ram_addr_);
    w.u64(fifo_.size());
    for (uint32_t v : fifo_) {
        w.u32(v);
    }
}

bool MmeTu104::load(SnapReader &r)
{
    if (!load_code_ram(r, code_)) {
        return false;
    }
    /* The decoded instructions are a cache of the code. */
    std::fill(valid_.begin(), valid_.end(), 0);
    code_ptr_ = r.u32();
    start_ptr_ = r.u32();
    r.u32s(starts_, kMacroCount);
    r.u32s(data_ram_, kDataRamWords);
    dma_addr_upper_ = r.u32();
    dma_addr_lower_ = r.u32();
    dma_ram_addr_ = r.u32();
    fifo_.clear();
    const size_t n = r.count(size_t(1) << 28, 4);
    for (size_t i = 0; i < n; i++) {
        fifo_.push_back(r.u32());
    }
    return r.ok();
}

const MmeTu104::Instruction &MmeTu104::get(uint32_t index)
{
    Instruction &in = decoded_[index];
    if (valid_[index]) {
        return in;
    }
    uint32_t w = index * kWordsPerInstruction;
    Raw b;
    b.hi = code_[w];
    b.lo = ((uint64_t)code_[w + 1] << 32) | code_[w + 2];

    in.end_next = b.bits(0, 0) != 0;
    in.pred_mode = b.bits(1, 4);
    in.pred = b.bits(5, 9);
    in.alu_op[0] = b.bits(10, 14);
    in.alu_dst[0] = b.bits(15, 19);
    in.alu_src0[0] = b.bits(20, 24);
    in.alu_src1[0] = b.bits(25, 29);
    in.imm[0] = (uint16_t)b.bits(30, 45);
    in.alu_op[1] = b.bits(46, 50);
    in.alu_dst[1] = b.bits(51, 55);
    in.alu_src0[1] = b.bits(56, 60);
    in.alu_src1[1] = b.bits(61, 65);
    in.imm[1] = (uint16_t)b.bits(66, 81);
    in.out_mthd[0] = b.bits(82, 84);
    in.out_emit[0] = b.bits(85, 88);
    in.out_mthd[1] = b.bits(89, 91);
    in.out_emit[1] = b.bits(92, 95);

    auto loads_reg = [&](uint32_t r) {
        return in.pred == r || in.alu_src0[0] == r || in.alu_src1[0] == r ||
               in.alu_src0[1] == r || in.alu_src1[1] == r;
    };
    auto loads_out = [&](uint32_t op) {
        return in.out_mthd[0] == op || in.out_emit[0] == op || in.out_mthd[1] == op ||
               in.out_emit[1] == op;
    };
    in.has_load0 = loads_reg(kLoad0) || loads_out(kOutLoad0);
    in.has_load1 = loads_reg(kLoad1) || loads_out(kOutLoad1);
    in.pred_mask_true = in.pred_mode == 0 ? 0xF : predicate_mask(kPredicateModes[in.pred_mode], 'T');
    in.pred_mask_false = in.pred_mode == 0 ? 0xF : predicate_mask(kPredicateModes[in.pred_mode], 'F');
    valid_[index] = 1;
    return in;
}

void MmeTu104::dma_method(uint32_t method, uint32_t value, const MemReadFn &mem_read,
                          const MemWriteFn &mem_write, const LogFn &log)
{
    dma_write(method, value, nullptr, mem_read, mem_write, log);
}

void MmeTu104::dma_write(uint32_t method, uint32_t data, std::deque<uint32_t> *fifo,
                         const MemReadFn &mem_read, const MemWriteFn &mem_write, const LogFn &log)
{
    auto say = [&](const char *fmt, uint32_t a, uint64_t b) {
        if (log) {
            char buf[160];
            snprintf(buf, sizeof(buf), fmt, a, (unsigned long long)b);
            log(buf);
        }
    };
    auto mem_addr = [&]() {
        return ((uint64_t)(dma_addr_upper_ & 0x1FFFF) << 32) | dma_addr_lower_;
    };
    auto rd_mem = [&](uint64_t va) -> uint32_t {
        uint32_t v = 0;
        if (!mem_read || !mem_read(va, v)) {
            say("MME DMA read from 0x%llx failed", 0, va);
            return 0;
        }
        return v;
    };
    auto wr_mem = [&](uint64_t va, uint32_t v) {
        if (!mem_write || !mem_write(va, v)) {
            say("MME DMA write to 0x%llx failed", 0, va);
        }
    };
    auto rd_ram = [&](uint32_t i) -> uint32_t {
        if (i < kDataRamWords) {
            return data_ram_[i];
        }
        say("MME DMA accessed data RAM word 0x%x, past its end", i, 0);
        return 0;
    };
    auto wr_ram = [&](uint32_t i, uint32_t v) {
        if (i < kDataRamWords) {
            data_ram_[i] = v;
        } else {
            say("MME DMA accessed data RAM word 0x%x, past its end", i, 0);
        }
    };

    switch (method) {
    case 0x550 / 4: dma_addr_upper_ = data; break;
    case 0x554 / 4: dma_addr_lower_ = data; break;
    case 0x558 / 4: dma_ram_addr_ = data; break;
    case 0x55C / 4: /* DMA_READ */
        for (uint32_t i = 0; i < data; i++) {
            wr_ram(dma_ram_addr_ + i, rd_mem(mem_addr() + (uint64_t)i * 4));
        }
        break;
    case 0x560 / 4: /* DMA_READ_FIFOED */
        for (uint32_t i = 0; i < data; i++) {
            uint32_t v = rd_mem(mem_addr() + (uint64_t)i * 4);
            if (fifo) {
                fifo->push_back(v);
            }
        }
        break;
    case 0x564 / 4: /* DMA_WRITE */
        for (uint32_t i = 0; i < data; i++) {
            wr_mem(mem_addr() + (uint64_t)i * 4, rd_ram(dma_ram_addr_ + i));
        }
        break;
    case 0x570 / 4: /* DMA_SYNC */
        wr_ram(dma_ram_addr_, data);
        break;
    case 0x56C / 4: /* DMA_SYSMEMBAR */
    case 0x574 / 4: /* SET_DATA_FIFO_CONFIG */
        break;
    default: /* DMA_REDUCTION etc. */
        say("MME DMA method 0x%x (0x%llx) is not implemented", method * 4, data);
        break;
    }
}

bool MmeTu104::execute(uint32_t index, const std::vector<uint32_t> &params, const SendFn &send,
                       const ReadFn &read, const MemReadFn &mem_read, const MemWriteFn &mem_write,
                       const LogFn &log)
{
    auto say = [&](const char *fmt, uint32_t a) {
        if (log) {
            char buf[160];
            snprintf(buf, sizeof(buf), fmt, a);
            log(buf);
        }
    };

    if (index >= kMacroCount) {
        say("tu104 macro index 0x%x out of range", index);
        return false;
    }
    uint32_t start = starts_[index];
    if (start >= kInstructionCount) {
        say("tu104 macro start 0x%x out of range", start);
        return false;
    }
    uint32_t instruction_count = kInstructionCount - start;

    fifo_.clear();
    bool has_arg0 = !params.empty();
    uint32_t arg0 = has_arg0 ? params[0] : 0;
    for (size_t i = 1; i < params.size(); i++) {
        fifo_.push_back(params[i]);
    }

    uint32_t regs[kR23 + 1] = {};
    uint32_t load0 = 0, load1 = 0, alu_res[2] = {0, 0}, carry = 0;
    uint32_t method_addr = 0, method_incr = 0;
    uint32_t ip = 0, next_ip = 0;
    bool stop = false, branch_taken = false, end_next = false;
    uint32_t loop_count = 0, loop_start = 0, loop_end = 0;
    bool ok = true;

    auto pop_param = [&]() -> uint32_t {
        if (has_arg0) {
            has_arg0 = false;
            return arg0;
        }
        if (fifo_.empty()) {
            say("tu104 macro attempted to fetch an inexistent argument (ip 0x%x)", ip);
            return 0;
        }
        uint32_t v = fifo_.front();
        fifo_.pop_front();
        return v;
    };

    for (uint32_t executed = 0;; executed++) {
        if (ip >= instruction_count) {
            say("tu104 macro instruction pointer 0x%x is out of range", ip);
            ok = false;
            break;
        }
        if (executed >= kMaxInstructionsPerCall) {
            say("tu104 macro exceeded %u instructions, aborting it", kMaxInstructionsPerCall);
            ok = false;
            break;
        }

        const Instruction inst = get(start + ip);

        next_ip = ip + 1;
        branch_taken = false;

        if (inst.has_load0) {
            load0 = pop_param();
        }
        if (inst.has_load1) {
            load1 = pop_param();
        }

        auto load_reg = [&](int imm_index, uint32_t reg) -> uint32_t {
            if (reg <= kR23) {
                return regs[reg];
            }
            switch (reg) {
            case kZero: return 0;
            case kImm: return (uint32_t)(int32_t)(int16_t)inst.imm[imm_index == 0 ? 0 : 1];
            case kImmPair:
                return (uint32_t)(int32_t)(int16_t)inst.imm[imm_index == 1 ? 0 : 1];
            case kImm32: return ((uint32_t)inst.imm[0] << 16) | inst.imm[1];
            case kLoad0: return load0;
            case kLoad1: return load1;
            default:
                say("tu104 macro used invalid register %u", reg);
                return 0;
            }
        };

        int pred = 0xF;
        if (inst.pred_mode != 0) {
            pred = load_reg(-1, inst.pred) != 0 ? inst.pred_mask_true : inst.pred_mask_false;
        }

        auto eval_alu = [&](int n) -> uint32_t {
            uint32_t op = inst.alu_op[n];
            uint16_t imm = inst.imm[n];
            uint32_t x = load_reg(n, inst.alu_src0[n]);
            uint32_t y = load_reg(n, inst.alu_src1[n]);
            uint32_t res = 0;

            switch (op) {
            case kAdd:
                res = x + y;
                carry = res < x ? 1u : 0u;
                break;
            case kAddc: res = x + y + carry; break;
            case kSub:
                res = x - y;
                carry = res > x ? 1u : 0u;
                break;
            case kSubb: res = x - y - carry; break;
            case kMul: {
                uint64_t p = (uint64_t)((int64_t)(int32_t)x * (int32_t)y);
                res = (uint32_t)p;
                carry = (uint32_t)(p >> 32);
                break;
            }
            case kMulh: res = carry; break;
            case kMulu: {
                uint64_t p = (uint64_t)x * y;
                res = (uint32_t)p;
                carry = (uint32_t)(p >> 32);
                break;
            }
            case kExtended:
                /* Only known op (0x1000, 1) is a barrier for DMA_READ_FIFOED;
                 * reads complete synchronously here. */
                if (x != 0x1000 || y != 1) {
                    say("tu104 macro used unknown extended operation 0x%x", x);
                }
                break;
            case kClz: res = clz32(x); break;
            case kSll: res = x << (y & 31); break;
            case kSrl: res = x >> (y & 31); break;
            case kSra: res = (uint32_t)((int32_t)x >> (y & 31)); break;
            case kAnd: res = x & y; break;
            case kNand: res = ~(x & y); break;
            case kOr: res = x | y; break;
            case kXor: res = x ^ y; break;
            case kMerge: {
                uint32_t dst_pos = (imm >> 10) & 0x3F;
                uint32_t bit_count = (imm >> 5) & 0x1F;
                uint32_t src_pos = imm & 0x1F;
                uint32_t mask = bit_count == 0 ? 0u : 0xFFFFFFFFu >> (32 - bit_count);
                uint32_t dst_mask = dst_pos < 32 ? mask << dst_pos : 0;
                uint32_t field = dst_pos < 32 ? ((y >> src_pos) & mask) << dst_pos : 0;
                res = (x & ~dst_mask) | field;
                break;
            }
            case kSlt: case kSltu: case kSle: case kSleu: case kSeq:
                res = eval_condition(op, x, y) ? 0xFFFFFFFFu : 0u;
                break;
            case kState:
                res = read ? read((uint16_t)(x + y)) : 0;
                break;
            case kLoop:
                if (x == 0) {
                    next_ip = ip + imm;
                    break;
                }
                loop_count = x - 1;
                loop_start = ip;
                loop_end = ip + imm - 1;
                break;
            case kJal:
                /* Bit 15 is always set by NVIDIA's compiler. */
                next_ip = ip + (imm & 0x7FFF);
                break;
            case kBlt: case kBltu: case kBle: case kBleu: case kBeq: {
                bool expect = (imm & 0x8000) != 0;
                if (eval_condition(op, x, y) == expect) {
                    int32_t offset = (int32_t)(imm & 0x1FFF) - (int32_t)((imm & 0x1000) << 1);
                    if ((uint16_t)offset == 0xF000) {
                        stop = true;
                        break;
                    }
                    next_ip = ip + (uint32_t)offset;
                    branch_taken = true;
                }
                break;
            }
            case kDread:
                if (x < kDataRamWords) {
                    res = data_ram_[x];
                } else {
                    say("tu104 macro accessed MME data RAM word 0x%x, past its end", x);
                }
                break;
            case kDwrite:
                if (x < kDataRamWords) {
                    data_ram_[x] = y;
                } else {
                    say("tu104 macro accessed MME data RAM word 0x%x, past its end", x);
                }
                break;
            }
            return res;
        };

        auto load_out = [&](uint32_t op) -> uint32_t {
            switch (op) {
            case kOutAlu0: return alu_res[0];
            case kOutAlu1: return alu_res[1];
            case kOutLoad0: return load0;
            case kOutLoad1: return load1;
            case kOutImm0: return inst.imm[0];
            case kOutImm1: return inst.imm[1];
            case kOutImmHigh0: return (uint32_t)inst.imm[0] >> 12;
            case kOutImmHigh1: return (uint32_t)inst.imm[1] >> 12;
            case kOutImm32: return ((uint32_t)inst.imm[0] << 16) | inst.imm[1];
            default:
                say("tu104 macro used invalid output operation %u", op);
                return 0;
            }
        };

        auto eval_out = [&](uint32_t mthd, uint32_t emit) {
            if (mthd != kOutNone) {
                uint32_t data = load_out(mthd);
                method_addr = data & 0xFFF;
                method_incr = (data >> 12) & 0xF;
            }
            if (emit != kOutNone) {
                uint32_t data = load_out(emit);
                if (is_dma_method(method_addr)) {
                    dma_write(method_addr, data, &fifo_, mem_read, mem_write, log);
                } else if (send) {
                    send(method_addr, data);
                }
                method_addr = (method_addr + method_incr) & 0x3FFF;
            }
        };

        bool alu0 = (pred & 1) != 0;
        bool alu1 = (pred & 2) != 0;

        if (alu0) {
            alu_res[0] = eval_alu(0);
        }
        if (alu1) {
            alu_res[1] = eval_alu(1);
        }
        if (alu0) {
            if (inst.alu_dst[0] <= kR23) {
                regs[inst.alu_dst[0]] = alu_res[0];
            }
        }
        if (alu1) {
            if (inst.alu_dst[1] <= kR23) {
                regs[inst.alu_dst[1]] = alu_res[1];
            }
        }
        if (pred & 4) {
            eval_out(inst.out_mthd[0], inst.out_emit[0]);
        }
        if (pred & 8) {
            eval_out(inst.out_mthd[1], inst.out_emit[1]);
        }

        if (end_next || stop) {
            break;
        }

        end_next = inst.end_next && !branch_taken;

        if (loop_count > 0 && ip == loop_end) {
            loop_count--;
            next_ip = loop_start + 1;
        }

        ip = next_ip;
    }

    fifo_.clear();
    return ok;
}

} // namespace tegra_gpu
