/*
 * Tegra X1 GM20B GPU core: GPU virtual memory (GMMU).
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#include "memory.h"

#include <algorithm>

namespace tegra_gpu {

namespace {

constexpr unsigned kVaBits = 38;

/*
 * From Tegra194 on, bit 39 of an address is no address bit: it selects how
 * the sectors of a GOB are ordered in memory. The services for Switch 1
 * games map their surfaces with it, to get the order those games expect.
 */
constexpr uint64_t kMaxwellSectors = 1ULL << 39;

} // namespace

const GpuMemory::TlbEntry *GpuMemory::lookup(uint64_t va)
{
    const unsigned big_shift = arch_ == TEGRA_GPU_ARCH_GA10B ? 16 : big_page_64k_ ? 16 : 17;
    const TlbEntry *found = nullptr;

    /* The page may be small or big; a TLB entry knows which. */
    for (unsigned shift : { kSmallPageShift, big_shift, kHugePageShift }) {
        const TlbEntry &entry = tlb_[tlb_index(va, shift)];
        if (entry.tag == (va >> shift) && entry.shift == shift) {
            found = &entry;
            break;
        }
    }
    if (!found) {
        TlbEntry entry;
        if (!walk(va, entry)) {
            return nullptr;
        }
        found = &(tlb_[tlb_index(va, entry.shift)] = entry);
    }
    return found;
}

bool GpuMemory::maxwell_sectors(uint64_t va)
{
    const TlbEntry *entry = arch_ == TEGRA_GPU_ARCH_GA10B ? lookup(va) : nullptr;
    return entry && entry->maxwell_sectors;
}

std::optional<uint64_t> GpuMemory::translate(uint64_t va, bool is_write, uint64_t &page_left)
{
    const TlbEntry *found = lookup(va);
    if (!found) {
        return std::nullopt;
    }
    if (is_write ? !found->writable : !found->readable) {
        return std::nullopt;
    }
    const uint64_t page_mask = (1ULL << found->shift) - 1;
    page_left = (page_mask + 1) - (va & page_mask);
    return found->pa | (va & page_mask);
}

/*
 * A PDE points to a small page table, a big page table or both; a VA is
 * mapped by whichever has a valid PTE for it.
 */
bool GpuMemory::walk(uint64_t va, TlbEntry &entry)
{
    if (arch_ == TEGRA_GPU_ARCH_GA10B) {
        return walk_ga10b(va, entry);
    }
    const unsigned pde_shift = big_page_64k_ ? 26 : 27;
    const unsigned big_shift = big_page_64k_ ? 16 : 17;
    const uint64_t pde_index = (va & ((1ULL << kVaBits) - 1)) >> pde_shift;
    const uint64_t in_pde = va & ((1ULL << pde_shift) - 1);

    uint32_t pde[2];
    if (!host_.phys_read(host_.opaque, pdb_ + pde_index * 8, pde, sizeof(pde))) {
        return false;
    }

    struct {
        bool valid;
        uint64_t base;
        unsigned shift;
    } tables[2] = {
        /* Small page table, video memory aperture, volatile. */
        { (pde[1] & 0x1) && (pde[1] & 0x4), uint64_t(pde[1] >> 4) << 12, kSmallPageShift },
        /* Big page table, video memory aperture, volatile. */
        { (pde[0] & 0x1) && (pde[1] & 0x8), uint64_t(pde[0] >> 4) << 12, big_shift },
    };
    for (const auto &t : tables) {
        uint32_t pte[2];
        if (!t.valid ||
            !host_.phys_read(host_.opaque, t.base + (in_pde >> t.shift) * 8, pte, sizeof(pte)) ||
            !(pte[0] & 0x1)) {
            continue;
        }
        entry.tag = va >> t.shift;
        entry.shift = t.shift;
        /* Read-only, or read disabled. */
        entry.writable = !(pte[0] & 0x4);
        entry.readable = !(pte[1] & 0x40000000);
        entry.pa = uint64_t(pte[0] >> 4) << 12;
        return true;
    }
    return false;
}

std::string GpuMemory::describe(uint64_t va)
{
    char text[160];
    TlbEntry entry;
    if (arch_ != TEGRA_GPU_ARCH_GA10B || walk(va, entry)) {
        snprintf(text, sizeof(text), "mapped at 0x%llx", (unsigned long long)entry.pa);
        return text;
    }
    const unsigned shifts[3] = { 47, 38, 29 };
    uint64_t table = pdb_, e[2] = {}, pte[2] = {};
    for (int level = 0; level < 3; level++) {
        const uint64_t index = (va >> shifts[level]) & (level ? 0x1ff : 3);
        host_.phys_read(host_.opaque, table + index * 8, e, 8);
        if (!((e[0] >> 1) & 3)) {
            snprintf(text, sizeof(text), "no table at level %d (0x%llx)", level,
                     (unsigned long long)e[0]);
            return text;
        }
        table = ((e[0] >> 8) & ((1ULL << 46) - 1)) << 12;
    }
    host_.phys_read(host_.opaque, table + ((va >> 21) & 0xff) * 16, e, sizeof(e));
    if (e[1] & 6) {
        host_.phys_read(host_.opaque, (((e[1] >> 8) & ((1ULL << 46) - 1)) << 12) +
                        ((va >> 12) & 0x1ff) * 8, &pte[0], 8);
    }
    if (e[0] & 6) {
        host_.phys_read(host_.opaque, (((e[0] >> 4) & ((1ULL << 48) - 1)) << 8) +
                        ((va >> 16) & 0x1f) * 8, &pte[1], 8);
    }
    snprintf(text, sizeof(text), "tables big 0x%llx small 0x%llx, entries big 0x%llx small 0x%llx",
             (unsigned long long)e[0], (unsigned long long)e[1],
             (unsigned long long)pte[1], (unsigned long long)pte[0]);
    return text;
}

/*
 * GMMU "ver2" (Pascal and later) format, 49-bit VA: PD3 (2 bits), PD2 (9),
 * PD1 (9), then a 16-byte dual PDE (8 bits) for the big and small page
 * tables. All addresses are guest physical.
 */
bool GpuMemory::walk_ga10b(uint64_t va, TlbEntry &entry)
{
    constexpr uint64_t kMask46 = (1ULL << 46) - 1;
    constexpr uint64_t kMask48 = (1ULL << 48) - 1;
    const unsigned shifts[3] = { 47, 38, 29 };
    const uint64_t widths[3] = { 3, 0x1ff, 0x1ff };
    uint64_t table = pdb_;

    if (va >> 49) {
        return false;
    }
    for (int level = 0; level < 3; level++) {
        uint64_t pde;
        const uint64_t index = (va >> shifts[level]) & widths[level];
        if (!host_.phys_read(host_.opaque, table + index * 8, &pde, sizeof(pde))) {
            return false;
        }
        if (((pde >> 1) & 3) == 0) {
            return false;
        }
        table = ((pde >> 8) & kMask46) << 12;
    }

    uint64_t dual[2];
    const uint64_t pd0_index = (va >> 21) & 0xff;
    if (!host_.phys_read(host_.opaque, table + pd0_index * 16, dual, sizeof(dual))) {
        return false;
    }

    const auto fill = [&](uint64_t pte, unsigned shift) {
        entry.tag = va >> shift;
        entry.shift = shift;
        entry.writable = !(pte & (1ULL << 6));
        entry.readable = true;
        /* Bits 36 and up are the compression tag of the page, for compressible kinds. */
        entry.pa = ((pte >> 8) & ((1ULL << 28) - 1)) << 12;
        entry.maxwell_sectors = entry.pa & kMaxwellSectors;
        entry.pa &= ~kMaxwellSectors;
    };
    if (dual[0] & 1) {
        /* Not a table but the entry of one 2 MiB page. */
        fill(dual[0], kHugePageShift);
        return true;
    }

    struct {
        bool present;
        uint64_t base;
        unsigned shift;
    } tables[2] = {
        /* Small page table (high half), 4 KiB pages. */
        { ((dual[1] >> 1) & 3) != 0, ((dual[1] >> 8) & kMask46) << 12, kSmallPageShift },
        /* Big page table (low half), 64 KiB pages. */
        { ((dual[0] >> 1) & 3) != 0, ((dual[0] >> 4) & kMask48) << 8, 16 },
    };
    for (const auto &t : tables) {
        uint64_t pte;
        if (!t.present ||
            !host_.phys_read(host_.opaque, t.base + ((va >> t.shift) & ((1ULL << (21 - t.shift)) - 1)) * 8,
                             &pte, sizeof(pte)) ||
            !(pte & 1)) {
            continue;
        }
        fill(pte, t.shift);
        return true;
    }
    return false;
}

template <typename F>
bool GpuMemory::access(uint64_t va, size_t len, bool is_write, F &&fn)
{
    size_t done = 0;
    while (done < len) {
        uint64_t page_left;
        auto pa = translate(va + done, is_write, page_left);
        if (!pa) {
            return false;
        }
        size_t chunk = std::min<uint64_t>(len - done, page_left);
        if (!fn(*pa, done, chunk)) {
            return false;
        }
        done += chunk;
    }
    return true;
}

bool GpuMemory::read(uint64_t va, void *buf, size_t len)
{
    if (observer_) {
        observer_->on_access(*this, va, len, false);
    }
    auto *out = static_cast<uint8_t *>(buf);
    return access(va, len, false, [&](uint64_t pa, size_t off, size_t chunk) {
        return host_.phys_read(host_.opaque, pa, out + off, chunk);
    });
}

size_t GpuMemory::read_partial(uint64_t va, void *buf, size_t len)
{
    if (observer_) {
        observer_->on_access(*this, va, len, false);
    }
    auto *out = static_cast<uint8_t *>(buf);
    size_t done = 0;
    size_t mapped = 0;
    while (done < len) {
        /* Step at 4 KiB granularity because SMMU maps 4 KiB pages inside 64/128 KiB GMMU big pages. */
        const uint64_t small_left =
            (1ULL << kSmallPageShift) - ((va + done) & ((1ULL << kSmallPageShift) - 1));
        uint64_t page_left = 0;
        auto pa = translate(va + done, false, page_left);
        const size_t chunk = std::min<uint64_t>(len - done, pa ? std::min(page_left, small_left) : small_left);
        if (pa && host_.phys_read(host_.opaque, *pa, out + done, chunk)) {
            mapped += chunk;
        }
        done += chunk;
    }
    return mapped;
}

bool GpuMemory::write(uint64_t va, const void *buf, size_t len)
{
    if (observer_) {
        observer_->on_access(*this, va, len, true);
    }
    auto *in = static_cast<const uint8_t *>(buf);
    return access(va, len, true, [&](uint64_t pa, size_t off, size_t chunk) {
        return host_.phys_write(host_.opaque, pa, in + off, chunk);
    });
}

bool GpuMemory::write_seq(uint64_t va, size_t len, uint64_t &seq, std::vector<uint64_t> *runs)
{
    if (observer_) {
        observer_->on_access(*this, va, len, false);
    }
    std::vector<uint64_t> own;
    std::vector<uint64_t> &r = runs ? *runs : own;
    r.clear();
    if (!access(va, len, false, [&](uint64_t pa, size_t, size_t chunk) {
            if (!r.empty() && r[r.size() - 2] + r.back() == pa) {
                r.back() += chunk;
            } else {
                r.push_back(pa);
                r.push_back(chunk);
            }
            return true;
        })) {
        return false;
    }
    if (observer_) {
        observer_->on_read_runs(*this, r);
    }
    seq = runs_seq(r);
    return true;
}

uint64_t GpuMemory::runs_seq(const std::vector<uint64_t> &runs) const
{
    uint64_t seq = 0;
    for (size_t i = 0; i < runs.size(); i += 2) {
        seq = std::max(seq, host_.write_seq(host_.opaque, runs[i], runs[i + 1]));
    }
    return seq;
}

void *GpuMemory::host_ptr(uint64_t va, size_t len, bool is_write)
{
    if (!host_.phys_ram_ptr || len == 0) {
        return nullptr;
    }
    uint8_t *base = nullptr;
    const bool ok = access(va, len, is_write, [&](uint64_t pa, size_t off, size_t chunk) {
        auto *p = static_cast<uint8_t *>(host_.phys_ram_ptr(host_.opaque, pa, chunk, is_write));
        if (!p) {
            return false;
        }
        if (off == 0) {
            base = p;
        } else if (p != base + off) {
            return false;
        }
        return true;
    });
    return ok ? base : nullptr;
}

} // namespace tegra_gpu
