/*
 * Tegra X1 GM20B GPU core: channels (PFIFO/PBDMA front end).
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#include "channel.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <vector>

#include "core.h"

namespace tegra_gpu {

namespace {

/* Pushbuffer method header, SEC_OP field. */
enum SecOp : uint32_t {
    kGrp0UseTert = 0,
    kIncMethod = 1,
    kGrp2UseTert = 2,
    kNonIncMethod = 3,
    kImmdDataMethod = 4,
    kOneInc = 5,
    kEndPbSegment = 7,
};

/* Host (GPFIFO class) methods, as word offsets. */
enum HostMethod : uint32_t {
    kSetObject = 0x00,
    kSemaphoreA = 0x04,
    kSemaphoreB = 0x05,
    kSemaphoreC = 0x06,
    kSemaphoreD = 0x07,
    kNonStallInterrupt = 0x08,
    kNop = 0x02,
    kFbFlush = 0x09,
    kMemOpA = 0x0a,
    kMemOpB = 0x0b,
    kMemOpC = 0x0c,
    kMemOpD = 0x0d,
    kSetReference = 0x10,
    kSemAddrLo = 0x17,
    kSemAddrHi = 0x18,
    kSemPayloadLo = 0x19,
    kSemPayloadHi = 0x1a,
    kSemExecute = 0x1b,
    kWfi = 0x1e,
    kSyncpointA = 0x1c,
    kSyncpointB = 0x1d,
    kLoadMmeInstructionRamPointer = 0x45,
    kLoadMmeInstructionRam = 0x46,
    kLoadMmeStartAddressRamPointer = 0x47,
    kLoadMmeStartAddressRam = 0x48,
    kSetMmeShadowRamControl = 0x49,
};

enum SemaphoreOp : uint32_t {
    kSemAcquire = 1,
    kSemRelease = 2,
    kSemAcqGeq = 4,
    kSemAcqAnd = 8,
    kSemReduction = 16,
};

/* Longest pushbuffer segment we read in one go, in words. */
constexpr uint32_t kMaxSegmentWords = 0x200000;

} // namespace

Channel::Channel(Core &core, uint32_t id, uint64_t pdb, bool big_page_64k, uint32_t arch)
    : core_(core), id_(id), memory_(core.host(), pdb, big_page_64k, arch)
{
}

void Channel::save(SnapWriter &w) const
{
    w.u32(dma_.method);
    w.u32(dma_.subchannel);
    w.u32(dma_.count);
    w.boolean(dma_.non_incrementing);
    w.boolean(dma_.increment_once);
    w.u32s(host_regs_);
    for (const Engine *engine : subchannels_) {
        w.u32(engine ? engine->class_id() : 0);
    }
    w.u32(macro_method_);
    w.vec32(macro_params_);
    if (ampere()) {
        mme_tu104_.save(w);
    } else {
        mme_.save(w);
    }
    w.u64(engines_.size());
    for (const auto &[class_id, engine] : engines_) {
        w.u32(class_id);
        engine->save_state(w);
    }
}

bool Channel::load(SnapReader &r)
{
    dma_.method = r.u32();
    dma_.subchannel = r.u32() & 7;
    dma_.count = r.u32();
    dma_.non_incrementing = r.boolean();
    dma_.increment_once = r.boolean();
    r.u32s(host_regs_);
    uint32_t bound[8];
    for (uint32_t &class_id : bound) {
        class_id = r.u32();
    }
    macro_method_ = r.u32();
    r.vec32(macro_params_, size_t(1) << 24);
    if (!(ampere() ? mme_tu104_.load(r) : mme_.load(r))) {
        return false;
    }
    engines_.clear();
    subchannels_ = {};
    const size_t n = r.count(64, 4);
    for (size_t i = 0; i < n; i++) {
        const uint32_t class_id = r.u32();
        auto engine = make_engine(*this, class_id);
        if (!r.ok() || !engine->load_state(r)) {
            return false;
        }
        engines_[class_id] = std::move(engine);
    }
    for (size_t sc = 0; sc < subchannels_.size(); sc++) {
        if (bound[sc] != 0) {
            auto it = engines_.find(bound[sc]);
            if (it == engines_.end()) {
                return false;
            }
            subchannels_[sc] = it->second.get();
        }
    }
    return r.ok();
}

void Channel::submit(uint64_t gpfifo_base, uint32_t entries, uint32_t get, uint32_t put)
{
    if (entries == 0) {
        return;
    }
    memory_.flush_tlb();
    for (uint32_t i = get % entries; i != put % entries; i = (i + 1) % entries) {
        uint32_t entry[2];
        if (!memory_.read(gpfifo_base + uint64_t(i) * 8, entry, sizeof(entry))) {
            core_.log("gpu: ch%u: cannot read GPFIFO entry %u at 0x%llx", id_, i,
                      (unsigned long long)(gpfifo_base + uint64_t(i) * 8));
            return;
        }
        const uint64_t va = (entry[0] & ~3u) | (uint64_t(entry[1] & 0xff) << 32);
        const uint32_t words = (entry[1] >> 10) & 0x1fffff;
        if (words == 0) {
            /* Control entry (NOP, ILLEGAL, CRC check). */
            continue;
        }
        process_segment(va, words);
        for (auto &[id, engine] : engines_) {
            engine->on_segment_end();
        }
    }
    flush_pending();
}

void Channel::process_segment(uint64_t va, uint32_t words)
{
    if (words > kMaxSegmentWords) {
        core_.log("gpu: ch%u: pushbuffer segment of 0x%x words at 0x%llx is too long",
                  id_, words, (unsigned long long)va);
        return;
    }
    std::vector<uint32_t> buf(words);
    if (!memory_.read(va, buf.data(), words * sizeof(uint32_t))) {
        core_.log("gpu: ch%u: cannot read pushbuffer at 0x%llx (0x%x words)", id_,
                  (unsigned long long)va, words);
        return;
    }

    for (size_t i = 0; i < buf.size(); i++) {
        const uint32_t word = buf[i];
        if (dma_.count != 0) {
            if (const size_t n = data_run(&buf[i], buf.size() - i)) {
                i += n - 1;
                continue;
            }
            call_method(dma_.subchannel, dma_.method, word, dma_.count == 1);
            if (!dma_.non_incrementing) {
                dma_.method++;
            }
            if (dma_.increment_once) {
                dma_.non_incrementing = true;
            }
            dma_.count--;
            continue;
        }

        const uint32_t sec_op = word >> 29;
        const uint32_t method = word & 0xfff;
        const uint32_t subchannel = (word >> 13) & 0x7;
        const uint32_t count = (word >> 16) & 0x1fff;

        switch (sec_op) {
        case kIncMethod:
        case kNonIncMethod:
        case kOneInc:
            dma_.method = method;
            dma_.subchannel = subchannel;
            dma_.count = count;
            dma_.non_incrementing = sec_op == kNonIncMethod;
            dma_.increment_once = sec_op == kOneInc;
            break;
        case kImmdDataMethod:
            call_method(subchannel, method, count, true);
            break;
        case kEndPbSegment:
            return;
        case kGrp0UseTert:
            if (word == 0) {
                /* NOP */
                break;
            }
            [[fallthrough]];
        default:
            log_unimp("pushbuffer header 0x%08x", word);
            break;
        }
    }
}

size_t Channel::data_run(const uint32_t *data, size_t words)
{
    Engine *engine = subchannels_[dma_.subchannel];
    const uint32_t method = dma_.method;

    /* Not the first word of an increment-once run, and every word is traced. */
    if (dma_.count < 2 || words < 2 || (dma_.increment_once && !dma_.non_incrementing) ||
        !engine || core_.trace() || method < kFirstEngineMethod || method >= kFirstMacroMethod ||
        (ampere() && MmeTu104::is_dma_method(method))) {
        return 0;
    }
    const bool increment = !dma_.non_incrementing;
    const size_t n = engine->write_run(method, data, std::min<size_t>(words, dma_.count),
                                       increment, host_regs_[kSetMmeShadowRamControl]);
    if (increment) {
        dma_.method += n;
    }
    dma_.count -= n;
    return n;
}

void Channel::call_method(uint32_t subchannel, uint32_t method, uint32_t value, bool last_call)
{
    Engine *engine = subchannels_[subchannel];

    if (core_.trace()) {
        const char *target = method < kFirstEngineMethod ? "host"
                             : engine ? class_name(engine->class_id()) : "unbound";
        core_.log("gpu: ch%u sc%u %-7s %s 0x%03x (+0x%04x) = 0x%08x", id_, subchannel, target,
                  method < kFirstMacroMethod ? "mthd" : "macro", method, method * 4, value);
    }

    if (method < kFirstEngineMethod) {
        if (method == kSetObject) {
            const uint32_t class_id = value & 0xffff;
            auto &slot = engines_[class_id];
            if (!slot) {
                slot = make_engine(*this, class_id);
            }
            subchannels_[subchannel] = slot.get();
        }
        host_method(method, value);
    } else if (!engine && ampere() && subchannel == 4) {
        /* Turing and later GR channels have the GR copy engine on subchannel 4. */
        auto &slot = engines_[kClassDmaAmpere];
        if (!slot) {
            slot = make_engine(*this, kClassDmaAmpere);
        }
        subchannels_[subchannel] = slot.get();
        call_method(subchannel, method, value, last_call);
    } else if (!engine) {
        log_unimp("method 0x%03x on unbound subchannel %u", method, subchannel);
    } else if (method < kFirstMacroMethod) {
        if (ampere() && MmeTu104::is_dma_method(method)) {
            mme_tu104_.dma_method(method, value, mme_mem_read(), mme_mem_write(),
                                  [&](const char *msg) { log_unimp("mme: %s", msg); });
        }
        engine->write(method, value, host_regs_[kSetMmeShadowRamControl]);
    } else {
        macro_call(*engine, method, value, last_call);
    }
}

void Channel::macro_call(Engine &engine, uint32_t method, uint32_t value, bool last_call)
{
    if (macro_method_ == 0) {
        /* A call starts with the macro's method, its parameters follow on method + 1. */
        if (method & 1) {
            log_unimp("macro parameter 0x%03x without a macro call", method);
            return;
        }
        macro_method_ = method;
    } else if (method != macro_method_ && method != macro_method_ + 1) {
        log_unimp("macro call 0x%03x interrupted by 0x%03x", macro_method_, method);
        macro_method_ = method & ~1u;
        macro_params_.clear();
    }
    macro_params_.push_back(value);
    if (!last_call) {
        return;
    }

    const uint32_t index = (macro_method_ - kFirstMacroMethod) >> 1;
    macro_method_ = 0;
    if (ampere()) {
        if (!mme_tu104_.execute(
                index, macro_params_,
                [&](uint32_t m, uint32_t v) { macro_send(engine, m, v); },
                [&](uint32_t m) { return macro_read(engine, m); },
                mme_mem_read(), mme_mem_write(),
                [&](const char *msg) { log_unimp("mme: %s", msg); })) {
            log_once("mme: macro %u failed", index);
        }
    } else {
        mme_.execute(
            index, macro_params_,
            [&](uint32_t m, uint32_t v) { macro_send(engine, m, v); },
            [&](uint32_t m) { return macro_read(engine, m); },
            [&](const char *msg) { log_unimp("mme: %s", msg); });
    }
    macro_params_.clear();
    engine.on_macro_done();
}

void Channel::macro_send(Engine &engine, uint32_t method, uint32_t value)
{
    if (core_.trace()) {
        core_.log("gpu: ch%u     %-7s mme  0x%03x (+0x%04x) = 0x%08x", id_,
                  class_name(engine.class_id()), method, method * 4, value);
    }
    if (method < kFirstEngineMethod) {
        host_method(method, value);
    } else if (method < kFirstMacroMethod) {
        engine.write(method, value, host_regs_[kSetMmeShadowRamControl]);
    } else {
        log_unimp("mme: macro sent macro method 0x%03x", method);
    }
}

uint32_t Channel::macro_read(Engine &engine, uint32_t method)
{
    method &= 0xfff;
    if (method < kFirstEngineMethod) {
        return host_regs_[method];
    }
    if (method < kFirstMacroMethod) {
        return engine.reg(method);
    }
    return 0;
}

MmeTu104::MemReadFn Channel::mme_mem_read()
{
    return [this](uint64_t va, uint32_t &value) { return memory_.read(va, &value, sizeof(value)); };
}

MmeTu104::MemWriteFn Channel::mme_mem_write()
{
    return [this](uint64_t va, uint32_t value) { return mem_write(va, &value, sizeof(value)); };
}

void Channel::host_method(uint32_t method, uint32_t value)
{
    host_regs_[method] = value;

    switch (method) {
    case kSemaphoreD:
        semaphore(value);
        break;
    case kSemExecute:
        semaphore_ampere(value);
        break;
    case kNop:
    case kFbFlush:
    case kMemOpA:
    case kMemOpB:
    case kMemOpC:
    case kMemOpD:
    case kSetReference:
    case kWfi:
        trace("gpu: ch%u: host method 0x%02x = 0x%08x (no-op)", id_, method, value);
        break;
    case kSyncpointB:
        if (value & 1) {
            syncpt_incr((value >> 8) & 0xfff);
        } else {
            /* TODO: syncpoint wait. The CPU side waits too, so skipping is mostly harmless. */
        }
        break;
    case kNonStallInterrupt:
        log_unimp("host: non-stall interrupt");
        break;
    case kLoadMmeInstructionRamPointer:
        if (ampere()) {
            mme_tu104_.set_code_pointer(value);
        } else {
            mme_.set_code_pointer(value);
        }
        break;
    case kLoadMmeInstructionRam:
        if (ampere()) {
            mme_tu104_.load_code(value);
        } else {
            mme_.load_code(value);
        }
        break;
    case kLoadMmeStartAddressRamPointer:
        if (ampere()) {
            mme_tu104_.set_start_pointer(value);
        } else {
            mme_.set_start_pointer(value);
        }
        break;
    case kLoadMmeStartAddressRam:
        if (ampere()) {
            mme_tu104_.load_start(value);
        } else {
            mme_.load_start(value);
        }
        break;
    default:
        break;
    }
}

void Channel::semaphore(uint32_t control)
{
    const uint64_t va = (uint64_t(host_regs_[kSemaphoreA] & 0xff) << 32) |
                        (host_regs_[kSemaphoreB] & ~3u);
    const uint32_t payload = host_regs_[kSemaphoreC];
    const uint32_t operation = control & 0x1f;

    switch (operation) {
    case kSemRelease:
        if (control & (1u << 24)) {
            release_write(va, &payload, sizeof(payload));
        } else {
            uint64_t report[2] = { payload, timestamp() };
            release_write(va, report, sizeof(report));
        }
        break;
    case kSemAcquire:
    case kSemAcqGeq:
    case kSemAcqAnd: {
        uint32_t current = 0;
        const bool ok = wait([&] {
            memory_.read32(va, current);
            return operation == kSemAcquire ? current == payload
                   : operation == kSemAcqGeq ? int32_t(current - payload) >= 0
                   : (current & payload) != 0;
        });
        if (!ok) {
            log_unimp("host: semaphore acquire at 0x%llx not satisfied (0x%x vs 0x%x)",
                      (unsigned long long)va, current, payload);
        }
        break;
    }
    case kSemReduction: {
        uint32_t current = 0;
        memory_.read32(va, current);
        const bool is_signed = !(control & (1u << 31));
        uint32_t result;
        switch ((control >> 27) & 0xf) {
        case 0: result = is_signed ? uint32_t(std::min(int32_t(current), int32_t(payload)))
                                   : std::min(current, payload); break;
        case 1: result = is_signed ? uint32_t(std::max(int32_t(current), int32_t(payload)))
                                   : std::max(current, payload); break;
        case 2: result = current ^ payload; break;
        case 3: result = current & payload; break;
        case 4: result = current | payload; break;
        case 5: result = current + payload; break;
        case 6: result = current >= payload ? 0 : current + 1; break;
        case 7: result = current == 0 || current > payload ? payload : current - 1; break;
        default: log_unimp("host: semaphore reduction %u", (control >> 27) & 0xf); return;
        }
        memory_.write32(va, result);
        break;
    }
    default:
        log_unimp("host: semaphore operation 0x%x", operation);
        break;
    }
}

/* Ampere SEM_ADDR/SEM_PAYLOAD/SEM_EXECUTE. */
void Channel::semaphore_ampere(uint32_t control)
{
    const uint64_t va = (uint64_t(host_regs_[kSemAddrHi] & 0x1ffffff) << 32) |
                        (host_regs_[kSemAddrLo] & ~3u);
    const bool wide = control & (1u << 24);
    const uint64_t payload = host_regs_[kSemPayloadLo] |
                             (wide ? uint64_t(host_regs_[kSemPayloadHi]) << 32 : 0);
    const uint32_t operation = control & 7;

    switch (operation) {
    case 1: /* RELEASE */
        if (wide) {
            release_write(va, &payload, sizeof(payload));
        } else {
            const uint32_t p32 = uint32_t(payload);
            release_write(va, &p32, sizeof(p32));
        }
        if (control & (1u << 25)) {
            const uint64_t ts = timestamp();
            release_write(va + 8, &ts, sizeof(ts));
        }
        break;
    case 0: /* ACQUIRE (equal) */
    case 2: /* ACQ_STRICT_GEQ */
    case 3: /* ACQ_CIRC_GEQ */
    case 4: /* ACQ_AND */
    case 5: { /* ACQ_NOR */
        uint64_t current = 0;
        const uint64_t mask = wide ? ~0ULL : 0xffffffffULL;
        const bool ok = wait([&] {
            memory_.read(va, &current, wide ? 8 : 4);
            switch (operation) {
            case 0: return current == payload;
            case 2: return wide ? int64_t(current - payload) >= 0
                                : int32_t(uint32_t(current) - uint32_t(payload)) >= 0;
            case 3: return ((current - payload) & mask) < ((mask >> 1) + 1);
            case 4: return (current & payload) != 0;
            default: return ((current | payload) & mask) == 0;
            }
        });
        if (!ok) {
            log_once("host: semaphore acquire op %u at 0x%llx not satisfied (0x%llx vs 0x%llx)",
                     operation, (unsigned long long)va, (unsigned long long)current,
                     (unsigned long long)payload);
        }
        break;
    }
    default:
        log_unimp("host: sem_execute operation %u", operation);
        break;
    }
}

/* Stall this channel until @ready holds. False if the host gave up. */
bool Channel::wait(const std::function<bool()> &ready)
{
    if (ready()) {
        core_.memory_changed();
        return true;
    }
    const TegraGpuHost &host = core_.host();
    if (!host.wait) {
        return false;
    }
    /* What came before the acquire is visible to the others. */
    flush_pending();
    const bool done = host.wait(host.opaque, id_, [](void *arg) {
        return (*static_cast<const std::function<bool()> *>(arg))();
    }, const_cast<std::function<bool()> *>(&ready));
    /* What was waited for can be data that later work uses. */
    core_.memory_changed();
    return done;
}

void Channel::flush_pending()
{
    for (auto &[id, engine] : engines_) {
        engine->flush_pending();
    }
}

void Channel::syncpt_incr(uint32_t id)
{
    flush_pending();
    core_.syncpt_incr(id);
}

bool Channel::mem_write(uint64_t va, const void *buf, size_t len)
{
    if (!memory_.write(va, buf, len)) {
        core_.log("gpu: ch%u: write to unmapped 0x%llx", id_, (unsigned long long)va);
        return false;
    }
    return true;
}

void Channel::mem_write_words(uint64_t va, const uint32_t *words, size_t n)
{
    if (n > 1 && memory_.write(va, words, n * sizeof(uint32_t))) {
        return;
    }
    /* One, or part is unmapped: write and report word by word. */
    for (size_t i = 0; i < n; i++) {
        mem_write(va + i * sizeof(uint32_t), &words[i], sizeof(uint32_t));
    }
}

bool Channel::render_condition(uint64_t va, uint32_t mode)
{
    enum : uint32_t { kNever, kAlways, kConditional, kIfEqual, kIfNotEqual };
    if (mode == kNever || mode == kAlways) {
        return mode == kAlways;
    }
    if (mode > kIfNotEqual) {
        log_unimp("host: render enable mode %u", mode);
        return true;
    }
    /* Two reports of 16 bytes: a 64-bit value each, and a timestamp. */
    uint32_t report[8] = {};
    const size_t size = mode == kConditional ? 16 : 32;
    core_.buffers().on_access(memory_.pdb(), va, size, false);
    if (!memory_.read(va, report, size)) {
        log_unimp("host: cannot read render condition at 0x%llx", (unsigned long long)va);
        return true;
    }
    if (mode == kConditional) {
        return report[0] || report[1];
    }
    const bool equal = report[0] == report[4] && report[1] == report[5];
    return equal == (mode == kIfEqual);
}

bool Channel::release_write(uint64_t va, const void *buf, size_t len)
{
    flush_pending();
    core_.flush_visible();
    return mem_write(va, buf, len);
}

uint64_t Channel::timestamp() const
{
    return core_.timestamp();
}

void Channel::log_unimp(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    core_.log_once("gpu: ch%u: unimplemented: %s", id_, buf);
}

void Channel::log_once(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    core_.log_once("gpu: ch%u: %s", id_, buf);
}

} // namespace tegra_gpu

namespace tegra_gpu {

void Channel::trace(const char *fmt, ...)
{
    if (!core_.trace()) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    core_.vlog(fmt, ap);
    va_end(ap);
}

} // namespace tegra_gpu
