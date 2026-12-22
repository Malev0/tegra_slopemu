/*
 * T239 NVDEC (video decoder) job completion
 *
 * gsv1 decodes the movies of games and applets with this engine (host1x class
 * 0xf0). Pictures are not decoded yet: each job is reported as done without
 * errors and the picture's memory stays as it is, so a movie shows no picture
 * but its caller goes on.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "sysemu/dma.h"
#include "t239_nvdec.h"

/*
 * Methods (byte offsets); buffer addresses are in units of 256 bytes. Named as in
 * NVIDIA's public class headers; not checked yet against what gsv1 sends.
 */
#define NVDEC_EXECUTE           0x300
#define NVDEC_SET_STATUS        0x424

/* Macroblocks decoded, macroblocks in error, cycles, error status. */
#define STATUS_SIZE             0x10

#define LOGGED_JOBS             2

static void nvdec_execute(T239NvdecState *s, AddressSpace *as)
{
    uint64_t status = (uint64_t)s->regs[NVDEC_SET_STATUS / 4] << 8;
    const uint8_t words[STATUS_SIZE] = { 0 };
    static unsigned jobs;

    if (jobs < LOGGED_JOBS) {
        jobs++;
        qemu_log_mask(LOG_UNIMP, "t239-nvdec: pictures are not decoded; job %u:\n", jobs);
        for (int i = 0; i < T239_NVDEC_NUM_METHODS; i++) {
            if (s->regs[i]) {
                qemu_log_mask(LOG_UNIMP, "t239-nvdec:   method 0x%03x = 0x%08x\n",
                              i * 4, s->regs[i]);
            }
        }
    }
    if (status && dma_memory_write(as, status, words, sizeof(words),
                                   MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR, "t239-nvdec: status 0x%" PRIx64 " is not mapped\n",
                      status);
    }
}

void t239_nvdec_method(T239NvdecState *s, AddressSpace *as, uint32_t method, uint32_t v)
{
    if (method / 4 >= T239_NVDEC_NUM_METHODS) {
        return;
    }
    s->regs[method / 4] = v;
    if (method == NVDEC_EXECUTE) {
        nvdec_execute(s, as);
    }
}
