/*
 * T239 research emulator: APE audio data path (AHUB, ADMAIF, ADMA)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_TEGRA2_T239_APE_AUDIO_H
#define HW_ARM_TEGRA2_T239_APE_AUDIO_H

#include "hw/sysbus.h"
#include "audio/audio.h"

#define TYPE_T239_APE_AUDIO "t239-ape-audio"
OBJECT_DECLARE_SIMPLE_TYPE(T239ApeAudioState, T239_APE_AUDIO)

/* Sysbus MMIO regions, in this order. */
#define T239_APE_AXBAR_BASE     0x0a000000
#define T239_APE_I2S_BASE       0x0a020000  /* I2S1-I2S6, 64 KiB each */
#define T239_APE_ADMAIF_BASE    0x0a5c0000
#define T239_APE_ADMA_BASE      0x0a600000  /* global page, channel page */

#define T239_ADMA_NUM_CH        32
#define T239_ADMAIF_NUM_CH      20
#define T239_APE_NUM_I2S        6
/* AGIC interrupt of ADMA channel 0 ("AdmaEot0"); channel n's follows it. */
#define T239_APE_AGIC_ADMA      32

typedef struct T239AdmaChannel {
    uint32_t regs[0x100 / 4];
    bool running;
    int64_t start_ns;       /* virtual time byte 0 of the transfer left memory */
    uint64_t done;          /* bytes moved since start_ns */
    int64_t end_ns;         /* when the last transfer finished */
    QEMUTimer *timer;

    /* tracing, not migrated */
    bool trace_started;
    int64_t trace_last_start_ns;
    int64_t stat_ns;
    uint64_t stat_frames;
    uint32_t stat_transfers;
    uint32_t peak;
} T239AdmaChannel;

struct T239ApeAudioState {
    SysBusDevice parent_obj;

    /* properties */
    QEMUSoundCard card;
    MemoryRegion *dma_mr;   /* the ADSP's bus */
    uint32_t output_i2s;    /* the I2S whose samples go to the host */

    MemoryRegion axbar_mr, i2s_mr, admaif_mr, adma_mr;
    AddressSpace dma_as;
    qemu_irq irq[T239_ADMA_NUM_CH];

    uint32_t axbar[0x400 / 4];
    uint32_t i2s[T239_APE_NUM_I2S][0x100 / 4];
    uint32_t admaif[0x1000 / 4];
    uint32_t adma_global[0x100 / 4];
    T239AdmaChannel ch[T239_ADMA_NUM_CH];

    /* Samples on their way to the host: 48 kHz 16-bit stereo frames. */
    SWVoiceOut *voice;
    uint32_t *fifo;
    uint32_t fifo_head, fifo_len;
    int64_t push_ns;        /* virtual time of the newest samples */
    bool playing;
    bool trace;
};

#endif
