/*
 * Tegra X1 GM20B GPU core: render targets kept on the renderer.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#pragma once

#include <cstdint>
#include <vector>

#include "memory.h"
#include "surface.h"

namespace tegra_gpu {

class Core;

/*
 * Render targets stay on the renderer between draws. Their memory is
 * written only when something may look at it: an access by another engine,
 * a fence or semaphore release, the end of a submission. They are read
 * again only when their memory was written since.
 */
class RenderTargetCache final : public MemoryObserver {
public:
    explicit RenderTargetCache(Core &core) : core_(core) {}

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
    /* Drop every target without writing it back (memory was replaced). */
    void reset();
    /* Forget the targets in @memory, whose channel goes away. */
    void forget(GpuMemory &memory);

    void on_access(GpuMemory &memory, uint64_t va, size_t len, bool is_write) override;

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
        bool dirty = false; /* the renderer's copy is newer */
        uint64_t last_use = 0;
    };

    bool sync(Entry &e, bool overwrite);
    void write_back(Entry &e);
    void drop(size_t index);
    void evict();

    Core &core_;
    std::vector<Entry> entries_;
    uint64_t next_id_ = 1;
    uint64_t use_ = 0;
    bool busy_ = false; /* our own accesses */
};

} // namespace tegra_gpu
