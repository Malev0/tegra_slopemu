/*
 * Tegra X1 / GA10B GPU core: compute classes.
 *
 * Handling of Ampere QMD v3 dispatch ported from Ryujinx/Seriyounce
 * (Engine/Compute/ComputeClass.cs, ComputeQmdV3.cs; Copyright Ryujinx Team
 * and Contributors, MIT).
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#include <algorithm>
#include <cinttypes>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "channel.h"
#include "core.h"
#include "engine.h"
#include "i2m.h"
#include "renderer.h"
#include "shader.h"
#include "../../../include/t239_perf.h"

namespace tegra_gpu {

namespace {

/* Methods, as word offsets (the C# state uses byte offsets). */
enum : uint32_t {
    kSendPcasA = 0xad,
    kSendSignalingPcasB = 0xaf,
    kSendSignalingPcas2B = 0xb0,
    kSetInlineQmdAddressA = 0xc6,
    kSetInlineQmdAddressB = 0xc7,
    kLoadInlineQmdData0 = 0xc8,
    kTexSamplerAddress = 0x557,
    kTexSamplerLimit = 0x559,
    kTexHeaderAddress = 0x55d,
    kTexHeaderLimit = 0x55f,
    kReportSemaphoreA = 0x6c0, /* address high, then low at 0x6c1 */
    kReportSemaphoreC = 0x6c2, /* payload */
    kRenderEnableA = 0x554, /* address high, low, mode */
    kRenderEnableC = 0x556,
    kReportSemaphoreD = 0x6c3, /* operation, triggers */
};

constexpr uint32_t kQmdSize = 0x100;
constexpr uint32_t kQmdWords = kQmdSize / 4;
constexpr uint32_t kLoadInlineQmdDataLast = kLoadInlineQmdData0 + kQmdWords - 1;
constexpr int kMaxQmdChainDepth = 64;
constexpr uint32_t kConstantBufferCount = 8;
constexpr size_t kMaxProgramDump = 64 * 1024;

enum class QmdAction {
    Nop,
    Invalidate,
    Schedule,
    InvalidateCopySchedule,
    IncrementPut,
    DecrementDependence,
    IncrementDependence,
    Unsupported,
};

struct QmdRelease {
    uint64_t address;
    uint64_t payload;
    bool enable;
    bool reduction_enable;
    uint32_t reduction_op;
    bool reduction_signed;
    bool payload64;
    uint32_t structure_size;
};

/* Ampere queue meta data, version 3. */
struct QmdV3 {
    uint32_t words[kQmdWords];

    bool bit(uint32_t b) const { return (words[b >> 5] >> (b & 31)) & 1; }
    uint32_t range(uint32_t upper, uint32_t lower) const
    {
        const uint32_t mask = UINT32_MAX >> (32 - (upper - lower + 1));
        return (words[lower >> 5] >> (lower & 31)) & mask;
    }

    uint32_t dependence_counter() const { return range(157, 142); }
    bool sampler_index_via_header_index() const { return bit(382); }
    uint32_t raster_width() const { return range(415, 384); }
    uint32_t raster_height() const { return range(431, 416); }
    uint32_t raster_depth() const { return range(463, 448); }
    uint32_t dependent0_pointer() const { return range(511, 480); }
    bool dependent0_enable() const { return bit(512); }
    uint32_t dependent0_action() const { return range(515, 513); }
    bool dependent1_enable() const { return bit(517); }
    uint32_t shared_memory_size() const { return range(561, 544); }
    uint32_t version() const { return range(579, 576); }
    uint32_t major_version() const { return range(583, 580); }
    uint32_t thread_dim0() const { return range(607, 592); }
    uint32_t thread_dim1() const { return range(623, 608); }
    uint32_t thread_dim2() const { return range(639, 624); }
    uint32_t local_memory_low() const { return range(759, 736); }
    uint32_t local_memory_high() const { return range(1623, 1600); }
    uint64_t program_address() const
    {
        return range(1567, 1536) | (uint64_t(range(1584, 1568)) << 32);
    }
    bool cbuf_valid(uint32_t i) const { return bit(640 + i); }
    uint64_t cbuf_address(uint32_t i) const
    {
        return range(1055 + i * 64, 1024 + i * 64) |
               (uint64_t(range(1072 + i * 64, 1056 + i * 64)) << 32);
    }
    uint32_t cbuf_size(uint32_t i) const { return range(1087 + i * 64, 1075 + i * 64) << 4; }

    QmdRelease release(uint32_t index) const
    {
        /* RELEASE0 and RELEASE1 are consecutive at bit 768, RELEASE2 sits at bit 1664. */
        const uint32_t base_bit = index == 0 ? 768 : index == 1 ? 896 : 1664;
        const uint32_t w = base_bit >> 5;
        const uint32_t control = words[w + 1];
        QmdRelease r;
        r.address = words[w] | (uint64_t(control & 0xff) << 32);
        r.payload = words[w + 2] | (uint64_t(words[w + 3]) << 32);
        r.enable = control & (1u << 23);
        r.reduction_op = (control >> 20) & 7;
        r.reduction_signed = ((control >> 24) & 3) == 1;
        r.reduction_enable = control & (1u << 26);
        r.payload64 = control & (1u << 29);
        r.structure_size = (control >> 30) & 3;
        return r;
    }
};

QmdAction from_dependent_action(uint32_t action)
{
    switch (action) {
    case 0: return QmdAction::IncrementPut;
    case 1: return QmdAction::Schedule;
    case 3: return QmdAction::InvalidateCopySchedule;
    case 4: return QmdAction::DecrementDependence;
    default: return QmdAction::Unsupported;
    }
}

QmdAction from_pcas_action(uint32_t action)
{
    switch (action) {
    case 0: return QmdAction::Nop;
    case 1: return QmdAction::Invalidate;
    case 2:
    case 9: return QmdAction::Schedule;
    case 3:
    case 0xa:
    case 0xb: return QmdAction::InvalidateCopySchedule;
    case 6: return QmdAction::IncrementPut;
    case 7: return QmdAction::DecrementDependence;
    case 8: return QmdAction::Nop;
    case 0xc: return QmdAction::IncrementDependence;
    default: return QmdAction::Unsupported;
    }
}

/* Reduction ops, in the SET_REPORT_SEMAPHORE_D encoding. */
uint64_t reduce(uint32_t op, uint64_t current, uint64_t value, bool is_signed, bool is64)
{
    const int shift = is64 ? 0 : 32;
    const int64_t s_cur = int64_t(current << shift) >> shift;
    const int64_t s_val = int64_t(value << shift) >> shift;
    uint64_t result;

    switch (op) {
    case 0: result = current + value; break;
    case 1: result = is_signed ? uint64_t(std::min(s_cur, s_val)) : std::min(current, value); break;
    case 2: result = is_signed ? uint64_t(std::max(s_cur, s_val)) : std::max(current, value); break;
    case 3: result = current >= value ? 0 : current + 1; break;
    case 4: result = (current == 0 || current > value) ? value : current - 1; break;
    case 5: result = current & value; break;
    case 6: result = current | value; break;
    default: result = current ^ value; break;
    }
    return is64 ? result : uint32_t(result);
}

class ComputeEngine : public Engine {
public:
    ComputeEngine(Channel &channel, uint32_t class_id)
        : Engine(channel, class_id), i2m_(channel), ampere_(class_id == kClassComputeAmpere) {}

    void on_segment_end() override
    {
        if (!ampere_) {
            return;
        }
        /* Like the C# GPFifo processor, complete the launched QMDs after each segment. */
        while (!completions_.empty()) {
            const auto [address, depth] = completions_.front();
            completions_.pop_front();
            QmdV3 qmd;
            if (!channel_.memory().read(address, &qmd, sizeof(qmd))) {
                channel_.log_unimp("compute: cannot read QMD 0x%" PRIx64 " to complete it", address);
                continue;
            }
            complete_qmd(qmd, depth);
        }
    }

protected:
    void save_private(SnapWriter &w) const override
    {
        i2m_.save(w);
        w.u32s(inline_qmd_, kQmdWords);
        w.u64(entries_.size());
        for (const auto &[address, entry] : entries_) {
            w.u64(address);
            w.boolean(entry.scheduled);
            w.u32(uint32_t(entry.dependence));
        }
        w.u64(completions_.size());
        for (const auto &[address, depth] : completions_) {
            w.u64(address);
            w.u32(uint32_t(depth));
        }
    }

    bool load_private(SnapReader &r) override
    {
        if (!i2m_.load(r)) {
            return false;
        }
        r.u32s(inline_qmd_, kQmdWords);
        entries_.clear();
        const size_t n_entries = r.count(size_t(1) << 24, 13);
        for (size_t i = 0; i < n_entries; i++) {
            const uint64_t address = r.u64();
            QmdEntry &entry = entries_[address];
            entry.scheduled = r.boolean();
            entry.dependence = int(r.u32());
        }
        completions_.clear();
        const size_t n_completions = r.count(size_t(1) << 24, 12);
        for (size_t i = 0; i < n_completions; i++) {
            const uint64_t address = r.u64();
            completions_.emplace_back(address, int(r.u32()));
        }
        /* All zero: never written. */
        render_enabled_ = (!reg(kRenderEnableC) && !reg64(kRenderEnableA)) ||
                          channel_.render_condition(reg64(kRenderEnableA), reg(kRenderEnableC));
        return r.ok();
    }

    size_t on_write_run(uint32_t method, const uint32_t *data, size_t count, bool increment,
                        uint32_t shadow_control) override
    {
        const size_t n = i2m_.run_length(method, count, increment);
        if (n) {
            store_run(method, data, n, increment, shadow_control);
            i2m_.load_run(data, n);
        }
        return n;
    }

    void on_write(uint32_t method, uint32_t value) override
    {
        if (i2m_.write(*this, method, value)) {
            return;
        }
        if (!ampere_) {
            return;
        }
        if (method >= kSetInlineQmdAddressA && method <= kLoadInlineQmdDataLast) {
            write_inline_qmd(method, value);
            return;
        }
        switch (method) {
        case kSendSignalingPcasB:
            send_signaling_pcas_b(value);
            break;
        case kSendSignalingPcas2B:
            send_signaling_pcas2_b(value);
            break;
        case kReportSemaphoreD:
            report_semaphore(value);
            break;
        case kRenderEnableC:
            render_enabled_ = channel_.render_condition(reg64(kRenderEnableA), value);
            break;
        default:
            break;
        }
    }

private:
    bool render_enabled_ = true;

    struct QmdEntry {
        bool scheduled = false;
        int dependence = 0;
    };

    void write_inline_qmd(uint32_t method, uint32_t value)
    {
        if (method == kSetInlineQmdAddressA || method == kSetInlineQmdAddressB) {
            return; /* read back from the registers */
        }
        inline_qmd_[method - kLoadInlineQmdData0] = value;
        if (method == kLoadInlineQmdDataLast) {
            const uint64_t address =
                ((uint64_t(reg(kSetInlineQmdAddressA)) << 32) | reg(kSetInlineQmdAddressB)) << 8;
            channel_.mem_write(address, inline_qmd_, sizeof(inline_qmd_));
            apply_qmd_action(address, QmdAction::Schedule, 0);
        }
    }

    void send_signaling_pcas_b(uint32_t value)
    {
        const bool invalidate = value & 1;
        const bool schedule = value & 2;
        const QmdAction action =
            schedule ? (invalidate ? QmdAction::InvalidateCopySchedule : QmdAction::Schedule)
                     : (invalidate ? QmdAction::Invalidate : QmdAction::Nop);
        apply_qmd_action(uint64_t(reg(kSendPcasA)) << 8, action, 0);
    }

    void send_signaling_pcas2_b(uint32_t value)
    {
        const QmdAction action = from_pcas_action(value & 0xf);
        if (action == QmdAction::Unsupported) {
            channel_.log_unimp("compute: PCAS action 0x%x", value & 0xf);
            return;
        }
        apply_qmd_action(uint64_t(reg(kSendPcasA)) << 8, action, 0);
    }

    void report_semaphore(uint32_t control)
    {
        if ((control & 0x3) != 0) {
            channel_.log_unimp("compute: report semaphore operation %u", control & 0x3);
            return;
        }
        const uint64_t va = (uint64_t(reg(kReportSemaphoreA) & 0xff) << 32) | reg(kReportSemaphoreA + 1);
        release_semaphore(va, reg(kReportSemaphoreC), control & (1u << 3), (control >> 9) & 7,
                          ((control >> 17) & 3) == 1, false, !(control & (1u << 28)));
    }

    void release_semaphore(uint64_t address, uint64_t payload, bool reduction, uint32_t op,
                           bool is_signed, bool payload64, bool four_words)
    {
        if (!payload64) {
            payload = uint32_t(payload);
        }
        if (reduction) {
            channel_.flush_pending();
            uint64_t current = 0;
            if (!channel_.memory().read(address, &current, payload64 ? 8 : 4)) {
                channel_.log_unimp("compute: cannot read semaphore 0x%" PRIx64 " to reduce it", address);
                return;
            }
            payload = reduce(op, current, payload, is_signed, payload64);
        }

        uint64_t buf[2] = { 0, 0 };
        size_t len;
        if (payload64) {
            buf[0] = payload;
            len = 8;
        } else {
            buf[0] = uint32_t(payload); /* high word of the first qword is zero */
            len = 4;
        }
        if (four_words) {
            buf[1] = channel_.timestamp();
            len = 16;
        }
        channel_.release_write(address, buf, len);
    }

    void apply_qmd_action(uint64_t address, QmdAction action, int depth)
    {
        if (depth > kMaxQmdChainDepth) {
            channel_.log_unimp("compute: dependent QMD chain too deep at 0x%" PRIx64, address);
            return;
        }

        switch (action) {
        case QmdAction::Schedule:
        case QmdAction::InvalidateCopySchedule: {
            QmdV3 qmd;
            if (!channel_.memory().read(address, &qmd, sizeof(qmd))) {
                channel_.log_unimp("compute: cannot read QMD 0x%" PRIx64, address);
                return;
            }
            QmdEntry &entry = entries_[address];
            if (entry.scheduled) {
                channel_.log_unimp("compute: QMD 0x%" PRIx64 " scheduled again while waiting on %d dependencies",
                                   address, entry.dependence);
            }
            entry.scheduled = true;
            entry.dependence += int(qmd.dependence_counter());
            try_run_qmd(address, depth);
            break;
        }
        case QmdAction::DecrementDependence:
            entries_[address].dependence--;
            try_run_qmd(address, depth);
            break;
        case QmdAction::IncrementDependence:
            entries_[address].dependence++;
            break;
        case QmdAction::IncrementPut:
            channel_.log_unimp("compute: queue QMD put increment on 0x%" PRIx64, address);
            break;
        case QmdAction::Unsupported:
            channel_.log_unimp("compute: unsupported dependent QMD action on 0x%" PRIx64, address);
            break;
        case QmdAction::Nop:
        case QmdAction::Invalidate:
            break;
        }
    }

    void try_run_qmd(uint64_t address, int depth)
    {
        auto it = entries_.find(address);
        if (it == entries_.end() || !it->second.scheduled || it->second.dependence > 0) {
            return;
        }
        entries_.erase(it);

        QmdV3 qmd;
        if (!channel_.memory().read(address, &qmd, sizeof(qmd))) {
            channel_.log_unimp("compute: cannot read QMD 0x%" PRIx64, address);
            return;
        }
        if (qmd.major_version() != 3) {
            channel_.log_unimp("compute: unexpected QMD version %u.%u", qmd.major_version(), qmd.version());
        }
        if (uint64_t(qmd.raster_width()) * qmd.raster_height() * qmd.raster_depth() != 0) {
            const int64_t begin = t239_perf_begin();
            dispatch(qmd);
            t239_perf_end(T239_PERF_DISPATCH, begin);
        }
        /* The grid "runs" now, but completes after the methods that follow its launch. */
        completions_.emplace_back(address, depth);
    }

    /* Translate the grid's SM 8.x program and run it on the host renderer. */
    void dispatch(const QmdV3 &qmd)
    {
        if (!render_enabled_) {
            return;
        }
        const uint64_t program = qmd.program_address();
        ComputeConstBuffers cbufs{};
        for (uint32_t i = 0; i < kConstantBufferCount; i++) {
            if (qmd.cbuf_valid(i)) {
                cbufs[i] = { qmd.cbuf_address(i), qmd.cbuf_size(i) };
            }
        }
        channel_.log_once("compute: QMD launch program 0x%" PRIx64 " grid %ux%ux%u block %ux%ux%u "
                          "cbuf0 0x%" PRIx64 " size 0x%x",
                          program, qmd.raster_width(), qmd.raster_height(), qmd.raster_depth(),
                          qmd.thread_dim0(), qmd.thread_dim1(), qmd.thread_dim2(),
                          cbufs[0].address, cbufs[0].size);
        dump_program(program);

        Core &core = channel_.core();
        GpuMemory &memory = channel_.memory();
        const std::array<uint32_t, 3> workgroup = {
            std::max(qmd.thread_dim0(), 1u), std::max(qmd.thread_dim1(), 1u),
            std::max(qmd.thread_dim2(), 1u),
        };
        TexturePools pools;
        pools.headers = uint64_t(reg(kTexHeaderAddress)) << 32 | reg(kTexHeaderAddress + 1);
        pools.header_limit = reg(kTexHeaderLimit);
        pools.samplers = uint64_t(reg(kTexSamplerAddress)) << 32 | reg(kTexSamplerAddress + 1);
        pools.sampler_limit = reg(kTexSamplerLimit);
        pools.via_header = qmd.sampler_index_via_header_index();
        const ComputePipeline *pipeline = core.shaders().get_compute(
            memory, program, cbufs, pools, workgroup, qmd.shared_memory_size(),
            qmd.local_memory_low());
        if (!pipeline || !core.has_renderer()) {
            return;
        }
        const Shader::Info &info = pipeline->info;
        const bool any_images =
            !info.texture_descriptors.empty() || !info.texture_buffer_descriptors.empty() ||
            !info.image_descriptors.empty() || !info.image_buffer_descriptors.empty();
        if (any_images && !core.uses_images()) {
            channel_.log_unimp("compute: textures and images");
            return;
        }

        ComputeInput in;
        std::vector<ImageView> written_views;
        in.pipeline = pipeline;
        in.pipeline_owner = pipeline->shared_from_this();
        in.grid = { qmd.raster_width(), qmd.raster_height(), qmd.raster_depth() };
        for (const auto &desc : info.constant_buffer_descriptors) {
            for (uint32_t k = 0; k < desc.count; k++) {
                std::vector<uint8_t> &data = in.uniform_buffers.emplace_back(kUniformBufferSize);
                const ConstBufferBinding &b = cbufs[desc.index + k];
                const uint32_t used = info.constant_buffer_used_sizes[desc.index + k];
                const uint32_t size = std::min({ b.size, kUniformBufferSize, used });
                if (b.address && size) {
                    memory.read_partial(b.address, data.data(), size);
                }
            }
        }
        for (const auto &desc : info.storage_buffers_descriptors) {
            for (uint32_t k = 0; k < desc.count; k++) {
                /* A null pointer is fine if the program does not use it. */
                gather_storage_buffer(in, cbufs, desc.cbuf_index, desc.cbuf_offset + 16 * k,
                                      desc.is_written);
            }
        }
        if (any_images) {
            gather_images(in, info, cbufs, pools);
        }
        for (const BoundImage &b : in.bound_images) {
            if (b.written && b.view.image) {
                written_views.push_back(b.view);
            }
        }
        const std::vector<StorageBufferData> kept = kept_buffers_written(in.storage_buffers);
        const auto mark_images = [&] {
            for (const StorageBufferData &b : kept) {
                core.buffers().mark_dirty(memory, b.address + b.lead, b.size - b.lead);
            }
            for (const ImageView &view : written_views) {
                core.images().mark_dirty(view);
            }
        };
        if (core.async_gl() &&
            std::none_of(in.storage_buffers.begin(), in.storage_buffers.end(),
                         [](const StorageBufferData &b) { return b.written && !b.ref; })) {
            core.dispatch_queued(std::move(in));
            mark_images();
            channel_.log_once("compute: ran program 0x%" PRIx64, program);
            return;
        }
        std::vector<std::vector<uint8_t>> before;
        for (const StorageBufferData &b : in.storage_buffers) {
            before.push_back(b.written && !b.ref ? b.data : std::vector<uint8_t>{});
        }
        if (!core.dispatch(in)) {
            return;
        }
        mark_images();
        channel_.log_once("compute: ran program 0x%" PRIx64, program);
        for (size_t i = 0; i < in.storage_buffers.size(); i++) {
            if (in.storage_buffers[i].written && !in.storage_buffers[i].ref) {
                write_changes(in.storage_buffers[i], before[i]);
            }
        }
    }

    void gather_images(ComputeInput &in, const Shader::Info &info,
                       const ComputeConstBuffers &cbufs, const TexturePools &pools)
    {
        ImageCache &images = channel_.core().images();
        const auto word = [&](uint32_t index, uint32_t offset) {
            uint32_t value = 0;
            if (index < cbufs.size() && offset + 4 <= cbufs[index].size) {
                channel_.memory().read32(cbufs[index].address + offset, value);
            }
            return value;
        };
        for (int tries = 0; tries < 3; tries++) {
            const uint64_t removals = images.removals();
            images.gather(channel_, pools, info, word, in.bound_textures, in.bound_images);
            if (images.removals() == removals) {
                break;
            }
            in.bound_textures.clear();
            in.bound_images.clear();
        }
    }

    /*
     * Write back what the program changed and nothing else: the window is
     * larger than the program's buffer, and others may write next to it.
     */
    void write_changes(const StorageBufferData &b, const std::vector<uint8_t> &before)
    {
        constexpr size_t kBlock = 4096;
        const uint8_t *now = b.data.data(), *old = before.data();
        const size_t size = b.data.size();
        size_t start = 0, end = 0; /* of the pending run */
        const auto flush = [&] {
            if (end > start) {
                channel_.memory().write(b.address + start, now + start, end - start);
            }
        };
        for (size_t block = 0; block < size; block += kBlock) {
            const size_t limit = std::min(block + kBlock, size);
            if (!std::memcmp(now + block, old + block, limit - block)) {
                continue;
            }
            for (size_t i = block; i < limit; i++) {
                if (now[i] == old[i]) {
                    continue;
                }
                if (i != end) {
                    flush();
                    start = i;
                }
                end = i + 1;
            }
        }
        flush();
    }

    /*
     * The program's pointer is in the constant buffer. Where the size of what
     * it points to is not known, take what is mapped behind it, up to a limit.
     */
    void gather_storage_buffer(ComputeInput &in, const ComputeConstBuffers &cbufs,
                               uint32_t cbuf_index, uint32_t cbuf_offset, bool written)
    {
        constexpr uint64_t kMaxSize = 16u << 20;
        constexpr uint64_t kAlignment = 256;
        const auto word = [&](uint32_t offset) {
            uint32_t value = 0;
            if (cbuf_index < cbufs.size() && offset + 4 <= cbufs[cbuf_index].size) {
                channel_.memory().read32(cbufs[cbuf_index].address + offset, value);
            }
            return value;
        };
        StorageBufferData &b = in.storage_buffers.emplace_back();
        const uint64_t address = word(cbuf_offset) | uint64_t(word(cbuf_offset + 4)) << 32;
        b.address = address & ~(kAlignment - 1);
        b.written = written;
        /* NVN's descriptor in its driver buffer (0) has the size, 64 bits, after the pointer. */
        const uint64_t stated = cbuf_index == 0 ? word(cbuf_offset + 8) |
                                                      uint64_t(word(cbuf_offset + 12)) << 32
                                                : 0;
        const uint64_t limit =
            stated && stated < kMaxSize ? address - b.address + stated : kMaxSize;
        uint64_t size = 0, page_left = 0;
        while (address && size < limit &&
               channel_.memory().translate(b.address + size, written, page_left)) {
            size += page_left;
        }
        size = std::min(size, limit);
        if (size && size == limit && ((stated && stated < kMaxSize) || !written)) {
            b.size = size;
            b.ref = channel_.core().buffers().acquire(channel_.memory(), b.address, size);
            if (b.ref) {
                b.lead = address - b.address;
                return;
            }
        }
        b.data.resize(size ? size : kAlignment);
        if (!size || !channel_.memory().read(b.address, b.data.data(), b.data.size())) {
            channel_.log_unimp("compute: cannot read storage buffer at 0x%" PRIx64, address);
            b.written = false;
        }
    }

    void dump_program(uint64_t program)
    {
        std::string dir = channel_.core().shaders().dump_dir();
        if (dir.empty()) {
            if (const char *env = std::getenv("TEGRA_GPU_SHADER_DUMP_DIR"); env && *env) {
                dir = env;
            }
        }
        if (dir.empty() || !dumped_.insert(program).second) {
            return;
        }

        std::vector<uint8_t> code;
        uint64_t va = program;
        while (code.size() < kMaxProgramDump) {
            const size_t chunk = std::min<uint64_t>(0x1000 - (va & 0xfff), kMaxProgramDump - code.size());
            const size_t old = code.size();
            code.resize(old + chunk);
            if (!channel_.memory().read(va, code.data() + old, chunk)) {
                code.resize(old);
                break;
            }
            va += chunk;
        }
        if (code.empty()) {
            return;
        }
        char name[64];
        snprintf(name, sizeof(name), "/cs_%" PRIx64 ".bin", program);
        std::ofstream(dir + name, std::ios::binary)
            .write(reinterpret_cast<const char *>(code.data()), std::streamsize(code.size()));
    }

    void complete_qmd(const QmdV3 &qmd, int depth)
    {
        for (uint32_t i = 0; i < 3; i++) {
            const QmdRelease r = qmd.release(i);
            if (r.enable) {
                release_semaphore(r.address, r.payload, r.reduction_enable, r.reduction_op,
                                  r.reduction_signed, r.payload64 || r.structure_size == 2,
                                  r.structure_size == 0);
            }
        }
        if (qmd.dependent0_enable()) {
            apply_qmd_action(uint64_t(qmd.dependent0_pointer()) << 8,
                             from_dependent_action(qmd.dependent0_action()), depth + 1);
        }
        if (qmd.dependent1_enable()) {
            channel_.log_unimp("compute: dependent QMD 1");
        }
    }

    InlineToMemory i2m_;
    bool ampere_;
    uint32_t inline_qmd_[kQmdWords] = {};
    std::unordered_map<uint64_t, QmdEntry> entries_;
    std::deque<std::pair<uint64_t, int>> completions_;
    std::unordered_set<uint64_t> dumped_;
};

} // namespace

std::unique_ptr<Engine> make_compute_engine(Channel &channel, uint32_t class_id)
{
    return std::make_unique<ComputeEngine>(channel, class_id);
}

} // namespace tegra_gpu
