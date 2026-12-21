// SPDX-License-Identifier: ISC
//
// ounce-dumper: shared declarations.
//
// SAFETY MODEL (read README.md): the program is read-only towards the
// console. Every IPC command and SVC it issues is listed in allow.c with the
// reason it is a getter; q_call() / gate() refuse anything else.
#pragma once

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <switch.h>

#define DUMPER_VERSION "1.1.0"
#define OUT_ROOT       "sdmc:/ouncedump"   // The ONLY place this program creates files.

// ---------------------------------------------------------------------------
// Global state (everything that must survive a longjmp lives in globals).
// ---------------------------------------------------------------------------
typedef struct {
    char     run_dir[96];       // sdmc:/ouncedump/run-NNN
    FILE*    sec;               // current section's text file
    const char* sec_name;
    const char* step;           // what we are doing, for crash/hang reports
    u64      step_address;
    volatile u64 heartbeat;     // armGetSystemTick() of the last progress
    u32      ok, fail, skip;    // counters of the current section
    u32      blocked;           // allow-list refusals (should stay 0)
    u32      fs_pid_known;
    u64      fs_pid;
    u64      app_pid;
} DumpState;
extern DumpState g;

extern PadState g_pad;

// ---------------------------------------------------------------------------
// Output.
// ---------------------------------------------------------------------------
void dlog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));   // console + file
void flog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));   // file only
void set_step(const char* step);
void beat(void);
void hex_to(char* out, const u8* data, size_t size);                      // out needs 2*size+1
void flog_hex(const char* tag, const void* data, size_t size);            // "tag: <hex>" (file only)
bool open_section_file(const char* name);
void close_section_file(void);
FILE* open_run_file(const char* name, const char* mode);
bool make_run_dir(void);
bool make_run_subdir(const char* name);
void count_ok(void);
void count_fail(void);
void count_skip(void);
const char* result_str(Result rc);

// ---------------------------------------------------------------------------
// Allow-list and instrumented IPC.
// ---------------------------------------------------------------------------
typedef struct {
    const char* svc;    // service / interface name
    u32         cmd;    // command id (or SVC number for svc "svc")
    const char* name;
    const char* why;    // why it is a getter
} AllowEntry;

// True when (svc, cmd) is on the allow-list. Logs and counts a refusal otherwise.
bool gate(const char* svc, u32 cmd);

#define Q_MASK_REPLY 1   // do not log request/reply bytes (secret-adjacent values)

typedef struct {
    bool  have_reply;       // a CMIF reply was found in the TLS buffer
    u32   cmif_result;      // result field of the CMIF out header
    u32   payload_len;      // bytes of raw data after the out header
    u8    payload[0x100];
    u32   raw_len;          // bytes of the HIPC reply captured
    u8    raw[0x100];
} QReply;

// Issues one command through libnx's serviceDispatchImpl after the allow-list
// check, logs request bytes, result and the raw reply bytes (hex), and fills
// *rep (optional). Returns the libnx result (or a Libnx BadInput if refused).
Result q_call(const char* svc, Service* s, u32 cmd, const char* label,
              const void* in, u32 in_size, SfDispatchParams params,
              QReply* rep, u32 flags);

// Same capture/log for a call made through an inline libkaihen wrapper (the
// caller gates first). Call right after the wrapper returned.
void q_capture(const char* svc, u32 cmd, const char* label, const void* in, u32 in_size,
               Result rc, QReply* rep, u32 flags);

Result raw_err_refused(void);

// ---------------------------------------------------------------------------
// Sections.
// ---------------------------------------------------------------------------
typedef struct {
    const char* id;       // "svc"
    const char* title;
    const char* file;     // output file
    void (*run)(void);
    u32  timeout_s;       // watchdog limit without progress
} Section;

void sec_svc(void);
void sec_fsproc(void);
void sec_spl(void);
void sec_fsp(void);
void sec_sm(void);
void sec_pm(void);
void sec_clkrst(void);
void sec_ncm(void);
void sec_misc(void);
