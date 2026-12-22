/*
 * Tegra X1 GM20B GPU core: command processing.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 *
 * C interface between the QEMU device (gpu.c) and the C++ core. Only
 * standard C types are used here, so that the core does not need any
 * QEMU headers.
 */

#ifndef TEGRA_GPU_CORE_H
#define TEGRA_GPU_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Services the QEMU device provides to the core. */
typedef struct TegraGpuHost {
    void *opaque;
    /* Access GPU physical memory. Returns true on success. */
    bool (*phys_read)(void *opaque, uint64_t addr, void *buf, uint64_t len);
    bool (*phys_write)(void *opaque, uint64_t addr, const void *buf, uint64_t len);
    /*
     * If [addr, addr + len) lies in a single contiguous host RAM region,
     * returns the host pointer (for UMA zero-copy); otherwise NULL.
     */
    void *(*phys_ram_ptr)(void *opaque, uint64_t addr, uint64_t len, bool is_write);
    /*
     * A number that grows whenever [addr, addr + len) is written, by
     * anyone: it changed since a previous call if the result is larger.
     */
    uint64_t (*write_seq)(void *opaque, uint64_t addr, uint64_t len);
    /*
     * Optional: how often the guest invalidated the GPU's TLB. Translations
     * are kept until that changes, without it for one submission.
     */
    uint64_t (*tlb_invalidates)(void *opaque);
    /*
     * Optional: the time of the guest's system counter in nanoseconds, for the
     * timestamps in reports. Programs compare those with the CPU's time.
     */
    uint64_t (*time_ns)(void *opaque);
    void (*syncpt_incr)(void *opaque, uint32_t id);
    void (*log)(void *opaque, const char *msg);
    /*
     * Optional. Channel @id waits on a semaphore: run other channels until
     * @ready(@arg) holds, which is only called while no other channel runs.
     * Returns false if the wait was given up. Without it, acquires pass.
     */
    bool (*wait)(void *opaque, uint32_t id, bool (*ready)(void *arg), void *arg);
} TegraGpuHost;

#define TEGRA_GPU_ARCH_GM20B 0
#define TEGRA_GPU_ARCH_GA10B 1

/* What a channel's GPFIFO looks like, from its instance block. */
typedef struct TegraGpuChannelDesc {
    uint32_t id;
    uint64_t gpfifo_base;   /* GPU virtual address */
    uint32_t gpfifo_entries;
    uint64_t pdb;           /* Page directory base, GPU physical */
    bool big_page_64k;      /* Big page size is 64 KiB instead of 128 KiB */
    uint32_t arch;          /* TEGRA_GPU_ARCH_*; 0 for existing callers */
} TegraGpuChannelDesc;

typedef struct TegraGpuCore TegraGpuCore;

TegraGpuCore *tegra_gpu_core_new(const TegraGpuHost *host);
void tegra_gpu_core_free(TegraGpuCore *core);

/*
 * Create the host OpenGL context used for rendering. @drm_device selects a
 * GPU by DRM node path; NULL or "" picks one. Logs the renderer or the
 * reason it is unavailable; without it, draws are not executed.
 */
bool tegra_gpu_core_init_gl(TegraGpuCore *core, const char *drm_device);

/*
 * The directory (UTF-8) of the shader cache, unless T239_GPU_SHADER_CACHE
 * names one. Call before tegra_gpu_core_init_gl(); without one there is none.
 */
void tegra_gpu_core_set_shader_cache_dir(TegraGpuCore *core, const char *dir);

/* Write the GLSL of translated shaders to files in @dir; NULL disables. */
void tegra_gpu_core_set_shader_dump_dir(TegraGpuCore *core, const char *dir);

/* Log every method call, by class. */
void tegra_gpu_core_set_trace(TegraGpuCore *core, bool enable);

/* Translate an Ampere firmware address through the caller's GPU page table. */
bool tegra_gpu_core_translate_ga10b(TegraGpuCore *core, uint64_t pdb, uint64_t va,
                                    bool is_write, uint64_t *pa);

/* Process GPFIFO entries [get, put) of a channel. */
void tegra_gpu_core_submit(TegraGpuCore *core, const TegraGpuChannelDesc *desc,
                           uint32_t get, uint32_t put);

/*
 * Write every render target the GPU holds back to guest memory. Call before
 * anything else reads memory the GPU may have rendered to: display scanout,
 * VIC/2D blits, VM pause or snapshot. Callable from any thread; does not
 * take the BQL.
 */
void tegra_gpu_flush_all(void);

/*
 * The same for @count ranges of guest RAM only, given as pairs of host address
 * and length. Much cheaper when another device reads one surface.
 */
void tegra_gpu_flush_host(const uint64_t *runs, size_t count);

/*
 * If a renderer holds the current contents of the block linear surface of
 * 32-bit pixels at @host (its first byte in guest RAM), copy its first @height
 * rows of @row_bytes bytes to a buffer and return that, tightly packed rows of
 * *@stride bytes. It is valid until the next call. Returns NULL otherwise.
 * One thread at a time may use this; it must not hold the BQL.
 */
const uint8_t *tegra_gpu_read_surface(const void *host, uint32_t row_bytes, uint32_t height,
                                      uint32_t block_height_log2, uint32_t *stride);

/*
 * Serialize the channels and engine state (not caches or renderer objects).
 * Allocates *out with g_malloc; the caller frees it. Call while no
 * submission is running.
 */
size_t tegra_gpu_core_save(TegraGpuCore *core, uint8_t **out);
/* Replace the state with a saved one; false (state unchanged) if @buf is bad. */
bool tegra_gpu_core_load(TegraGpuCore *core, const uint8_t *buf, size_t len);

#ifdef __cplusplus
}
#endif

#endif
