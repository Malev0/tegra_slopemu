/*
 * T239 NVENC (video encoder) job completion
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_TEGRA2_T239_NVENC_H
#define HW_ARM_TEGRA2_T239_NVENC_H

#include "exec/memory.h"

#define T239_NVENC_NUM_METHODS  0x200

typedef struct T239NvencState {
    uint32_t regs[T239_NVENC_NUM_METHODS];
} T239NvencState;

void t239_nvenc_method(T239NvencState *s, AddressSpace *as, uint32_t method, uint32_t v);

#endif
