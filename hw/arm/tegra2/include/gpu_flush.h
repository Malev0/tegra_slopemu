/*
 * Make the GPU's lazily written render targets visible in guest memory.
 *
 * This work is licensed under the GNU GPL license version 2 or later.
 */

#ifndef TEGRA_GPU_FLUSH_H
#define TEGRA_GPU_FLUSH_H

/* See tegra_gpu_flush_all() in ahb/gpu/core/gpu_core.h. */
void tegra_gpu_flush_all(void);

#endif
