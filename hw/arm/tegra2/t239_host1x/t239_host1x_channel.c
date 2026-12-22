/*
 * T239 host1x channels: the command DMA that feeds host1x engines
 *
 * A client writes host1x opcodes to a push buffer and moves DMAPUT. The
 * channel fetches up to DMAPUT through its VM's SMMU streams and sends the
 * register writes to the selected class. The channel registers follow
 * Linux's host1x08 (T234) layout, at n * 0x100 in the VM aperture:
 *
 *   0x00/04 DMASTART   0x08/0c DMAPUT   0x10/14 DMAGET   0x18/1c DMAEND
 *   0x20 DMACTRL (bit 0 stop, 1 GET reset, 2 GET initialised to PUT)
 *   0x84 SMMU stream id
 *
 * Classes: host1x itself (syncpoint waits and increments) and the VIC.
 * Jobs run at once in the DMAPUT write; a job whose syncpoint wait is not
 * satisfied stops there and continues when a syncpoint changes.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "sysemu/dma.h"
#include "migration/vmstate.h"
#include "t239_host1x_channel.h"
#include "t239_vic.h"

#define CLASS_HOST1X          0x01
#define CLASS_NVENC           0x21
#define CLASS_NVDEC           0xf0
#define CLASS_VIC             0x5d

/* Host1x class methods (word offsets) */
#define UCLASS_INCR_SYNCPT    0x00
#define UCLASS_WAIT_SYNCPT    0x08
#define UCLASS_LOAD_PAYLOAD   0x4e
#define UCLASS_WAIT_SYNCPT_32 0x50

/* Tegra host interface of every engine class (word offsets) */
#define THI_INCR_SYNCPT       0x00
#define THI_METHOD0           0x10
#define THI_METHOD1           0x11

#define MAX_OPS_PER_KICK      (1u << 20)
#define MAX_LOGS              512

static unsigned channel_logs;

#define CHLOG(ch, fmt, ...) \
    do { \
        if (channel_logs < MAX_LOGS) { \
            channel_logs++; \
            qemu_log_mask(LOG_UNIMP, "t239-host1x-vm%u ch%u: " fmt "\n", \
                          (ch)->vm, (ch)->index, ## __VA_ARGS__); \
        } \
    } while (0)

static bool read_word(T239Host1xChannel *ch, uint64_t iova, uint32_t *v)
{
    MemTxAttrs attrs = MEMTXATTRS_UNSPECIFIED;

    if (ldl_le_dma(ch->as, iova, v, attrs) != MEMTX_OK) {
        CHLOG(ch, "cannot fetch 0x%" PRIx64, iova);
        return false;
    }
    return true;
}

/* Next word: from the current gather, else from the push buffer. */
static bool fetch(T239Host1xChannel *ch, uint64_t put, uint32_t *v)
{
    if (ch->gather_words) {
        if (!read_word(ch, ch->gather, v)) {
            return false;
        }
        ch->gather += 4;
        ch->gather_words--;
        return true;
    }
    if (ch->get == put || !read_word(ch, ch->get, v)) {
        return false;
    }
    ch->get += 4;
    return true;
}

/* One register write to the current class. False: the channel must wait. */
static bool class_write(T239Host1xChannel *ch, uint32_t reg, uint32_t v)
{
    const T239Host1xChannelOps *ops = ch->ops;

    if (reg == THI_INCR_SYNCPT) {
        /* Conditions (OP_DONE and so on) hold at once: engines finish in the write. */
        CHLOG(ch, "class 0x%x syncpt incr 0x%08x", ch->class_id, v);
        ops->syncpt_incr(ch->opaque, v & 0x3ff);
        return true;
    }
    if (ch->class_id == CLASS_HOST1X) {
        switch (reg) {
        case UCLASS_WAIT_SYNCPT:
            ch->wait_id = v >> 24;
            ch->wait_thresh = v & 0xffffff;
            /* 24-bit threshold: complete it from the current value. */
            {
                uint32_t now = ops->syncpt_read(ch->opaque, ch->wait_id);
                int32_t diff = (int32_t)((ch->wait_thresh - now) << 8) >> 8;
                ch->wait_thresh = now + diff;
            }
            break;
        case UCLASS_LOAD_PAYLOAD:
            ch->payload = v;
            return true;
        case UCLASS_WAIT_SYNCPT_32:
            ch->wait_id = v & 0x3ff;
            ch->wait_thresh = ch->payload;
            CHLOG(ch, "wait syncpt 0x%08x >= %u", v, ch->payload);
            break;
        default:
            CHLOG(ch, "host1x class write 0x%x = 0x%08x", reg, v);
            return true;
        }
        ch->waiting = (int32_t)(ops->syncpt_read(ch->opaque, ch->wait_id) - ch->wait_thresh) < 0;
        return !ch->waiting;
    }
    if (reg == THI_METHOD0) {
        ch->method = v;
    } else if (reg == THI_METHOD1) {
        if (ch->class_id == CLASS_VIC) {
            t239_vic_method(&ch->vic, ch->as, ch->method << 2, v);
        } else if (ch->class_id == CLASS_NVENC) {
            t239_nvenc_method(&ch->nvenc, ch->as, ch->method << 2, v);
        } else if (ch->class_id == CLASS_NVDEC) {
            t239_nvdec_method(&ch->nvdec, ch->as, ch->method << 2, v);
        } else {
            CHLOG(ch, "class 0x%x method 0x%x = 0x%08x", ch->class_id, ch->method << 2, v);
        }
    } else {
        CHLOG(ch, "class 0x%x write 0x%x = 0x%08x", ch->class_id, reg, v);
    }
    return true;
}

void t239_host1x_channel_run(T239Host1xChannel *ch, uint64_t put)
{
    unsigned ops = 0;

    if (ch->running) {
        return;     /* A syncpoint increment from inside this job. */
    }
    if (ch->waiting) {
        if ((int32_t)(ch->ops->syncpt_read(ch->opaque, ch->wait_id) - ch->wait_thresh) < 0) {
            return;
        }
        ch->waiting = false;
    }
    ch->running = true;
    while (ops++ < MAX_OPS_PER_KICK) {
        uint32_t w, lo, hi;

        /* Data words of the opcode in progress. */
        if (ch->data_words) {
            if (!fetch(ch, put, &w)) {
                break;
            }
            if (ch->data_mask) {
                unsigned bit = ctz32(ch->data_mask);

                ch->data_mask &= ch->data_mask - 1;
                w = class_write(ch, ch->data_reg + bit, w);
            } else {
                uint32_t reg = ch->data_reg;

                ch->data_reg += ch->data_incr;
                w = class_write(ch, reg, w);
            }
            ch->data_words--;
            if (!w) {
                break;
            }
            continue;
        }
        if (!fetch(ch, put, &w)) {
            break;
        }
        CHLOG(ch, "op 0x%08x%s", w, ch->gather_words ? " (gather)" : "");
        ch->data_reg = (w >> 16) & 0xfff;
        ch->data_mask = 0;
        ch->data_incr = 0;
        switch (w >> 28) {
        case 0x0: /* SETCLASS, with an optional mask of writes */
            ch->class_id = (w >> 6) & 0x3ff;
            ch->data_mask = w & 0x3f;
            ch->data_words = ctpop32(ch->data_mask);
            break;
        case 0x1: /* INCR */
            ch->data_incr = 1;
            ch->data_words = w & 0xffff;
            break;
        case 0x2: /* NONINCR */
            ch->data_words = w & 0xffff;
            break;
        case 0x3: /* MASK */
            ch->data_mask = w & 0xffff;
            ch->data_words = ctpop32(ch->data_mask);
            break;
        case 0x4: /* IMM */
            if (!class_write(ch, ch->data_reg, w & 0xffff)) {
                goto out;
            }
            break;
        case 0x5: /* RESTART */
            ch->get = (uint64_t)(w & 0x0fffffff) << 4;
            break;
        case 0x6: /* GATHER; T239 clients put the words' opcodes in the gather */
        case 0xc: /* GATHER_W: 64-bit address */
            if (!fetch(ch, put, &lo) || ((w >> 28) == 0xc && !fetch(ch, put, &hi))) {
                goto out;
            }
            if (w & (1u << 15)) {
                CHLOG(ch, "gather with inserted opcode 0x%08x", w);
            }
            ch->gather = (w >> 28) == 0xc ? (uint64_t)hi << 32 | lo : lo;
            ch->gather_words = w & 0x3fff;
            break;
        case 0x7: /* SETSTRMID */
        case 0x8: /* SETAPPID */
            break;
        case 0x9: /* SETPYLD */
            ch->payload = w & 0xffff;
            break;
        case 0xa: /* INCR_W */
            ch->data_incr = 1;
            /* fall through */
        case 0xb: /* NONINCR_W */
            ch->data_reg = w & 0x3fffff;
            ch->data_words = ch->payload;
            break;
        case 0xd: /* RESTART_W */
            if (!fetch(ch, put, &lo) || !fetch(ch, put, &hi)) {
                goto out;
            }
            ch->get = (uint64_t)hi << 32 | lo;
            break;
        case 0xe: /* EXTEND: acquire/release an MLOCK; jobs never overlap here */
            break;
        default:
            CHLOG(ch, "unknown opcode 0x%08x", w);
            break;
        }
    }
out:
    ch->running = false;
}

const VMStateDescription vmstate_t239_host1x_channel = {
    .name = "t239-host1x-channel",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(get, T239Host1xChannel),
        VMSTATE_UINT64(gather, T239Host1xChannel),
        VMSTATE_UINT32(gather_words, T239Host1xChannel),
        VMSTATE_UINT32(class_id, T239Host1xChannel),
        VMSTATE_UINT32(method, T239Host1xChannel),
        VMSTATE_UINT32(payload, T239Host1xChannel),
        VMSTATE_UINT32(data_reg, T239Host1xChannel),
        VMSTATE_UINT32(data_mask, T239Host1xChannel),
        VMSTATE_UINT32(data_incr, T239Host1xChannel),
        VMSTATE_UINT32(data_words, T239Host1xChannel),
        VMSTATE_UINT32(wait_id, T239Host1xChannel),
        VMSTATE_UINT32(wait_thresh, T239Host1xChannel),
        VMSTATE_BOOL(waiting, T239Host1xChannel),
        VMSTATE_UINT32_ARRAY(vic.regs, T239Host1xChannel, T239_VIC_NUM_METHODS),
        VMSTATE_END_OF_LIST()
    },
};
