/*
 * Make the GPU's lazily written render targets visible in guest memory.
 *
 * This work is licensed under the GNU GPL license version 2 or later.
 */

#ifndef TEGRA_GPU_FLUSH_H
#define TEGRA_GPU_FLUSH_H

/* See tegra_gpu_flush_all() in ahb/gpu/core/gpu_core.h. */
void tegra_gpu_flush_all(void);
void tegra_gpu_flush_host(const uint64_t *runs, size_t count);

/* Read a surface the GPU rendered, see gpu_core.h. */
const uint8_t *tegra_gpu_read_surface(const void *host, uint32_t row_bytes, uint32_t height,
                                      uint32_t block_height_log2, uint32_t *stride);

#endif
