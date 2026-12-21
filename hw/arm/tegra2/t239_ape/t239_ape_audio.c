/*
 * T239 research emulator: APE audio data path (AHUB, ADMAIF, ADMA)
 *
 * The register layouts are those of Tegra186 and later, at T239's own
 * addresses. The ADSP firmware programs them through its 0x0a000000 window,
 * and audio probes the same blocks before it starts the ADSP:
 *
 *   0x0a000000  AXBAR: one source mask per client input (n * 4). Input
 *               0x10 + k is I2S(k + 1); source bit n is ADMAIF(n + 1).
 *   0x0a020000  I2S1-I2S6, 64 KiB apart. "RX" is the direction from the
 *               AHUB to the pins (+0x00), "TX" from the pins (+0x40).
 *   0x0a5c0000  ADMAIF: 20 channels of 0x40 bytes, from the AHUB to memory
 *               at +0x000 and from memory to the AHUB at +0x500; global
 *               enable and reset at +0xd00.
 *   0x0a600000  ADMA: global registers; 32 channels of 0x100 bytes at
 *               +0x10000. Channel n's end of transfer is AGIC interrupt
 *               32 + n (audio's interrupt table: "AdmaEot<n>").
 *
 * A playback buffer goes memory -> ADMA channel -> ADMAIF -> AXBAR -> I2S.
 * The firmware starts one transfer per buffer ("once" mode) and mixes and
 * queues the next one from the end of transfer interrupt, so this model
 * moves data at the I2S rate of the virtual clock: without the interrupts
 * audio stops after its first buffer. Capture channels deliver silence.
 *
 * I2S3 drives the ALC5658 codec (speakers and headphones); its samples go
 * to the QEMU audio backend. I2S4 is the front-end input processor: what
 * the firmware plays there is consumed but not heard.
 *
 * Every I2S clock the firmware requests is 1.536 MHz with 32-bit frames,
 * hence the fixed 48 kHz rate. FIFO underruns are not modelled: a transfer
 * queued a little late continues the previous one's schedule, since the
 * emulated ADSP can be slower than the real one.
 *
 * Set T239_TRACE_AUDIO=1 to log stream starts with their formats, and once
 * a second the peak sample level.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "migration/vmstate.h"
#include "sysemu/dma.h"
#include "t239_ape_audio.h"

#define SAMPLE_RATE             48000

/* I2S and ADMAIF: one 0x40 byte block per direction. */
#define DIR_ENABLE              0x00
#define DIR_SOFT_RESET          0x04
#define DIR_STATUS              0x0c
#define DIR_INT_STATUS          0x10
#define DIR_INT_SET             0x18
#define DIR_INT_CLEAR           0x1c
#define DIR_CIF_CTRL            0x20
#define I2S_TX                  0x40
#define I2S_ENABLE              0x80
#define I2S_SOFT_RESET          0x84
#define I2S_STATUS              0x8c
#define ADMAIF_TX               0x500
#define ADMAIF_GLOBAL_ENABLE    0xd00
#define ADMAIF_GLOBAL_RESET     0xd04

#define AXBAR_I2S1_RX           (0x10 * 4)

#define ADMA_GLOBAL_RESET       0x04
#define ADMA_CH_PAGE            0x10000

/* ADMA channel registers. */
#define CH_CMD                  (0x00 / 4)
#define CH_SOFT_RESET           (0x04 / 4)
#define CH_STATUS               (0x0c / 4)
#define CH_INT_STATUS           (0x10 / 4)
#define CH_INT_SET              (0x18 / 4)
#define CH_INT_CLEAR            (0x1c / 4)
#define CH_CTRL                 (0x24 / 4)
#define CH_TC_STATUS            (0x30 / 4)
#define CH_SOURCE               (0x34 / 4)
#define CH_TARGET               (0x3c / 4)
#define CH_TC                   (0x44 / 4)
#define CH_TRANSFER_STATUS      (0x54 / 4)

#define CTRL_MODE_CONTINUOUS    2
#define CTRL_AHUB_TO_MEMORY     2
#define CTRL_MEMORY_TO_AHUB     4

/* How late a transfer may be queued and still follow on from the last one. */
#define LATE_NS                 (40 * SCALE_MS)
/* Longest step of a continuous transfer. */
#define STEP_NS                 (5 * SCALE_MS)

/* Host FIFO, in frames: start at 40 ms, drop to 60 ms if it reaches 340 ms. */
#define FIFO_FRAMES             16384
#define FIFO_START              (SAMPLE_RATE / 25)
#define FIFO_TRIM               (SAMPLE_RATE * 6 / 100)

typedef struct Stream {
    unsigned admaif;        /* 0-based */
    int i2s;                /* 0-based, or -1 if AXBAR does not connect one */
    unsigned channels;
    unsigned sample_bytes;  /* in memory */
    unsigned frame_bytes;
    bool to_ahub, to_memory, continuous;
} Stream;

static Stream t239_adma_stream(T239ApeAudioState *s, T239AdmaChannel *ch)
{
    uint32_t ctrl = ch->regs[CH_CTRL];
    uint32_t dir = extract32(ctrl, 12, 4), cif, bits;
    Stream st = {
        .i2s = -1,
        .to_ahub = dir == CTRL_MEMORY_TO_AHUB,
        .to_memory = dir == CTRL_AHUB_TO_MEMORY,
        .continuous = extract32(ctrl, 8, 3) == CTRL_MODE_CONTINUOUS,
    };
    /* 1-based request lines: 31:27 towards the AHUB, 26:22 from it. */
    unsigned request = st.to_ahub ? extract32(ctrl, 27, 5) : extract32(ctrl, 22, 5);

    st.admaif = request ? (request - 1) % T239_ADMAIF_NUM_CH : 0;
    cif = s->admaif[((st.to_ahub ? ADMAIF_TX : 0) + st.admaif * 0x40 + DIR_CIF_CTRL) / 4];
    /* 19:16 client channels - 1; 10:8 client sample size, in 4-bit steps. */
    st.channels = extract32(cif, 16, 4) + 1;
    bits = (extract32(cif, 8, 3) + 1) * 4;
    /* Bits 31 and 30 pack 8 and 16-bit samples; others take a word each. */
    st.sample_bytes = bits == 16 && (cif & BIT(30)) ? 2 : bits == 8 && (cif & BIT(31)) ? 1 : 4;
    st.frame_bytes = st.channels * st.sample_bytes;
    for (unsigned i = 0; i < T239_APE_NUM_I2S; i++) {
        uint32_t mask = s->axbar[AXBAR_I2S1_RX / 4 + i];

        if (st.to_ahub && st.admaif < 32 && (mask & BIT(st.admaif))) {
            st.i2s = i;
            break;
        }
    }
    return st;
}

/* Host side */

static void t239_audio_callback(void *opaque, int free)
{
    T239ApeAudioState *s = opaque;
    bool idle = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->push_ns > LATE_NS;

    if (!s->playing) {
        /* The end of a sound shorter than the start level is played too. */
        if (s->fifo_len < FIFO_START && !idle) {
            return;
        }
        s->playing = true;
    }
    while (free >= 4 && s->fifo_len) {
        uint32_t n = MIN(MIN(free / 4, s->fifo_len), FIFO_FRAMES - s->fifo_head);
        size_t written = AUD_write(s->voice, &s->fifo[s->fifo_head], n * 4) / 4;

        if (!written) {
            return;
        }
        s->fifo_head = (s->fifo_head + written) % FIFO_FRAMES;
        s->fifo_len -= written;
        free -= written * 4;
    }
    /* An empty FIFO alone is normal: the mixer behind it holds the slack. */
    if (!s->fifo_len && idle) {
        s->playing = false;
    }
}

static void t239_audio_push(T239ApeAudioState *s, int16_t left, int16_t right)
{
    if (s->fifo_len == FIFO_FRAMES) {
        uint32_t drop = FIFO_FRAMES - FIFO_TRIM;

        s->fifo_head = (s->fifo_head + drop) % FIFO_FRAMES;
        s->fifo_len -= drop;
    }
    s->fifo[(s->fifo_head + s->fifo_len) % FIFO_FRAMES] =
        (uint16_t)left | (uint32_t)(uint16_t)right << 16;
    s->fifo_len++;
}

/* A sample as signed 16-bit. */
static int16_t t239_audio_sample(const uint8_t *p, unsigned bytes, bool wide)
{
    switch (bytes) {
    case 1:
        return (int8_t)p[0] * 256;
    case 2:
        return lduw_le_p(p);
    default:
        return wide ? (int32_t)ldl_le_p(p) >> 16 : (int16_t)lduw_le_p(p);
    }
}

/* ADMA */

static void t239_adma_update_irq(T239ApeAudioState *s, unsigned n)
{
    qemu_set_irq(s->irq[n], s->ch[n].regs[CH_INT_STATUS] & 1);
}

static void t239_adma_move(T239ApeAudioState *s, T239AdmaChannel *ch, const Stream *st,
                           uint32_t offset, uint32_t len)
{
    uint32_t addr = ch->regs[st->to_ahub ? CH_SOURCE : CH_TARGET] + offset;
    bool heard = s->voice && st->i2s == (int)s->output_i2s - 1;
    uint32_t cif = s->admaif[(ADMAIF_TX + st->admaif * 0x40 + DIR_CIF_CTRL) / 4];
    bool wide = extract32(cif, 8, 3) == 7;
    uint8_t buf[3840];
    uint32_t chunk = sizeof(buf) / st->frame_bytes * st->frame_bytes;

    if (st->to_memory) {
        dma_memory_set(&s->dma_as, addr, 0, len, MEMTXATTRS_UNSPECIFIED);
        ch->stat_frames += len / st->frame_bytes;
    }
    if (!st->to_ahub || (!heard && !s->trace)) {
        return;
    }
    while (len >= st->frame_bytes) {
        uint32_t n = MIN(len, chunk) / st->frame_bytes * st->frame_bytes;

        if (dma_memory_read(&s->dma_as, addr, buf, n, MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
            memset(buf, 0, n);
        }
        for (uint32_t i = 0; i < n; i += st->frame_bytes) {
            int16_t l = t239_audio_sample(&buf[i], st->sample_bytes, wide);
            int16_t r = st->channels == 1 ? l :
                        t239_audio_sample(&buf[i + st->sample_bytes], st->sample_bytes, wide);

            ch->peak = MAX(ch->peak, MAX(abs(l), abs(r)));
            if (heard) {
                t239_audio_push(s, l, r);
            }
        }
        if (heard) {
            s->push_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        }
        ch->stat_frames += n / st->frame_bytes;
        addr += n;
        len -= n;
    }
}

static int64_t t239_adma_duration(const Stream *st, uint64_t bytes)
{
    return muldiv64(bytes, NANOSECONDS_PER_SECOND, SAMPLE_RATE * st->frame_bytes);
}

static void t239_adma_trace_stats(T239ApeAudioState *s, unsigned n, const Stream *st, int64_t now)
{
    T239AdmaChannel *ch = &s->ch[n];

    if (!s->trace || now - ch->stat_ns < NANOSECONDS_PER_SECOND) {
        return;
    }
    qemu_log("t239-audio: ch%u %s ADMAIF%u I2S%d: %u transfers, %" PRIu64 " frames in %" PRId64
             " ms, peak %u/32768\n", n, st->to_ahub ? "out" : "in", st->admaif + 1, st->i2s + 1,
             ch->stat_transfers, ch->stat_frames, (now - ch->stat_ns) / SCALE_MS, ch->peak);
    ch->stat_ns = now;
    ch->stat_frames = 0;
    ch->stat_transfers = 0;
    ch->peak = 0;
}

/* Move the data due by now, and raise the interrupts of finished transfers. */
static void t239_adma_advance(T239ApeAudioState *s, unsigned n)
{
    T239AdmaChannel *ch = &s->ch[n];
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint32_t tc = ch->regs[CH_TC];
    uint64_t due;
    Stream st;

    if (!ch->running) {
        return;
    }
    st = t239_adma_stream(s, ch);
    if (tc < st.frame_bytes) {
        tc = 0;
        due = 0;
    } else {
        due = now <= ch->start_ns ? 0 :
              muldiv64(now - ch->start_ns, SAMPLE_RATE, NANOSECONDS_PER_SECOND) * st.frame_bytes;
        /* The division rounds down: a transfer is over at its own deadline. */
        if (!st.continuous && now >= ch->start_ns + t239_adma_duration(&st, tc)) {
            due = tc;
        }
        if (st.continuous && due > ch->done + tc) {
            ch->done = (due - tc) / st.frame_bytes * st.frame_bytes;    /* fell behind */
        }
    }
    while (ch->done < due) {
        uint32_t offset = ch->done % tc;
        uint32_t len = MIN(due - ch->done, tc - offset);

        t239_adma_move(s, ch, &st, offset, len);
        ch->done += len;
        if (st.continuous && offset + len == tc) {
            ch->regs[CH_TRANSFER_STATUS] = (uint16_t)(ch->regs[CH_TRANSFER_STATUS] + 1);
            ch->regs[CH_INT_STATUS] |= 1;
            ch->stat_transfers++;
        }
    }
    if (!st.continuous && ch->done >= tc) {
        ch->running = false;
        ch->end_ns = ch->start_ns + t239_adma_duration(&st, tc);
        ch->regs[CH_CMD] &= ~1u;
        ch->regs[CH_TRANSFER_STATUS] = (uint16_t)(ch->regs[CH_TRANSFER_STATUS] + 1);
        ch->regs[CH_INT_STATUS] |= 1;
        ch->stat_transfers++;
    }
    t239_adma_trace_stats(s, n, &st, now);
    if (ch->running) {
        int64_t left = t239_adma_duration(&st, tc);

        timer_mod(ch->timer, st.continuous ? now + (tc ? MAX(SCALE_MS, MIN(STEP_NS, left)) :
                                                    STEP_NS) :
                             ch->start_ns + left);
    }
    t239_adma_update_irq(s, n);
}

typedef struct T239AdmaTimer {
    T239ApeAudioState *s;
    unsigned n;
} T239AdmaTimer;

static void t239_adma_timer(void *opaque)
{
    T239AdmaTimer *t = opaque;

    t239_adma_advance(t->s, t->n);
}

static void t239_adma_start(T239ApeAudioState *s, unsigned n)
{
    T239AdmaChannel *ch = &s->ch[n];
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    Stream st = t239_adma_stream(s, ch);
    bool follows = !st.continuous && ch->end_ns && now - ch->end_ns < LATE_NS;

    if (extract32(ch->regs[CH_CTRL], 8, 3) > CTRL_MODE_CONTINUOUS ||
        (!st.to_ahub && !st.to_memory)) {
        qemu_log_mask(LOG_UNIMP, "t239-audio: ch%u: unsupported transfer, CTRL 0x%08x\n",
                      n, ch->regs[CH_CTRL]);
    }
    /* A late buffer is still part of the same stream. Retain interval
     * statistics across it and log a restart only after a long gap. */
    if (s->trace && (!ch->trace_started ||
                     now - ch->trace_last_start_ns >= NANOSECONDS_PER_SECOND)) {
        qemu_log("t239-audio: ch%u start: %s ADMAIF%u I2S%d, %u Hz, %u channels, %u-byte samples, "
                 "%s, %u bytes at 0x%08x\n", n, st.to_ahub ? "out" : "in", st.admaif + 1,
                 st.i2s + 1, SAMPLE_RATE, st.channels, st.sample_bytes,
                 st.continuous ? "continuous" : "once", ch->regs[CH_TC],
                 ch->regs[st.to_ahub ? CH_SOURCE : CH_TARGET]);
        ch->trace_started = true;
        ch->stat_ns = now;
        ch->stat_frames = 0;
        ch->stat_transfers = 0;
        ch->peak = 0;
    }
    if (s->trace) {
        ch->trace_last_start_ns = now;
    }
    ch->running = true;
    ch->done = 0;
    ch->start_ns = follows ? ch->end_ns : now;
    timer_mod(ch->timer, now + (st.continuous ? STEP_NS :
                                MAX(0, ch->start_ns - now +
                                       t239_adma_duration(&st, ch->regs[CH_TC]))));
}

static void t239_adma_stop(T239ApeAudioState *s, unsigned n)
{
    T239AdmaChannel *ch = &s->ch[n];

    t239_adma_advance(s, n);
    ch->running = false;
    ch->end_ns = 0;
    timer_del(ch->timer);
}

static void t239_adma_reset_channel(T239ApeAudioState *s, unsigned n)
{
    T239AdmaChannel *ch = &s->ch[n];

    ch->running = false;
    ch->end_ns = 0;
    ch->done = 0;
    timer_del(ch->timer);
    memset(ch->regs, 0, sizeof(ch->regs));
    t239_adma_update_irq(s, n);
}

static uint64_t t239_adma_read(void *opaque, hwaddr addr, unsigned size)
{
    T239ApeAudioState *s = opaque;
    unsigned n = (addr - ADMA_CH_PAGE) / 0x100;
    unsigned reg = (addr & 0xff) / 4;
    T239AdmaChannel *ch;

    if (addr < ADMA_CH_PAGE) {
        return addr < sizeof(s->adma_global) ? s->adma_global[reg] : 0;
    }
    if (n >= T239_ADMA_NUM_CH) {
        return 0;
    }
    ch = &s->ch[n];
    switch (reg) {
    case CH_STATUS:
        return ch->running;
    case CH_TC_STATUS:
        /* Bytes left: the firmware finds its position in the buffer with it. */
        t239_adma_advance(s, n);
        return ch->regs[CH_TC] ? ch->regs[CH_TC] - (ch->running ? ch->done % ch->regs[CH_TC] :
                                                                  ch->regs[CH_TC]) : 0;
    default:
        return ch->regs[reg];
    }
}

static void t239_adma_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    T239ApeAudioState *s = opaque;
    unsigned n = (addr - ADMA_CH_PAGE) / 0x100;
    unsigned reg = (addr & 0xff) / 4;
    T239AdmaChannel *ch;

    if (addr < ADMA_CH_PAGE) {
        if (addr == ADMA_GLOBAL_RESET) {
            if (val & 1) {
                memset(s->adma_global, 0, sizeof(s->adma_global));
                for (n = 0; n < T239_ADMA_NUM_CH; n++) {
                    t239_adma_reset_channel(s, n);
                }
            }
        } else if (addr < sizeof(s->adma_global)) {
            s->adma_global[reg] = val;
        }
        return;
    }
    if (n >= T239_ADMA_NUM_CH) {
        return;
    }
    ch = &s->ch[n];
    switch (reg) {
    case CH_CMD:
        ch->regs[reg] = val;
        if ((val & 1) && !ch->running) {
            t239_adma_start(s, n);
        } else if (!(val & 1) && ch->running) {
            t239_adma_stop(s, n);
        }
        break;
    case CH_SOFT_RESET:
        if (val & 1) {
            t239_adma_reset_channel(s, n);
        }
        break;
    case CH_INT_SET:
        ch->regs[CH_INT_STATUS] |= val;
        t239_adma_update_irq(s, n);
        break;
    case CH_INT_CLEAR:
        ch->regs[CH_INT_STATUS] &= ~val;
        t239_adma_update_irq(s, n);
        break;
    case CH_STATUS:
    case CH_INT_STATUS:
    case CH_TC_STATUS:
    case CH_TRANSFER_STATUS:
        break;                                  /* read-only */
    default:
        ch->regs[reg] = val;
        break;
    }
}

/*
 * I2S and ADMAIF directions start and stop at once: STATUS follows ENABLE,
 * and a soft reset is over by the time the driver reads it back.
 */
static void t239_audio_dir_write(uint32_t *regs, unsigned reg, uint32_t val)
{
    switch (reg) {
    case DIR_SOFT_RESET:
        if (val & 1) {
            memset(regs, 0, 0x40);
        }
        break;
    case DIR_STATUS:
    case DIR_INT_STATUS:
        break;                                  /* read-only */
    case DIR_INT_SET:
        regs[DIR_INT_STATUS / 4] |= val;
        break;
    case DIR_INT_CLEAR:
        regs[DIR_INT_STATUS / 4] &= ~val;
        break;
    default:
        regs[reg / 4] = val;
        break;
    }
}

static uint64_t t239_i2s_read(void *opaque, hwaddr addr, unsigned size)
{
    T239ApeAudioState *s = opaque;
    uint32_t *regs = s->i2s[addr >> 16];

    addr &= 0xffff;
    switch (addr) {
    case DIR_STATUS:
    case I2S_TX + DIR_STATUS:
        return regs[(addr - DIR_STATUS) / 4] & 1;
    case I2S_STATUS:
        return regs[I2S_ENABLE / 4] & 1;
    default:
        return addr < 0x100 ? regs[addr / 4] : 0;
    }
}

static void t239_i2s_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    T239ApeAudioState *s = opaque;
    uint32_t *regs = s->i2s[addr >> 16];

    addr &= 0xffff;
    if (addr < 2 * I2S_TX) {
        t239_audio_dir_write(&regs[(addr & I2S_TX) / 4], addr & 0x3f, val);
    } else if (addr == I2S_SOFT_RESET) {
        if (val & 1) {
            memset(regs, 0, 0x100);
        }
    } else if (addr < 0x100 && addr != I2S_STATUS) {
        regs[addr / 4] = val;
    }
}

static uint64_t t239_admaif_read(void *opaque, hwaddr addr, unsigned size)
{
    T239ApeAudioState *s = opaque;

    if (addr >= sizeof(s->admaif)) {
        return 0;
    }
    if (addr < 2 * ADMAIF_TX && (addr & 0x3f) == DIR_STATUS) {
        return s->admaif[(addr - DIR_STATUS) / 4] & 1;
    }
    return s->admaif[addr / 4];
}

static void t239_admaif_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    T239ApeAudioState *s = opaque;

    if (addr < 2 * ADMAIF_TX) {
        t239_audio_dir_write(&s->admaif[(addr & ~0x3f) / 4], addr & 0x3f, val);
    } else if (addr == ADMAIF_GLOBAL_RESET) {
        if (val & 1) {
            memset(s->admaif, 0, sizeof(s->admaif));
        }
    } else if (addr < sizeof(s->admaif)) {
        s->admaif[addr / 4] = val;
    }
}

static uint64_t t239_axbar_read(void *opaque, hwaddr addr, unsigned size)
{
    T239ApeAudioState *s = opaque;

    return addr < sizeof(s->axbar) ? s->axbar[addr / 4] : 0;
}

static void t239_axbar_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    T239ApeAudioState *s = opaque;

    if (addr < sizeof(s->axbar)) {
        s->axbar[addr / 4] = val;
    }
}

#define AUDIO_OPS(name)                                             \
    static const MemoryRegionOps t239_##name##_ops = {              \
        .read = t239_##name##_read,                                 \
        .write = t239_##name##_write,                               \
        .endianness = DEVICE_LITTLE_ENDIAN,                         \
        .valid = { .min_access_size = 4, .max_access_size = 4 },    \
    }

AUDIO_OPS(axbar);
AUDIO_OPS(i2s);
AUDIO_OPS(admaif);
AUDIO_OPS(adma);

static void t239_ape_audio_realize(DeviceState *dev, Error **errp)
{
    T239ApeAudioState *s = T239_APE_AUDIO(dev);
    struct audsettings as = {
        .freq = SAMPLE_RATE,
        .nchannels = 2,
        .fmt = AUDIO_FORMAT_S16,
        .endianness = 0,
    };

    if (!s->dma_mr) {
        error_setg(errp, "t239-ape-audio: the dma link must be set");
        return;
    }
    address_space_init(&s->dma_as, s->dma_mr, "t239-adma");
    s->fifo = g_new0(uint32_t, FIFO_FRAMES);
    for (unsigned n = 0; n < T239_ADMA_NUM_CH; n++) {
        T239AdmaTimer *t = g_new(T239AdmaTimer, 1);

        t->s = s;
        t->n = n;
        s->ch[n].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, t239_adma_timer, t);
    }
    /* No audio backend (-nodefaults): the streams still run, unheard. */
    if (AUD_register_card("t239-ape-audio", &s->card, NULL)) {
        s->voice = AUD_open_out(&s->card, NULL, "t239-codec", s, t239_audio_callback, &as);
        if (s->voice) {
            AUD_set_active_out(s->voice, 1);
        }
    }
    if (s->trace) {
        qemu_log("t239-audio: host output %s\n",
                 s->voice ? audio_get_id(&s->card) : "none");
    }
}

static void t239_ape_audio_init(Object *obj)
{
    T239ApeAudioState *s = T239_APE_AUDIO(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    s->trace = getenv("T239_TRACE_AUDIO") != NULL;
    memory_region_init_io(&s->axbar_mr, obj, &t239_axbar_ops, s, "t239-axbar", 0x10000);
    sysbus_init_mmio(sbd, &s->axbar_mr);
    memory_region_init_io(&s->i2s_mr, obj, &t239_i2s_ops, s, "t239-i2s",
                          T239_APE_NUM_I2S * 0x10000);
    sysbus_init_mmio(sbd, &s->i2s_mr);
    memory_region_init_io(&s->admaif_mr, obj, &t239_admaif_ops, s, "t239-admaif", 0x10000);
    sysbus_init_mmio(sbd, &s->admaif_mr);
    memory_region_init_io(&s->adma_mr, obj, &t239_adma_ops, s, "t239-adma", 0x20000);
    sysbus_init_mmio(sbd, &s->adma_mr);
    for (unsigned n = 0; n < T239_ADMA_NUM_CH; n++) {
        sysbus_init_irq(sbd, &s->irq[n]);
    }
}

static void t239_ape_audio_drop_fifo(T239ApeAudioState *s)
{
    s->fifo_head = 0;
    s->fifo_len = 0;
    s->push_ns = 0;
    s->playing = false;
}

static void t239_ape_audio_reset(DeviceState *dev)
{
    T239ApeAudioState *s = T239_APE_AUDIO(dev);

    memset(s->axbar, 0, sizeof(s->axbar));
    memset(s->i2s, 0, sizeof(s->i2s));
    memset(s->admaif, 0, sizeof(s->admaif));
    memset(s->adma_global, 0, sizeof(s->adma_global));
    for (unsigned n = 0; n < T239_ADMA_NUM_CH; n++) {
        t239_adma_reset_channel(s, n);
    }
    t239_ape_audio_drop_fifo(s);
}

static int t239_ape_audio_post_load(void *opaque, int version_id)
{
    /* The FIFO is host state: buffer up again. */
    t239_ape_audio_drop_fifo(opaque);
    return 0;
}

static const VMStateDescription vmstate_t239_adma_channel = {
    .name = "t239-ape-audio/channel",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, T239AdmaChannel, 0x100 / 4),
        VMSTATE_BOOL(running, T239AdmaChannel),
        VMSTATE_INT64(start_ns, T239AdmaChannel),
        VMSTATE_UINT64(done, T239AdmaChannel),
        VMSTATE_INT64(end_ns, T239AdmaChannel),
        VMSTATE_TIMER_PTR(timer, T239AdmaChannel),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_t239_ape_audio = {
    .name = "t239-ape-audio",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = t239_ape_audio_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(axbar, T239ApeAudioState, 0x400 / 4),
        VMSTATE_UINT32_2DARRAY(i2s, T239ApeAudioState, T239_APE_NUM_I2S, 0x100 / 4),
        VMSTATE_UINT32_ARRAY(admaif, T239ApeAudioState, 0x1000 / 4),
        VMSTATE_UINT32_ARRAY(adma_global, T239ApeAudioState, 0x100 / 4),
        VMSTATE_STRUCT_ARRAY(ch, T239ApeAudioState, T239_ADMA_NUM_CH, 1,
                             vmstate_t239_adma_channel, T239AdmaChannel),
        VMSTATE_END_OF_LIST()
    },
};

static Property t239_ape_audio_properties[] = {
    DEFINE_AUDIO_PROPERTIES(T239ApeAudioState, card),
    DEFINE_PROP_LINK("dma", T239ApeAudioState, dma_mr, TYPE_MEMORY_REGION, MemoryRegion *),
    DEFINE_PROP_UINT32("output-i2s", T239ApeAudioState, output_i2s, 3),
    DEFINE_PROP_END_OF_LIST(),
};

static void t239_ape_audio_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = t239_ape_audio_realize;
    dc->reset = t239_ape_audio_reset;
    dc->vmsd = &vmstate_t239_ape_audio;
    set_bit(DEVICE_CATEGORY_SOUND, dc->categories);
    device_class_set_props(dc, t239_ape_audio_properties);
}

static const TypeInfo t239_ape_audio_info = {
    .name = TYPE_T239_APE_AUDIO,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(T239ApeAudioState),
    .instance_init = t239_ape_audio_init,
    .class_init = t239_ape_audio_class_init,
};

static void t239_ape_audio_register_types(void)
{
    type_register_static(&t239_ape_audio_info);
}

type_init(t239_ape_audio_register_types)
