/*
 * Tegra X1 GM20B GPU core: channels (PFIFO/PBDMA front end).
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>
#include <vector>

#include "engine.h"
#include "memory.h"
#include "mme.h"
#include "mme_tu104.h"
#include "snapshot.h"

namespace tegra_gpu {

class Core;

class Channel {
public:
    Channel(Core &core, uint32_t id, uint64_t pdb, bool big_page_64k,
            uint32_t arch = TEGRA_GPU_ARCH_GM20B);

    uint32_t id() const { return id_; }
    Core &core() { return core_; }
    GpuMemory &memory() { return memory_; }
    bool ampere() const { return memory_.arch() == TEGRA_GPU_ARCH_GA10B; }
    /* Whether a block linear color surface at @va has Turing's order of sectors in a GOB. */
    bool turing_color(uint64_t va) { return ampere() && !memory_.maxwell_sectors(va); }

    /* Process GPFIFO entries [get, put). */
    void submit(uint64_t gpfifo_base, uint32_t entries, uint32_t get, uint32_t put);

    /* Host and engine state; load() is for a freshly constructed channel. */
    void save(SnapWriter &w) const;
    bool load(SnapReader &r);

    /* Services for engines. */
    void syncpt_incr(uint32_t id);
    /* Execute draws the engines held back. */
    void flush_pending();
    bool wait(const std::function<bool()> &ready);
    bool mem_write(uint64_t va, const void *buf, size_t len);
    /* mem_write() of each of @n words from @va on, at once where that is the same. */
    void mem_write_words(uint64_t va, const uint32_t *words, size_t n);
    /* A semaphore release: whatever was rendered becomes visible in memory first. */
    bool release_write(uint64_t va, const void *buf, size_t len);
    uint64_t timestamp() const;
    /* SET_RENDER_ENABLE: whether to run what follows, with @mode of the condition at @va. */
    bool render_condition(uint64_t va, uint32_t mode);
    void log_unimp(const char *fmt, ...) __attribute__((format(printf, 2, 3)));
    /* Log each distinct message once. */
    void log_once(const char *fmt, ...) __attribute__((format(printf, 2, 3)));
    /* Log only when method tracing is on. */
    void trace(const char *fmt, ...) __attribute__((format(printf, 2, 3)));

private:
    struct DmaState {
        uint32_t method = 0;
        uint32_t subchannel = 0;
        uint32_t count = 0;
        bool non_incrementing = false;
        bool increment_once = false;
    };

    void process_segment(uint64_t va, uint32_t words);
    /* Hand the engine a run of data at once if it takes it; the words used. */
    size_t data_run(const uint32_t *data, size_t words);
    void call_method(uint32_t subchannel, uint32_t method, uint32_t value, bool last_call);
    void host_method(uint32_t method, uint32_t value);
    void macro_call(Engine &engine, uint32_t method, uint32_t value, bool last_call);
    void macro_send(Engine &engine, uint32_t method, uint32_t value);
    uint32_t macro_read(Engine &engine, uint32_t method);
    void semaphore(uint32_t control);
    void semaphore_ampere(uint32_t control);

    Core &core_;
    uint32_t id_;
    GpuMemory memory_;
    DmaState dma_;
    std::array<uint32_t, 0x60> host_regs_{};
    std::array<Engine *, 8> subchannels_{};
    std::unordered_map<uint32_t, std::unique_ptr<Engine>> engines_;

    Mme mme_;
    MmeTu104 mme_tu104_; /* Turing-and-later MME (GA10B channels) */
    MmeTu104::MemReadFn mme_mem_read();
    MmeTu104::MemWriteFn mme_mem_write();
    uint32_t macro_method_ = 0; /* Macro being collected, 0 if none. */
    std::vector<uint32_t> macro_params_;
};

} // namespace tegra_gpu
