/*
 * Writes to Tegra DRAM, for device models that keep copies of memory.
 *
 * QEMU's VGA dirty log tells which pages were written since it was last
 * cleared. Since several devices look at the same pages, the log is
 * folded into a write sequence number per page, which each of them can
 * compare against what it saw before.
 *
 * This work is licensed under the GNU GPL license version 2 or later.
 */

#include "qemu/osdep.h"
#include "qemu/lockable.h"
#include "qemu/rcu.h"
#include "qemu/thread.h"
#include "exec/exec-all.h"
#include "exec/ram_addr.h"
#include "write_tracker.h"

static struct {
    QemuMutex lock;
    MemoryRegion *dram;
    uint64_t *page_seq;
    uint64_t seq;
} tracker;

void tegra_write_tracker_init(MemoryRegion *dram)
{
    qemu_mutex_init(&tracker.lock);
    tracker.dram = dram;
    tracker.page_seq = g_new0(uint64_t, memory_region_size(dram) >> TARGET_PAGE_BITS);
    memory_region_set_log(dram, true, DIRTY_MEMORY_VGA);
}

/* Bytes [offset, offset + len) of DRAM; called with the lock held. */
static uint64_t tegra_dram_write_seq(hwaddr offset, hwaddr len)
{
    ram_addr_t base = memory_region_get_ram_addr(tracker.dram);
    uint64_t first = offset >> TARGET_PAGE_BITS;
    uint64_t last = (offset + len - 1) >> TARGET_PAGE_BITS;
    uint64_t seq = 0;

    if (cpu_physical_memory_get_dirty(base + offset, len, DIRTY_MEMORY_VGA)) {
        /*
         * The log is cleared in whole words of its bitmap, beyond the range
         * asked for: take note of all of these pages, and have the vCPUs
         * report writes to all of them again.
         */
        ram_addr_t align = (ram_addr_t)BITS_PER_LONG << TARGET_PAGE_BITS;
        ram_addr_t begin = MAX(QEMU_ALIGN_DOWN(base + offset, align), base);
        ram_addr_t end = MIN(QEMU_ALIGN_UP(base + offset + len, align),
                             base + memory_region_size(tracker.dram));
        g_autofree DirtyBitmapSnapshot *snap =
            cpu_physical_memory_snapshot_and_clear_dirty(tracker.dram, begin - base,
                                                         end - begin, DIRTY_MEMORY_VGA);
        uint64_t next = ++tracker.seq;

        for (uint64_t page = (begin - base) >> TARGET_PAGE_BITS;
             page < (end - base) >> TARGET_PAGE_BITS; page++) {
            if (cpu_physical_memory_snapshot_get_dirty(snap,
                    base + (page << TARGET_PAGE_BITS), TARGET_PAGE_SIZE)) {
                tracker.page_seq[page] = next;
            }
        }
    }
    for (uint64_t page = first; page <= last; page++) {
        seq = MAX(seq, tracker.page_seq[page]);
    }
    return seq;
}

uint64_t tegra_write_seq(AddressSpace *as, hwaddr addr, hwaddr len)
{
    uint64_t seq = 0;
    hwaddr run_start = 0, run_len = 0;

    if (!tracker.dram) {
        return qatomic_fetch_inc(&tracker.seq) + 1;
    }
    RCU_READ_LOCK_GUARD();
    QEMU_LOCK_GUARD(&tracker.lock);
    /*
     * Clearing the dirty log resets the TLBs of every vCPU whatever the
     * length, and an IOMMU translates a page at a time: look at physically
     * contiguous runs as a whole.
     */
    while (len) {
        hwaddr xlat, plen = len;
        MemoryRegion *mr = address_space_translate(as, addr, &xlat, &plen, false,
                                                   MEMTXATTRS_UNSPECIFIED);

        if (mr != tracker.dram || plen == 0) {
            return ++tracker.seq;
        }
        if (run_len && xlat == run_start + run_len) {
            run_len += plen;
        } else {
            if (run_len) {
                seq = MAX(seq, tegra_dram_write_seq(run_start, run_len));
            }
            run_start = xlat;
            run_len = plen;
        }
        addr += plen;
        len -= plen;
    }
    if (run_len) {
        seq = MAX(seq, tegra_dram_write_seq(run_start, run_len));
    }
    return seq;
}

bool tegra_write_dram(AddressSpace *as, hwaddr addr, const void *buf, hwaddr len)
{
    const uint8_t *in = buf;

    if (!tracker.dram) {
        return false;
    }
    RCU_READ_LOCK_GUARD();
    while (len) {
        hwaddr xlat, plen = len;
        MemoryRegion *mr = address_space_translate(as, addr, &xlat, &plen, true,
                                                   MEMTXATTRS_UNSPECIFIED);

        if (mr != tracker.dram || plen == 0) {
            return false;
        }
        memcpy((uint8_t *)memory_region_get_ram_ptr(mr) + xlat, in, plen);

        /* As invalidate_and_set_dirty() of the memory API, without the VGA log. */
        ram_addr_t ram = memory_region_get_ram_addr(mr) + xlat;
        uint8_t mask = memory_region_get_dirty_log_mask(mr) & ~(1 << DIRTY_MEMORY_VGA);

        if (mask) {
            mask = cpu_physical_memory_range_includes_clean(ram, plen, mask);
        }
        if (mask & (1 << DIRTY_MEMORY_CODE)) {
            tb_invalidate_phys_range(ram, ram + plen - 1);
            mask &= ~(1 << DIRTY_MEMORY_CODE);
        }
        if (mask) {
            cpu_physical_memory_set_dirty_range(ram, plen, mask);
        }
        WITH_QEMU_LOCK_GUARD(&tracker.lock) {
            uint64_t next = ++tracker.seq;

            for (uint64_t page = xlat >> TARGET_PAGE_BITS;
                 page <= (xlat + plen - 1) >> TARGET_PAGE_BITS; page++) {
                tracker.page_seq[page] = next;
            }
        }
        in += plen;
        addr += plen;
        len -= plen;
    }
    return true;
}
