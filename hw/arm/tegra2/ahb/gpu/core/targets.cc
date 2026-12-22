/*
 * Tegra X1 GM20B GPU core: render targets kept on the renderer.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#include "targets.h"

#include "core.h"
#include "../../../include/t239_perf.h"

#include <cstdlib>

namespace tegra_gpu {

RenderTargetCache::RenderTargetCache(Core &core) : core_(core)
{
    const char *e = std::getenv("T239_GPU_EAGER_WB");
    eager_ = e && *e && *e != '0';
}

namespace {

constexpr size_t kMaxTargets = 32;
constexpr uint64_t kMaxTargetBytes = 512ull << 20;

} // namespace

uint64_t RenderTargetCache::acquire(GpuMemory &memory, const Surface &surface, uint32_t format,
                                    bool overwrite)
{
    std::lock_guard lock(mutex_);
    if (!core_.supports_target(format)) {
        return 0;
    }
    uint64_t begin, end;
    surface.row_span(surface.width * surface.bytes_per_pixel, 0, surface.height, begin, end);
    if (end - begin > kMaxSurfaceSize) {
        return 0;
    }
    begin += surface.address;
    end += surface.address;

    Entry *e = nullptr;
    for (size_t i = 0; i < entries_.size();) {
        Entry &o = entries_[i];
        if (o.memory == &memory && o.surface == surface && o.format == format) {
            e = &o;
        } else if (o.memory == &memory && o.begin < end && begin < o.end) {
            /* The same memory seen differently: memory has to tell. */
            drop(i);
            e = nullptr;
            i = 0;
            continue;
        }
        i++;
    }
    if (!e) {
        entries_.push_back({ next_id_++, &memory, surface, format, begin, end });
        e = &entries_.back();
    }
    e->last_use = ++use_;
    const uint64_t id = e->id;
    if (!e->dirty && !sync(*e, overwrite)) {
        drop(e - entries_.data());
        return 0;
    }
    evict();
    return id;
}

bool RenderTargetCache::sync(Entry &e, bool overwrite)
{
    const Surface &s = e.surface;
    uint64_t seq;
    if (!e.memory->write_seq(e.begin, e.end - e.begin, seq, &runs_)) {
        return false;
    }
    if (overwrite) {
        core_.upload_target(e.id, e.format, s, nullptr);
    } else if (!e.synced || seq > e.seq || runs_ != e.runs) {
        SurfaceWindow window;
        busy_ = true;
        const bool loaded = window.load(*e.memory, s, s.width * s.bytes_per_pixel, 0, s.height);
        busy_ = false;
        if (!loaded) {
            return false;
        }
        core_.upload_target(e.id, e.format, s, &window.raw());
    } else {
        check(e);
    }
    e.synced = true;
    e.seq = seq;
    std::swap(e.runs, runs_);
    return true;
}

/* T239_GPU_TRACK_CHECK=1: a target that is kept must be what memory has. */
void RenderTargetCache::check(const Entry &e)
{
    static const bool enabled = std::getenv("T239_GPU_TRACK_CHECK") != nullptr;
    if (!enabled) {
        return;
    }
    const Surface &s = e.surface;
    SurfaceWindow memory, kept;
    busy_ = true;
    const bool ok = memory.load(*e.memory, s, s.width * s.bytes_per_pixel, 0, s.height) &&
                    kept.load(*e.memory, s, s.width * s.bytes_per_pixel, 0, s.height) &&
                    core_.read_target(e.id, s, kept.raw());
    busy_ = false;
    if (ok && kept.raw() != memory.raw()) {
        core_.log_once("gpu: stale render target at 0x%llx, %ux%u",
                       (unsigned long long)s.address, s.width, s.height);
    }
}

void RenderTargetCache::mark_dirty(uint64_t id)
{
    std::lock_guard lock(mutex_);
    for (Entry &e : entries_) {
        if (e.id == id) {
            if (!e.dirty) {
                e.dirty = true;
                dirty_count_++;
            }
            return;
        }
    }
}

void RenderTargetCache::write_back(Entry &e)
{
    if (!e.dirty) {
        return;
    }
    e.dirty = false;
    dirty_count_--;
    core_.stats().flushes++;
    SurfaceWindow window;
    const Surface &s = e.surface;
    const int64_t begin = t239_perf_begin();
    /*
     * Our own view: this may run on a thread other than the one that uses
     * e.memory (its translation cache is not shared), and without observer
     * it does not recurse into on_access.
     */
    GpuMemory memory = e.memory->clone();
    const bool ok = window.load(memory, s, s.width * s.bytes_per_pixel, 0, s.height,
                                !s.covers_all_bytes()) &&
                    core_.read_target(e.id, s, window.raw());
    if (ok) {
        window.store(memory);
        /* Our own write: memory now matches. */
        memory.write_seq(e.begin, e.end - e.begin, e.seq, &e.runs);
        e.synced = true;
        t239_perf_end(T239_PERF_READBACK, begin);
    } else {
        uint64_t va = e.begin, left;
        uint8_t byte;
        while (va < e.end && memory.translate(va, true, left) && memory.read(va, &byte, 1)) {
            va += left;
        }
        core_.log_once("gpu: cannot write render target at 0x%llx, %ux%u: 0x%llx of 0x%llx-0x%llx %s",
                       (unsigned long long)s.address, s.width, s.height, (unsigned long long)va,
                       (unsigned long long)e.begin, (unsigned long long)e.end,
                       va < e.end ? memory.describe(va).c_str() : "cannot be copied");
    }
}

void RenderTargetCache::drop(size_t index)
{
    write_back(entries_[index]);
    core_.drop_target(entries_[index].id);
    entries_.erase(entries_.begin() + index);
}

void RenderTargetCache::evict()
{
    uint64_t bytes = 0;
    for (const Entry &e : entries_) {
        bytes += e.end - e.begin;
    }
    while (entries_.size() > 1 && (entries_.size() > kMaxTargets || bytes > kMaxTargetBytes)) {
        size_t oldest = 0;
        for (size_t i = 1; i < entries_.size(); i++) {
            if (entries_[i].last_use < entries_[oldest].last_use) {
                oldest = i;
            }
        }
        bytes -= entries_[oldest].end - entries_[oldest].begin;
        drop(oldest);
    }
}

void RenderTargetCache::flush()
{
    if (!dirty_count_.load(std::memory_order_relaxed)) {
        return;
    }
    std::lock_guard lock(mutex_);
    for (Entry &e : entries_) {
        write_back(e);
    }
}

void RenderTargetCache::flush_visible()
{
    if (!dirty_count_.load(std::memory_order_relaxed)) {
        return;
    }
    std::lock_guard lock(mutex_);
    for (Entry &e : entries_) {
        if (eager_ || e.surface.pitch_linear) {
            write_back(e);
        }
    }
}

bool RenderTargetCache::start_copy(const void *host, uint32_t row_bytes, uint32_t height,
                                   uint32_t block_height_log2, uint32_t &stride)
{
    std::lock_guard lock(mutex_);
    /* The changed ones first: another program's view of the same buffer is older. */
    for (size_t n = 0; n < 2 * entries_.size(); n++) {
        Entry &e = entries_[n % entries_.size()];
        if (e.dirty != (n < entries_.size())) {
            continue;
        }
        const Surface &s = e.surface;
        if (s.pitch_linear || s.bytes_per_pixel != 4 || s.block_height_log2 != block_height_log2 ||
            s.width * 4 < row_bytes || (s.width * 4 + 63) / 64 != (row_bytes + 63) / 64 ||
            s.height < height) {
            continue;
        }
        /* As in write_back(), this is not the thread that uses e.memory. */
        GpuMemory memory = e.memory->clone();
        uint64_t seq;
        if (memory.host_ptr(e.begin, 1, false) != host) {
            continue;
        }
        if (!e.dirty) {
            on_read_runs(*e.memory, e.runs);
        }
        if (!e.dirty && !(e.synced && memory.write_seq(e.begin, e.end - e.begin, seq) &&
                          seq <= e.seq)) {
            continue;
        }
        stride = s.width * 4;
        return core_.start_copy(e.id);
    }
    return false;
}

void RenderTargetCache::reset()
{
    std::lock_guard lock(mutex_);
    dirty_count_ = 0;
    for (Entry &e : entries_) {
        core_.drop_target(e.id);
    }
    entries_.clear();
}

void RenderTargetCache::forget(GpuMemory &memory)
{
    std::lock_guard lock(mutex_);
    for (size_t i = entries_.size(); i-- > 0;) {
        if (entries_[i].memory == &memory) {
            drop(i);
        }
    }
}

void RenderTargetCache::on_access(GpuMemory &memory, uint64_t va, size_t len, bool)
{
    /* Only dirty targets need anything; the count is only raised by this thread. */
    if (!dirty_count_.load(std::memory_order_relaxed)) {
        return;
    }
    std::lock_guard lock(mutex_);
    if (busy_) {
        return;
    }
    for (Entry &e : entries_) {
        if (e.memory != &memory || va >= e.end || va + len <= e.begin) {
            continue;
        }
        /* Writes then show up in write_seq. */
        write_back(e);
    }
}

void RenderTargetCache::on_read_runs(GpuMemory &memory, const std::vector<uint64_t> &runs)
{
    if (!dirty_count_.load(std::memory_order_relaxed)) {
        return;
    }
    std::lock_guard lock(mutex_);
    for (Entry &e : entries_) {
        if (!e.dirty || e.memory == &memory) {
            continue; /* on_access() has seen to this address space */
        }
        bool overlaps = false;
        for (size_t i = 0; i < runs.size() && !overlaps; i += 2) {
            for (size_t j = 0; j < e.runs.size() && !overlaps; j += 2) {
                overlaps = runs[i] < e.runs[j] + e.runs[j + 1] &&
                           e.runs[j] < runs[i] + runs[i + 1];
            }
        }
        if (overlaps) {
            write_back(e);
        }
    }
}

} // namespace tegra_gpu
