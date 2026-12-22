/*
 * Tegra X1 GM20B GPU core: GPU virtual memory (GMMU).
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "gpu_core.h"

namespace tegra_gpu {

class GpuMemory;

/* Told about each access before it happens. */
class MemoryObserver {
public:
    virtual ~MemoryObserver() = default;
    virtual void on_access(GpuMemory &memory, uint64_t va, size_t len, bool is_write) = 0;
    /* A read of physical memory, as address and length of each run, that other address
     * spaces may map too. */
    virtual void on_read_runs(GpuMemory &memory, const std::vector<uint64_t> &runs) = 0;
};

class GpuMemory {
public:
    GpuMemory(const TegraGpuHost &host, uint64_t pdb, bool big_page_64k,
              uint32_t arch = TEGRA_GPU_ARCH_GM20B)
        : host_(host), pdb_(pdb), big_page_64k_(big_page_64k), arch_(arch) {}

    uint32_t arch() const { return arch_; }

    uint64_t pdb() const { return pdb_; }
    bool big_page_64k() const { return big_page_64k_; }

    void set_observer(MemoryObserver *observer) { observer_ = observer; }
    /*
     * A view of the same address space with its own translation cache and
     * no observer, for use from another thread than this one's.
     */
    GpuMemory clone() const { return GpuMemory(host_, pdb_, big_page_64k_, arch_); }

    bool read(uint64_t va, void *buf, size_t len);
    /* Like read(), but zero-fills unmapped pages and returns bytes read from mapped pages. */
    size_t read_partial(uint64_t va, void *buf, size_t len);
    bool write(uint64_t va, const void *buf, size_t len);

    /*
     * A number that grows when [va, va + len) is written by anyone, see
     * TegraGpuHost::write_seq. Counts as a read for the observer.
     *
     * It follows the physical pages, not the mapping: a caller that must
     * notice a remap also compares @runs, which gets the physical address
     * and length of each contiguous piece of the range.
     */
    bool write_seq(uint64_t va, size_t len, uint64_t &seq,
                   std::vector<uint64_t> *runs = nullptr);

    bool read32(uint64_t va, uint32_t &out) { return read(va, &out, sizeof(out)); }
    bool write32(uint64_t va, uint32_t value) { return write(va, &value, sizeof(value)); }

    /*
     * Look whether page tables may have changed; they are expected to stay
     * put during a submission. Translations are cached until then.
     */
    void flush_tlb()
    {
        if (host_.tlb_invalidates) {
            const uint64_t count = host_.tlb_invalidates(host_.opaque);
            if (count == tlb_invalidates_) {
                return;
            }
            tlb_invalidates_ = count;
        }
        std::fill(tlb_.begin(), tlb_.end(), TlbEntry{});
    }

    /*
     * While this number, which is not 0, stays the same, so do the mappings
     * and what write_seq() gave as @runs. It changes with each call if that
     * is not known.
     */
    uint64_t mapping()
    {
        return host_.tlb_invalidates ? tlb_invalidates_ + 2 : ++mapping_;
    }
    /* The write_seq of physical memory. */
    uint64_t runs_seq(const std::vector<uint64_t> &runs) const;

    /* GPU virtual to GPU physical. Also returns the bytes left in the page. */
    std::optional<uint64_t> translate(uint64_t va, bool is_write, uint64_t &page_left);

    /* Whether the page at @va is mapped with Maxwell's order of sectors in a GOB (Ampere only). */
    bool maxwell_sectors(uint64_t va);

    /*
     * If [va, va + len) maps to contiguous host RAM, returns the host pointer
     * (for UMA zero-copy); otherwise nullptr.
     */
    void *host_ptr(uint64_t va, size_t len, bool is_write);

    /* Why @va is not mapped, for messages. */
    std::string describe(uint64_t va);

private:
    static constexpr unsigned kSmallPageShift = 12;
    static constexpr unsigned kHugePageShift = 21;

    struct TlbEntry {
        uint64_t tag = UINT64_MAX; /* va >> shift */
        unsigned shift = 0;        /* of the page size */
        uint64_t pa = 0;
        bool readable = false;
        bool writable = false;
        bool maxwell_sectors = false;
    };

    size_t tlb_index(uint64_t va, unsigned shift) const
    {
        return ((va >> shift) ^ shift) % tlb_.size();
    }
    const TlbEntry *lookup(uint64_t va);
    bool walk(uint64_t va, TlbEntry &entry);
    bool walk_ga10b(uint64_t va, TlbEntry &entry);
    template <typename F> bool access(uint64_t va, size_t len, bool is_write, F &&fn);

    const TegraGpuHost &host_;
    uint64_t pdb_;
    bool big_page_64k_;
    uint32_t arch_;
    MemoryObserver *observer_ = nullptr;
    std::vector<TlbEntry> tlb_ = std::vector<TlbEntry>(4096);
    uint64_t tlb_invalidates_ = UINT64_MAX;
    uint64_t mapping_ = 0;
};

} // namespace tegra_gpu
