/*
 * T239 NVENC (video encoder) job completion
 *
 * gsv4 encodes the last seconds of play for capsrv2 with this engine (host1x
 * class 0x21). Pictures are not encoded: each job is reported as done with a
 * placeholder bitstream, so that whoever waits for the recorder gets to go on.
 * Without a status the encoder service hands out an empty picture and capsrv2
 * never sends the next one, nor finishes stopping the recording; am waits for
 * that before it opens HOME or the Controllers screen over a game.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "sysemu/dma.h"
#include "t239_nvenc.h"

/* Methods (byte offsets); buffer addresses are in units of 256 bytes. */
#define NVENC_EXECUTE           0x300
#define NVENC_SET_OUT_STATUS    0x718
#define NVENC_SET_OUT_BITSTREAM 0x71c

/* Picture status words, as gsv4 reads them. */
#define STATUS_SIZE             0x80
#define STATUS_ERROR            0x04    /* 0: none */
#define STATUS_BITS             0x08    /* length of the bitstream */

/* H.264 access unit delimiter, then filler data. */
static const uint8_t placeholder[] = {
    0x00, 0x00, 0x00, 0x01, 0x09, 0xf0,
    0x00, 0x00, 0x00, 0x01, 0x0c, 0xff, 0xff, 0xff, 0xff, 0x80,
};

static void nvenc_execute(T239NvencState *s, AddressSpace *as)
{
    uint64_t status = (uint64_t)s->regs[NVENC_SET_OUT_STATUS / 4] << 8;
    uint64_t bitstream = (uint64_t)s->regs[NVENC_SET_OUT_BITSTREAM / 4] << 8;
    uint8_t words[STATUS_SIZE] = { 0 };
    static bool logged;

    stl_le_p(words + STATUS_BITS, sizeof(placeholder) * 8);
    if (dma_memory_write(as, bitstream, placeholder, sizeof(placeholder),
                         MEMTXATTRS_UNSPECIFIED) != MEMTX_OK ||
        dma_memory_write(as, status, words, sizeof(words),
                         MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR, "t239-nvenc: status 0x%" PRIx64 " or bitstream 0x%"
                      PRIx64 " is not mapped\n", status, bitstream);
        return;
    }
    if (!logged) {
        logged = true;
        qemu_log_mask(LOG_UNIMP, "t239-nvenc: pictures are not encoded\n");
    }
}

void t239_nvenc_method(T239NvencState *s, AddressSpace *as, uint32_t method, uint32_t v)
{
    if (method / 4 >= T239_NVENC_NUM_METHODS) {
        return;
    }
    s->regs[method / 4] = v;
    if (method == NVENC_EXECUTE) {
        nvenc_execute(s, as);
    }
}
