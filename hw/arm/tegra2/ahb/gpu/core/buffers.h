/*
 * Tegra GPU core: guest buffers on the renderer.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "memory.h"

namespace tegra_gpu {

class Core;

/* Where the renderer has a piece of guest memory. */
struct BufferRef {
    uint64_t id = 0; /* 0: nowhere */
    uint64_t offset = 0;

    explicit operator bool() const { return id != 0; }
};

/*
 * Storage, vertex and index buffers that stay on the renderer between draws.
 *
 * Each 1 GiB window of a GPU address space is one sparse buffer of the
 * renderer, so that a buffer is found by its address alone and buffers that
 * overlap are the same bytes. A page is uploaded when it is first used and
 * when its memory changed since, which is checked once per submission.
 *
 * What programs write stays on the renderer until something else reads that
 * memory or the guest is told that work completed.
 */
class BufferCache {
public:
    static constexpr uint64_t kWindow = 1ull << 30;
    static constexpr uint64_t kBlock = 2ull << 20; /* that is given memory at once */

    explicit BufferCache(Core &core);

    void enable(bool enable) { enabled_ = enable; }
    /* [va, va + size) with the contents of memory; nothing if it cannot be kept. */
    BufferRef acquire(GpuMemory &memory, uint64_t va, uint64_t size);
    /* A program that was queued may write [va, va + size), which was acquired. */
    void mark_dirty(GpuMemory &memory, uint64_t va, uint64_t size);

    /* Memory is about to be accessed by something else. */
    void on_access(uint64_t pdb, uint64_t va, uint64_t size, bool is_write);
    /* Write back what programs changed. */
    void flush();
    /* Memory may have changed: look again. */
    void next_epoch();
    void reset();
    void forget(uint64_t pdb);

private:
    static constexpr unsigned kPageShift = 12;
    static constexpr uint64_t kPage = 1ull << kPageShift;
    static constexpr uint64_t kMaxSize = 64ull << 20;
    static constexpr uint64_t kMaxCommitted = 3ull << 30;

    struct Page {
        uint64_t seq = 0;   /* the renderer has memory as of this write_seq */
        uint64_t pa = UINT64_MAX;
        uint64_t epoch = 0; /* when that was checked */
    };
    using Block = std::array<Page, kBlock / kPage>;
    struct Window {
        uint64_t id = 0;
        std::array<std::unique_ptr<Block>, kWindow / kBlock> blocks;
    };
    struct Range {
        uint64_t pdb, begin, end;
    };

    static uint64_t window_key(uint64_t pdb, uint64_t va) { return pdb ^ (va / kWindow) << 1; }
    static Page &page_of(Window &window, uint64_t va)
    {
        const uint64_t offset = va % kWindow;
        return (*window.blocks[offset / kBlock])[offset % kBlock / kPage];
    }
    GpuMemory &space(GpuMemory &memory);
    bool sync(GpuMemory &memory, Window &window, uint64_t begin, uint64_t end);
    bool upload(GpuMemory &memory, Window &window, uint64_t begin, uint64_t end, uint64_t seq);
    void invalidate(uint64_t pdb, uint64_t va, uint64_t size);
    void flush_locked();
    void drop_all();

    Core &core_;
    bool enabled_ = false;
    std::mutex mutex_; /* never held while calling the image cache */
    std::unordered_map<uint64_t, std::unique_ptr<Window>> windows_;
    std::unordered_map<uint64_t, std::unique_ptr<GpuMemory>> spaces_;
    /* Ranges that were found current, by their hash, and the generation they were in. */
    std::unordered_map<uint64_t, uint64_t> current_;
    std::vector<Range> dirty_;
    /*
     * What pages of dirty_ held before the programs that may write them, by
     * space and address: programs change less than what is bound, and the CPU
     * can write the rest at the same time.
     */
    using Bytes = std::array<uint32_t, kPage / 4>;
    std::map<std::pair<uint64_t, uint64_t>, std::unique_ptr<Bytes>> before_;
    std::atomic<bool> any_dirty_{ false };
    uint64_t epoch_ = 1;
    uint64_t generation_ = 1;
    uint64_t committed_ = 0;
    uint64_t next_id_ = 1;
};

} // namespace tegra_gpu
