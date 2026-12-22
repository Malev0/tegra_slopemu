/*
 * Tegra GPU core: guest buffers on the renderer.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#include "buffers.h"

#include <algorithm>
#include <cstring>

#include "core.h"

namespace tegra_gpu {

BufferCache::BufferCache(Core &core) : core_(core) {}

/* Our own view of an address space: accesses through it are not told to the caches. */
GpuMemory &BufferCache::space(GpuMemory &memory)
{
    std::unique_ptr<GpuMemory> &own = spaces_[memory.pdb()];
    if (!own) {
        own = std::make_unique<GpuMemory>(memory.clone());
    }
    return *own;
}

BufferRef BufferCache::acquire(GpuMemory &memory, uint64_t va, uint64_t size)
{
    if (!enabled_ || !size || size > kMaxSize || va / kWindow != (va + size - 1) / kWindow) {
        return {};
    }
    core_.images().on_access(memory, va, size, false);

    std::lock_guard lock(mutex_);
    std::unique_ptr<Window> &window = windows_[window_key(memory.pdb(), va)];
    if (!window) {
        window = std::make_unique<Window>();
        window->id = next_id_++;
        core_.create_buffer(window->id, kWindow);
    }
    const uint64_t key[3] = { window->id, va, size };
    uint64_t &checked = current_[hash_bytes(key, sizeof(key))];
    if (checked != generation_) {
        const uint64_t begin = va & ~(kPage - 1), end = (va + size + kPage - 1) & ~(kPage - 1);
        for (uint64_t b = begin / kBlock; b <= (end - 1) / kBlock; b++) {
            std::unique_ptr<Block> &block = window->blocks[b % (kWindow / kBlock)];
            if (!block) {
                block = std::make_unique<Block>();
                committed_ += kBlock;
                core_.commit_buffer(window->id, b * kBlock % kWindow, kBlock);
            }
        }
        /* Look at pages that were not yet looked at, in runs. */
        for (uint64_t at = begin; at < end;) {
            if (page_of(*window, at).epoch == epoch_) {
                at += kPage;
                continue;
            }
            uint64_t stop = at + kPage;
            while (stop < end && page_of(*window, stop).epoch != epoch_) {
                stop += kPage;
            }
            if (!sync(space(memory), *window, at, stop)) {
                return {};
            }
            at = stop;
        }
        checked = generation_;
    }
    return { window->id, va % kWindow };
}

/* Make whole pages those of memory. False if some are not mapped. */
bool BufferCache::sync(GpuMemory &memory, Window &window, uint64_t begin, uint64_t end)
{
    constexpr uint64_t kLeaf = 4 * kPage;
    uint64_t seq;
    std::vector<uint64_t> runs;
    if (!memory.write_seq(begin, end - begin, seq, &runs)) {
        return false;
    }
    bool same = true;
    uint64_t at = begin;
    for (size_t i = 0; i < runs.size() && same; i += 2) {
        for (uint64_t k = 0; k < runs[i + 1] && same; k += kPage, at += kPage) {
            const Page &page = page_of(window, at);
            same = page.pa == runs[i] + k && page.seq >= seq;
        }
    }
    if (!same && end - begin > kLeaf) {
        const uint64_t middle = begin + ((end - begin) / 2 + kPage - 1) / kPage * kPage;
        return sync(memory, window, begin, middle) && sync(memory, window, middle, end);
    }
    if (!same) {
        if (any_dirty_) {
            /* Programs may have changed other bytes of these pages. */
            for (const Range &r : dirty_) {
                if (r.pdb == memory.pdb() && r.begin < end && begin < r.end) {
                    flush_locked();
                    if (!memory.write_seq(begin, end - begin, seq, &runs)) {
                        return false;
                    }
                    break;
                }
            }
        }
        std::vector<uint8_t> data(end - begin);
        if (!memory.read(begin, data.data(), data.size())) {
            return false;
        }
        core_.upload_buffer(window.id, begin % kWindow, std::move(data));
    }
    at = begin;
    for (size_t i = 0; i < runs.size(); i += 2) {
        for (uint64_t k = 0; k < runs[i + 1]; k += kPage, at += kPage) {
            Page &page = page_of(window, at);
            page.pa = runs[i] + k;
            page.seq = std::max(page.seq, seq);
            page.epoch = epoch_;
        }
    }
    return true;
}

void BufferCache::mark_dirty(GpuMemory &memory, uint64_t va, uint64_t size)
{
    /* Images of the same memory have to look again. */
    core_.images().on_access(memory, va, size, true);

    std::lock_guard lock(mutex_);
    GpuMemory &own = space(memory);
    for (uint64_t at = va & ~(kPage - 1); at < va + size; at += kPage) {
        std::unique_ptr<Bytes> &before = before_[{ memory.pdb(), at }];
        if (!before) {
            before = std::make_unique<Bytes>();
            own.read(at, before->data(), kPage);
        }
    }
    Range range{ memory.pdb(), va, va + size };
    std::erase_if(dirty_, [&](const Range &r) {
        if (r.pdb != range.pdb || r.begin > range.end || range.begin > r.end) {
            return false;
        }
        range.begin = std::min(range.begin, r.begin);
        range.end = std::max(range.end, r.end);
        return true;
    });
    dirty_.push_back(range);
    any_dirty_ = true;
}

void BufferCache::flush()
{
    if (any_dirty_) {
        std::lock_guard lock(mutex_);
        flush_locked();
    }
}

void BufferCache::flush_locked()
{
    /* Merged ranges can span windows. */
    std::vector<BufferRead> reads;
    std::vector<Range> ranges;
    for (const Range &r : dirty_) {
        for (uint64_t at = r.begin; at < r.end;) {
            const uint64_t end = std::min(r.end, (at / kWindow + 1) * kWindow);
            const auto window = windows_.find(window_key(r.pdb, at));
            if (window != windows_.end()) {
                BufferRead &read = reads.emplace_back();
                read.id = window->second->id;
                read.offset = at % kWindow;
                read.data.resize(end - at);
                ranges.push_back({ r.pdb, at, end });
            }
            at = end;
        }
    }
    dirty_.clear();
    any_dirty_ = false;
    const auto before_programs = std::move(before_);
    before_.clear();
    if (reads.empty() || !core_.read_buffers(reads)) {
        return;
    }
    for (size_t i = 0; i < reads.size(); i++) {
        const Range &r = ranges[i];
        const auto memory = spaces_.find(r.pdb);
        if (memory == spaces_.end()) {
            continue;
        }
        Window &window = *windows_[window_key(r.pdb, r.begin)];
        const uint64_t begin = r.begin & ~(kPage - 1);
        const uint64_t end = (r.end + kPage - 1) & ~(kPage - 1);
        /* Our own write is no reason to load what was current. */
        uint64_t before = 0, after = 0;
        const bool known = memory->second->write_seq(begin, end - begin, before);
        for (uint64_t at = begin; at < end; at += kPage) {
            const uint64_t from = std::max(at, r.begin), to = std::min(at + kPage, r.end);
            const uint8_t *now = reads[i].data.data() + (from - r.begin);
            const auto page = before_programs.find({ r.pdb, at });
            if (page == before_programs.end()) {
                memory->second->write(from, now, to - from);
                continue;
            }
            /* The words that changed, in runs. */
            const uint8_t *old = reinterpret_cast<const uint8_t *>(page->second->data()) + (from - at);
            const uint64_t size = to - from;
            const auto same = [&](uint64_t k) {
                return !memcmp(now + k, old + k, std::min<uint64_t>(4, size - k));
            };
            for (uint64_t k = 0; k < size;) {
                if (same(k)) {
                    k += 4;
                    continue;
                }
                const uint64_t start = k;
                while (k < size && !same(k)) {
                    k += 4;
                }
                memory->second->write(from + start, now + start, std::min(k, size) - start);
            }
        }
        if (known && memory->second->write_seq(begin, end - begin, after)) {
            for (uint64_t at = begin; at < end; at += kPage) {
                Page &page = page_of(window, at);
                if (page.seq >= before) {
                    page.seq = after;
                }
            }
        }
    }
}

/* Look at the pages of [va, va + size) again. */
void BufferCache::invalidate(uint64_t pdb, uint64_t va, uint64_t size)
{
    bool any = false;
    for (uint64_t at = va & ~(kPage - 1); at < va + size;) {
        const auto window = windows_.find(window_key(pdb, at));
        if (window == windows_.end()) {
            at = (at / kWindow + 1) * kWindow;
        } else if (!window->second->blocks[at % kWindow / kBlock]) {
            at = (at / kBlock + 1) * kBlock;
        } else {
            Page &page = page_of(*window->second, at);
            any |= page.epoch == epoch_;
            page.epoch = 0;
            at += kPage;
        }
    }
    if (any) {
        generation_++;
    }
}

void BufferCache::on_access(uint64_t pdb, uint64_t va, uint64_t size, bool is_write)
{
    if (!enabled_ || !size || (!is_write && !any_dirty_)) {
        return;
    }
    std::lock_guard lock(mutex_);
    if (std::any_of(dirty_.begin(), dirty_.end(), [&](const Range &r) {
            return r.pdb == pdb && r.begin < va + size && va < r.end;
        })) {
        flush_locked();
    }
    if (is_write) {
        invalidate(pdb, va, size);
    }
}

void BufferCache::next_epoch()
{
    std::lock_guard lock(mutex_);
    epoch_++;
    generation_++;
    for (auto &[pdb, memory] : spaces_) {
        memory->flush_tlb();
    }
    if (committed_ > kMaxCommitted || current_.size() > 200000) {
        flush_locked();
        drop_all();
    }
}

void BufferCache::drop_all()
{
    for (auto &[key, window] : windows_) {
        core_.drop_buffer(window->id);
    }
    windows_.clear();
    current_.clear();
    committed_ = 0;
}

/* Memory was replaced. */
void BufferCache::reset()
{
    std::lock_guard lock(mutex_);
    dirty_.clear();
    before_.clear();
    any_dirty_ = false;
    drop_all();
    spaces_.clear();
}

void BufferCache::forget(uint64_t pdb)
{
    std::lock_guard lock(mutex_);
    flush_locked();
    drop_all(); /* rare enough to not look for those of @pdb */
    spaces_.erase(pdb);
}

} // namespace tegra_gpu
