/*
 * Tegra X1 GM20B GPU core: render targets kept on the renderer.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

#include "memory.h"
#include "surface.h"

namespace tegra_gpu {

class Core;

/*
 * Render targets stay on the renderer between draws. Their memory is
 * written only when something may look at it. They are read again only
 * when their memory was written since.
 *
 * Write-back policy (lazy; T239_GPU_EAGER_WB=1 restores writing every dirty
 * target at each semaphore release, syncpoint increment and submission end):
 *  - always, before the GPU touches the range through another path
 *    (on_access), a target is evicted or its channel goes away;
 *  - always, when a display scanout, a VIC/2D blit or a VM pause or
 *    snapshot is about to read guest memory (flush(), called through
 *    tegra_gpu_flush_all());
 *  - at fences, semaphore releases and the end of a submission (flush_visible())
 *    only for targets a guest CPU may read without anything of ours seeing
 *    it. There is no trap on CPU reads, so this is a conservative guess:
 *    pitch linear targets (what drivers map to the CPU for readback and
 *    capture) stay eager; block linear targets (swizzled, so the CPU would
 *    need to de-swizzle them) are lazy.
 * Everything not provably covered by the cases above is written back.
 *
 * Thread safety: other threads (display refresh, VM state changes) call
 * flush() while the GPU worker uses the cache; everything is serialized by
 * a mutex that is never held while waiting for the BQL.
 */
class RenderTargetCache final : public MemoryObserver {
public:
    explicit RenderTargetCache(Core &core);

    /*
     * The renderer's id for @surface as a target of @format, with the
     * contents of memory unless @overwrite (the caller replaces them all).
     * 0 if the renderer cannot render to it.
     */
    uint64_t acquire(GpuMemory &memory, const Surface &surface, uint32_t format,
                     bool overwrite = false);
    /* The renderer changed target @id. */
    void mark_dirty(uint64_t id);

    /* Write every changed target to memory. */
    void flush();
    /* Write the changed targets a CPU may read at a fence, see above. */
    void flush_visible();
    /*
     * Have the renderer copy the target whose first byte is at @host in guest
     * RAM, see tegra_gpu_read_surface(). False if it does not hold its contents.
     */
    bool start_copy(const void *host, uint32_t row_bytes, uint32_t height,
                    uint32_t block_height_log2, uint32_t &stride);
    /* Drop every target without writing it back (memory was replaced). */
    void reset();
    /* Forget the targets in @memory, whose channel goes away. */
    void forget(GpuMemory &memory);

    void on_access(GpuMemory &memory, uint64_t va, size_t len, bool is_write) override;
    /*
     * Programs share buffers, each in its own address space: write back the
     * targets that the others changed.
     */
    void on_read_runs(GpuMemory &memory, const std::vector<uint64_t> &runs) override;

private:
    struct Entry {
        uint64_t id;
        GpuMemory *memory;
        Surface surface;
        uint32_t format;
        uint64_t begin, end; /* the bytes it covers */
        /* The renderer has the contents of memory as of write_seq @seq. */
        bool synced = false;
        uint64_t seq = 0;
        std::vector<uint64_t> runs; /* where its memory was then, see write_seq() */
        bool dirty = false; /* the renderer's copy is newer */
        uint64_t last_use = 0;
    };

    bool sync(Entry &e, bool overwrite);
    void check(const Entry &e);
    void write_back(Entry &e);
    void drop(size_t index);
    void evict();

    Core &core_;
    std::recursive_mutex mutex_;
    std::atomic<uint32_t> dirty_count_{ 0 };
    bool eager_ = false; /* T239_GPU_EAGER_WB */
    std::vector<Entry> entries_;
    uint64_t next_id_ = 1;
    uint64_t use_ = 0;
    std::vector<uint64_t> runs_; /* scratch */
    bool busy_ = false; /* our own accesses */
};

} // namespace tegra_gpu
