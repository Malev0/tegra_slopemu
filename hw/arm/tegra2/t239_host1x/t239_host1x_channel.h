/*
 * T239 host1x channels
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_TEGRA2_T239_HOST1X_CHANNEL_H
#define HW_ARM_TEGRA2_T239_HOST1X_CHANNEL_H

#include "exec/memory.h"
#include "t239_nvdec.h"
#include "t239_nvenc.h"
#include "t239_vic.h"

typedef struct T239Host1xChannelOps {
    uint32_t (*syncpt_read)(void *opaque, unsigned id);
    void (*syncpt_incr)(void *opaque, unsigned id);
} T239Host1xChannelOps;

typedef struct T239Host1xChannel {
    /* Set by the owner */
    const T239Host1xChannelOps *ops;
    void *opaque;
    AddressSpace *as;
    unsigned vm;
    unsigned index;

    uint64_t get;             /* DMAGET */
    uint64_t gather;          /* Current gather: next word and words left */
    uint32_t gather_words;
    uint32_t class_id;
    uint32_t method;          /* THI METHOD0 */
    uint32_t payload;
    uint32_t data_reg;        /* Opcode in progress: register, mask, step, words left */
    uint32_t data_mask;
    uint32_t data_incr;
    uint32_t data_words;
    uint32_t wait_id;
    uint32_t wait_thresh;
    bool waiting;
    bool running;
    bool kicked;              /* PUT or a syncpoint changed: run it */
    T239VicState vic;
    T239NvdecState nvdec;     /* Not saved, as nvenc */
    T239NvencState nvenc;     /* Not saved: every job sets all it uses */
} T239Host1xChannel;

extern const VMStateDescription vmstate_t239_host1x_channel;

/*
 * Runs the channel's commands up to PUT or an unsatisfied syncpoint wait. Call
 * with the BQL held; long jobs release it meanwhile.
 */
void t239_host1x_channel_run(T239Host1xChannel *ch, uint64_t put);

#endif
