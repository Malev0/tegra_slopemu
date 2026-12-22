/*
 * T239 NVDEC (video decoder) job completion
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_TEGRA2_T239_NVDEC_H
#define HW_ARM_TEGRA2_T239_NVDEC_H

#include "exec/memory.h"

#define T239_NVDEC_NUM_METHODS  0x200

typedef struct T239NvdecState {
    uint32_t regs[T239_NVDEC_NUM_METHODS];
} T239NvdecState;

void t239_nvdec_method(T239NvdecState *s, AddressSpace *as, uint32_t method, uint32_t v);

#endif
