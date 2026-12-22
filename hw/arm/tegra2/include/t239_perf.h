/*
 * T239_PERF=<file>: once a second, note where the display path spends host time.
 * T239_PERF_EVENTS=<file>: note when each of them (but GL jobs) began and ended.
 *
 * This work is licensed under the GNU GPL license version 2 or later.
 */

#ifndef T239_PERF_H
#define T239_PERF_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum T239PerfSlot {
    T239_PERF_SUBMIT,       /* GPU work of the channels */
    T239_PERF_READBACK,     /* Render targets from the host GPU to memory */
    T239_PERF_GL,           /* Host GL thread */
    T239_PERF_DISPATCH,     /* Compute grids */
    T239_PERF_VIC,
    T239_PERF_FETCH,        /* Scanout surfaces from memory */
    T239_PERF_COMPOSE,
    T239_PERF_PRESENT,      /* Count of window updates */
    T239_PERF_CHANGED,      /* Count of pictures that differ from the last one */
    T239_PERF_SHOW,         /* Copy a picture to the console, with the BQL */
    T239_PERF_VBLANK,
    T239_PERF_SHADER_HIT,     /* Translations read from the disk cache */
    T239_PERF_SHADER_MISS,    /* Translations made */
    T239_PERF_PROGRAM_BINARY, /* Host programs from cached binaries */
    T239_PERF_PROGRAM_LINK,   /* Host programs compiled */
    T239_PERF_PROGRAM_REJECT, /* Cached binaries the driver refused */
    T239_PERF_SLOTS,
} T239PerfSlot;

/* 0 when profiling is off. */
int64_t t239_perf_begin(void);
void t239_perf_end(T239PerfSlot slot, int64_t begin);

#ifdef __cplusplus
}
#endif

#endif
