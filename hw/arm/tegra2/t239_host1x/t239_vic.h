/*
 * T239 VIC (video image compositor) methods, high-level
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_TEGRA2_T239_VIC_H
#define HW_ARM_TEGRA2_T239_VIC_H

#include "exec/memory.h"

#define T239_VIC_NUM_METHODS  0x800

typedef struct T239VicState {
    uint32_t regs[T239_VIC_NUM_METHODS];
    uint64_t thumbnail;       /* Last recorder thumbnail: address, host time in us */
    int64_t thumbnail_time;
} T239VicState;

void t239_vic_method(T239VicState *s, AddressSpace *as, uint32_t method, uint32_t v);

#endif
