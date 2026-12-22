/*
 * T239_PERF=<file>: once a second, note where the display path spends host time.
 *
 * This work is licensed under the GNU GPL license version 2 or later.
 */

#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/timer.h"
#include "t239_perf.h"

static const char *const slot_names[T239_PERF_SLOTS] = {
    "submit", "readback", "gl", "dispatch", "vic", "fetch", "compose", "present",
    "changed", "show", "vblank", "shader-hit", "shader-miss", "program-binary",
    "program-link", "program-reject",
};

static int64_t slot_ns[T239_PERF_SLOTS];
static int64_t slot_count[T239_PERF_SLOTS];
static int64_t last_report;
static FILE *output;
static FILE *events;

int64_t t239_perf_begin(void)
{
    static gsize once;

    if (g_once_init_enter(&once)) {
        const char *path = getenv("T239_PERF");

        output = path && *path ? fopen(path, "w") : NULL;
        path = getenv("T239_PERF_EVENTS");
        events = path && *path ? fopen(path, "w") : NULL;
        g_once_init_leave(&once, 1);
    }
    return output || events ? qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : 0;
}

void t239_perf_end(T239PerfSlot slot, int64_t begin)
{
    int64_t now, last;
    g_autoptr(GString) line = NULL;

    if (!begin) {
        return;
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    if (events && slot != T239_PERF_GL) {
        fprintf(events, "%s %" PRId64 " %" PRId64 "\n", slot_names[slot], begin / 1000,
                now / 1000);
    }
    if (!output) {
        return;
    }
    qatomic_add(&slot_ns[slot], now - begin);
    qatomic_inc(&slot_count[slot]);
    last = qatomic_read(&last_report);
    if (now - last < NANOSECONDS_PER_SECOND ||
        qatomic_cmpxchg(&last_report, last, now) != last) {
        return;
    }
    line = g_string_new(NULL);
    for (unsigned i = 0; i < T239_PERF_SLOTS; i++) {
        int64_t count = qatomic_xchg(&slot_count[i], 0);
        int64_t ns = qatomic_xchg(&slot_ns[i], 0);

        if (count) {
            g_string_append_printf(line, "%s %" PRId64 "x %.0f ms, ", slot_names[i],
                                   count, ns / 1e6);
        }
    }
    fprintf(output, "%sin %.2f s\n", line->str, (now - last) / 1e9);
    fflush(output);
}
