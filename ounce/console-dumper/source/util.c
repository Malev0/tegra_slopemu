// SPDX-License-Identifier: ISC
// Logging, output files and the instrumented IPC helper.
#include <errno.h>
#include <sys/stat.h>
#include "dump.h"

DumpState g;

const AllowEntry* allow_table(size_t* count);

void beat(void) { g.heartbeat = armGetSystemTick(); }

void dlog(const char* fmt, ...) {
    va_list a;
    va_start(a, fmt);
    vprintf(fmt, a);
    va_end(a);
    if (g.sec) {
        va_start(a, fmt);
        vfprintf(g.sec, fmt, a);
        va_end(a);
        fflush(g.sec);
    }
    beat();
    consoleUpdate(NULL);
}

void flog(const char* fmt, ...) {
    if (g.sec) {
        va_list a;
        va_start(a, fmt);
        vfprintf(g.sec, fmt, a);
        va_end(a);
        fflush(g.sec);
    }
    beat();
}

void set_step(const char* step) {
    g.step = step;
    flog("-> %s\n", step);
}

void hex_to(char* out, const u8* data, size_t size) {
    static const char d[] = "0123456789abcdef";
    for (size_t i = 0; i < size; i++) {
        out[i * 2] = d[data[i] >> 4];
        out[i * 2 + 1] = d[data[i] & 15];
    }
    out[size * 2] = 0;
}

void flog_hex(const char* tag, const void* data, size_t size) {
    if (!g.sec) return;
    fprintf(g.sec, "%s: ", tag);
    const u8* p = data;
    for (size_t i = 0; i < size; i++) fprintf(g.sec, "%02x", p[i]);
    fprintf(g.sec, "\n");
    fflush(g.sec);
}

const char* result_str(Result rc) {
    static char buf[4][32];
    static int n;
    char* b = buf[n++ & 3];
    snprintf(b, 32, "0x%x(%04u-%04u)", rc, R_MODULE(rc) + 2000, R_DESCRIPTION(rc));
    return b;
}

void count_ok(void)   { g.ok++; }
void count_fail(void) { g.fail++; }
void count_skip(void) { g.skip++; }

// ---------------------------------------------------------------------------
// Files. Only ever below OUT_ROOT.
// ---------------------------------------------------------------------------
bool make_run_dir(void) {
    mkdir(OUT_ROOT, 0777);
    for (int i = 1; i <= 999; i++) {
        char p[96];
        snprintf(p, sizeof(p), OUT_ROOT "/run-%03d", i);
        if (mkdir(p, 0777) == 0) {
            snprintf(g.run_dir, sizeof(g.run_dir), "%s", p);
            return true;
        }
        if (errno != EEXIST) return false;
    }
    return false;
}

bool make_run_subdir(const char* name) {
    char p[160];
    snprintf(p, sizeof(p), "%s/%s", g.run_dir, name);
    return mkdir(p, 0777) == 0 || errno == EEXIST;
}

FILE* open_run_file(const char* name, const char* mode) {
    if (!g.run_dir[0]) return NULL;
    char p[192];
    snprintf(p, sizeof(p), "%s/%s", g.run_dir, name);
    return fopen(p, mode);
}

bool open_section_file(const char* name) {
    close_section_file();
    g.sec = open_run_file(name, "w");
    return g.sec != NULL;
}

void close_section_file(void) {
    if (g.sec) { fclose(g.sec); g.sec = NULL; }
}

// ---------------------------------------------------------------------------
// IPC capture.
// ---------------------------------------------------------------------------
Result raw_err_refused(void) { return MAKERESULT(Module_Libnx, LibnxError_BadInput); }

static void capture_tls(QReply* r, Result rc) {
    memset(r, 0, sizeof(*r));
    if (R_MODULE(rc) == Module_Kernel && R_FAILED(rc)) return;
    const u32* tls = (const u32*)armGetTls();
    const u32 h0 = tls[0], h1 = tls[1];
    const u32 statics = (h0 >> 16) & 0xF;
    const u32 bufs = ((h0 >> 20) & 0xF) + ((h0 >> 24) & 0xF) + ((h0 >> 28) & 0xF);
    const u32 dw = h1 & 0x3FF;
    u32 off = 8;
    if (h1 >> 31) {
        const u32 w = tls[2];
        off += 4;
        if (w & 1) off += 8;
        off += (((w >> 1) & 0xF) + ((w >> 5) & 0xF)) * 4;
    }
    off += statics * 8 + bufs * 12;
    const u32 data_start = off;
    u32 end = data_start + dw * 4 + 16;   // + alignment slack
    if (end > 0x100) end = 0x100;
    r->raw_len = end;
    memcpy(r->raw, tls, end);
    // Find the CMIF out header ("SFCO") on a word boundary.
    for (u32 o = 8; o + 16 <= end; o += 4) {
        if (tls[o / 4] == 0x4F434653u) {
            r->have_reply = true;
            r->cmif_result = tls[o / 4 + 2];
            u32 pend = data_start + dw * 4;
            if (pend > 0x100) pend = 0x100;
            r->payload_len = (pend > o + 16) ? pend - (o + 16) : 0;
            if (r->payload_len > sizeof(r->payload)) r->payload_len = sizeof(r->payload);
            memcpy(r->payload, (const u8*)tls + o + 16, r->payload_len);
            break;
        }
    }
}

static void log_call(const char* svc, u32 cmd, const char* label, const void* in, u32 in_size,
                     Result rc, const QReply* r, u32 flags) {
    if (!g.sec) return;
    fprintf(g.sec, "CALL %s cmd=%u %s\n", svc, cmd, label);
    if (flags & Q_MASK_REPLY) {
        fprintf(g.sec, "  in=MASKED rc=%s reply=MASKED\n", result_str(rc));
    } else {
        fprintf(g.sec, "  in=");
        if (!in_size) fprintf(g.sec, "-");
        for (u32 i = 0; i < in_size; i++) fprintf(g.sec, "%02x", ((const u8*)in)[i]);
        fprintf(g.sec, " rc=%s", result_str(rc));
        if (r->have_reply) {
            fprintf(g.sec, " cmif_rc=%s\n  payload=", result_str(r->cmif_result));
            for (u32 i = 0; i < r->payload_len; i++) fprintf(g.sec, "%02x", r->payload[i]);
            fprintf(g.sec, "\n  reply_raw=");
            for (u32 i = 0; i < r->raw_len; i++) fprintf(g.sec, "%02x", r->raw[i]);
        } else {
            fprintf(g.sec, " (no CMIF reply)");
        }
        fprintf(g.sec, "\n");
    }
    fflush(g.sec);
}

Result q_call(const char* svc, Service* s, u32 cmd, const char* label, const void* in, u32 in_size,
              SfDispatchParams params, QReply* rep, u32 flags) {
    QReply local;
    if (!rep) rep = &local;
    memset(rep, 0, sizeof(*rep));
    if (!gate(svc, cmd)) return raw_err_refused();
    beat();
    // out_data_size = 0: the reply bytes are decoded from the TLS capture
    // instead, so an unexpected reply size cannot be misread by libnx.
    Result rc = serviceDispatchImpl(s, cmd, in, in_size, NULL, 0, params);
    capture_tls(rep, rc);
    log_call(svc, cmd, label, in, in_size, rc, rep, flags);
    beat();
    return rc;
}

void q_capture(const char* svc, u32 cmd, const char* label, const void* in, u32 in_size,
               Result rc, QReply* rep, u32 flags) {
    QReply local;
    if (!rep) rep = &local;
    capture_tls(rep, rc);
    log_call(svc, cmd, label, in, in_size, rc, rep, flags);
    beat();
}
