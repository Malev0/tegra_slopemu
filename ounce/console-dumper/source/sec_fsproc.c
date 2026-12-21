// SPDX-License-Identifier: ISC
// Section 2: the FS process image through kaiHEN's READ-ONLY ro:dmnt commands
// (QueryFsMemory, ProcessReadCode, ReadFsHeap), plus the running application's
// memory map (map only, no contents). Method follows fsdump (../fsdump).
//
// No documentation exists for the Switch 2 FS image: this is item 2 "(c)".
#include <sys/stat.h>
#include <kaihen.h>
#include <kaihen/patch.h>
#include "dump.h"

#define FS_PROGRAM_ID   0x0400000000000000ULL
#define CHUNK           0x100000
#define MAX_REGIONS     4096
#define REGION_CAP      (96ull << 20)     // per region
#define TOTAL_CAP       (640ull << 20)    // whole dump
#define SD_SLACK        (32ull << 20)

static MemoryInfo g_regions[MAX_REGIONS];
alignas(0x1000) static u8 g_buf[CHUNK];

static const char* tname(u32 t) {
    switch (t & 0xff) {
    case MemType_Unmapped: return "Unmapped";
    case MemType_Io: return "Io";
    case MemType_Normal: return "Normal";
    case MemType_CodeStatic: return "CodeStatic";
    case MemType_CodeMutable: return "CodeMutable";
    case MemType_Heap: return "Heap";
    case MemType_SharedMem: return "SharedMem";
    case MemType_WeirdMappedMem: return "Alias";
    case MemType_ModuleCodeStatic: return "ModuleCodeStatic";
    case MemType_ModuleCodeMutable: return "ModuleCodeMutable";
    case MemType_IpcBuffer0: return "IpcBuffer0";
    case MemType_MappedMemory: return "MappedMemory";
    case MemType_ThreadLocal: return "ThreadLocal";
    case MemType_TransferMemIsolated: return "TransferMemIsolated";
    case MemType_TransferMem: return "TransferMem";
    case MemType_ProcessMem: return "ProcessMem";
    case MemType_Reserved: return "Reserved";
    case MemType_IpcBuffer1: return "IpcBuffer1";
    case MemType_IpcBuffer3: return "IpcBuffer3";
    case MemType_KernelStack: return "KernelStack";
    case MemType_CodeReadOnly: return "CodeReadOnly";
    case MemType_CodeWritable: return "CodeWritable";
    case MemType_Coverage: return "Coverage";
    case MemType_Insecure: return "Insecure";
    case MemType_ShadowStack: return "ShadowStack";
    default: return "Unknown";
    }
}

static void perm_s(u32 p, char o[4]) {
    o[0] = (p & Perm_R) ? 'r' : '-';
    o[1] = (p & Perm_W) ? 'w' : '-';
    o[2] = (p & Perm_X) ? 'x' : '-';
    o[3] = 0;
}

static void write_map(const char* file, const MemoryInfo* m, u32 n) {
    FILE* f = open_run_file(file, "w");
    if (!f) return;
    fprintf(f, "# address          size             type                perm attr ipc dev\n");
    for (u32 i = 0; i < n; i++) {
        char p[4];
        perm_s(m[i].perm, p);
        fprintf(f, "0x%016lx 0x%014lx %-19s %s  0x%02x %3u %3u\n", m[i].addr, m[i].size, tname(m[i].type), p,
                m[i].attr, m[i].ipc_refcount, m[i].device_refcount);
    }
    fclose(f);
}

static Service s_ro, s_hen, s_dmnt;
static bool h_ro, h_hen, h_dmnt;
static Handle s_fs = INVALID_HANDLE;
static Handle s_app = INVALID_HANDLE;

static void cleanup(void) {
    if (s_fs != INVALID_HANDLE) { svcCloseHandle(s_fs); s_fs = INVALID_HANDLE; }
    if (s_app != INVALID_HANDLE) { svcCloseHandle(s_app); s_app = INVALID_HANDLE; }
    if (h_dmnt) { serviceClose(&s_dmnt); h_dmnt = false; }
    if (h_hen) { serviceClose(&s_hen); h_hen = false; }
}

static Result read_chunk(bool code, u64 addr, size_t size) {
    const u32 cmd = code ? OuncehenRoProcessReadCodeCommand : OuncehenRoReadFsHeapCommand;
    if (!gate("ro:dmnt", cmd)) return raw_err_refused();
    return code ? ouncehenReadFsCode(&s_dmnt, s_fs, addr, g_buf, size)
                : ouncehenReadFsHeap(&s_dmnt, s_fs, addr, g_buf, size);
}

static Result query_fs(u64 addr, MemoryInfo* mi) {
    if (!gate("ro:dmnt", OuncehenRoQueryFsMemoryCommand)) return raw_err_refused();
    return ouncehenQueryFsMemory(&s_dmnt, s_fs, addr, mi);
}

static bool readable_type(u32 t) {
    switch (t & 0xff) {
    case MemType_Unmapped: case MemType_Io: case MemType_Reserved: case MemType_KernelStack:
    case MemType_ShadowStack: case MemType_Coverage:
        return false;
    default:
        return true;
    }
}

static void dump_region(FILE* man, const MemoryInfo* pl, u64* total) {
    char p[4];
    perm_s(pl->perm, p);
    char name[96];
    snprintf(name, sizeof(name), "fs/%016lx_%s_%s.bin", pl->addr, tname(pl->type), p);

    bool code = ((pl->type & 0xff) == MemType_CodeStatic || (pl->type & 0xff) == MemType_CodeMutable);
    // Probe the first chunk: with the preferred reader, then the other one.
    const size_t first = pl->size < CHUNK ? pl->size : CHUNK;
    Result rc = read_chunk(code, pl->addr, first);
    Result rc2 = 0;
    if (R_FAILED(rc)) {
        rc2 = read_chunk(!code, pl->addr, first);
        if (R_SUCCEEDED(rc2)) { code = !code; rc = 0; }
    }
    if (R_FAILED(rc)) {
        flog("region 0x%lx+0x%lx %s %s: unreadable (code-reader %s / heap-reader %s)\n", pl->addr, pl->size,
             tname(pl->type), p, result_str(code ? rc : rc2), result_str(code ? rc2 : rc));
        fprintf(man, "0x%016lx\t0x%lx\t%s\t%s\tunreadable\t-\t-\t0\n", pl->addr, pl->size, tname(pl->type), p);
        fflush(man);
        count_skip();
        return;
    }
    FILE* f = open_run_file(name, "wb");
    if (!f) { flog("cannot create %s\n", name); count_fail(); return; }
    Sha256Context sha;
    sha256ContextCreate(&sha);
    u32 failed = 0;
    u64 size = pl->size > REGION_CAP ? REGION_CAP : pl->size;
    bool werr = false;
    for (u64 off = 0; off < size; off += CHUNK) {
        const size_t n = (size - off < CHUNK) ? size - off : CHUNK;
        g.step_address = pl->addr + off;
        Result r = (off == 0) ? 0 : read_chunk(code, pl->addr + off, n);
        if (off != 0 && R_FAILED(r)) r = read_chunk(code, pl->addr + off, n);
        if (R_FAILED(r)) {
            memset(g_buf, 0, n);
            failed++;
            flog("  read 0x%lx+0x%lx failed %s (zero-filled)\n", pl->addr + off, n, result_str(r));
        }
        if (fwrite(g_buf, 1, n, f) != n) { werr = true; break; }
        sha256ContextUpdate(&sha, g_buf, n);
        *total += n;
        beat();
        if (!appletMainLoop()) break;
    }
    fclose(f);
    u8 h[SHA256_HASH_SIZE];
    sha256ContextGetHash(&sha, h);
    char hx[SHA256_HASH_SIZE * 2 + 1];
    hex_to(hx, h, sizeof(h));
    const char* st = werr ? "write_error" : failed ? "partial" : (size < pl->size ? "capped" : "ok");
    fprintf(man, "0x%016lx\t0x%lx\t%s\t%s\t%s\t%s\t%s\t%u\treader=%s\n", pl->addr, pl->size, tname(pl->type), p, st,
            hx, name, failed, code ? "code" : "heap");
    fflush(man);
    dlog("  %s %s\n", name, st);
    if (werr || failed) count_fail(); else count_ok();
}

static void app_map(void) {
    set_step("application map: pm:dmnt GetApplicationProcessId");
    Service pmd;
    if (R_FAILED(smGetService(&pmd, "pm:dmnt"))) { flog("pm:dmnt unavailable: no application map\n"); count_skip(); return; }
    u64 pid = 0;
    Result rc = gate("pm:dmnt", 4) ? serviceDispatchOut(&pmd, 4, pid) : raw_err_refused();
    q_capture("pm:dmnt", 4, "GetApplicationProcessId", NULL, 0, rc, NULL, 0);
    serviceClose(&pmd);
    if (R_FAILED(rc)) { dlog("no running application (%s)\n", result_str(rc)); count_skip(); return; }
    g.app_pid = pid;

    Service dm;
    if (R_FAILED(kaihenOpenProcessMemoryService(&dm))) { flog("ro:dmnt unavailable\n"); count_fail(); return; }
    rc = gate("ro:dmnt", KaihenRoMemoryCommand_GetApplicationProcess) ? kaihenGetApplicationProcess(&dm, pid, &s_app)
                                                                     : raw_err_refused();
    q_capture("ro:dmnt", KaihenRoMemoryCommand_GetApplicationProcess, "GetApplicationProcess", &pid, 8, rc, NULL, 0);
    if (R_FAILED(rc)) {
        dlog("application process handle: %s (the game needs an ldr:ro session / attach module)\n", result_str(rc));
        serviceClose(&dm);
        count_fail();
        return;
    }
    static MemoryInfo am[MAX_REGIONS];
    u32 n = 0;
    u64 a = 0;
    while (n < MAX_REGIONS) {
        if (!gate("ro:dmnt", KaihenRoMemoryCommand_QueryApplicationMemory)) break;
        MemoryInfo mi = {0};
        rc = kaihenQueryApplicationMemory(&dm, s_app, a, &mi);
        if (R_FAILED(rc)) { flog("QueryApplicationMemory(0x%lx) %s\n", a, result_str(rc)); break; }
        am[n++] = mi;
        const u64 e = mi.addr + mi.size;
        if (!mi.size || e <= a) break;
        a = e;
    }
    write_map("02_app_map.txt", am, n);
    dlog("application map: %u regions (02_app_map.txt)\n", n);
    if (n) count_ok(); else count_fail();
    svcCloseHandle(s_app);
    s_app = INVALID_HANDLE;
    serviceClose(&dm);
}

void sec_fsproc(void) {
    Result rc;
    set_step("opening ldr:ro from hbloader");
    rc = kaihenGetRoSession(&s_ro);
    h_ro = R_SUCCEEDED(rc);
    if (!h_ro) { dlog("not started from kaiHEN's hbloader: %s\n", result_str(rc)); count_fail(); return; }

    set_step("HEN homebrew session");
    rc = gate("ro", KaihenRoCommand_GetHomebrewSession) ? kaihenOpenHomebrewSession(&s_ro, &s_hen) : raw_err_refused();
    q_capture("ro", KaihenRoCommand_GetHomebrewSession, "GetHomebrewSession", NULL, 0, rc, NULL, 0);
    if (R_FAILED(rc)) { dlog("GetHomebrewSession: %s\n", result_str(rc)); count_fail(); return; }
    h_hen = true;

    HenStatus hs = {0};
    rc = gate("hen", HenHomebrewCommand_GetStatus) ? henGetStatus(&s_hen, &hs) : raw_err_refused();
    q_capture("hen", HenHomebrewCommand_GetStatus, "GetStatus", NULL, 0, rc, NULL, 0);
    if (R_SUCCEEDED(rc)) flog("HEN pid %lu protocol %u startup 0x%x\n", hs.process_id, hs.protocol_version, hs.initialization_result);
    if (R_FAILED(rc) || hs.protocol_version < 14) { dlog("HEN protocol 14 needed\n"); count_fail(); cleanup(); return; }

    HenLayeredFsStatus lfs = {0};
    rc = gate("hen", HenHomebrewCommand_GetLayeredFsStatus) ? henGetLayeredFsStatus(&s_hen, &lfs) : raw_err_refused();
    q_capture("hen", HenHomebrewCommand_GetLayeredFsStatus, "GetLayeredFsStatus", NULL, 0, rc, NULL, 0);
    if (R_SUCCEEDED(rc) && lfs.phase != HenLayeredFsPhase_Disabled)
        dlog("NOTE: LayeredFS is on, FS code may contain kaiHEN patches ([layeredfs] enabled=0 for stock)\n");
    flog("layeredfs phase %u result 0x%x\n", R_SUCCEEDED(rc) ? lfs.phase : 99, lfs.result);

    set_step("FS process handle");
    rc = gate("hen", HenHomebrewCommand_GetFilesystemProcess) ? henGetFilesystemProcess(&s_hen, &s_fs) : raw_err_refused();
    q_capture("hen", HenHomebrewCommand_GetFilesystemProcess, "GetFilesystemProcess", NULL, 0, rc, NULL, 0);
    if (R_FAILED(rc)) { s_fs = INVALID_HANDLE; dlog("GetFilesystemProcess: %s\n", result_str(rc)); count_fail(); cleanup(); return; }
    u64 pid = 0, prog = 0;
    gate("svc", 0x24); gate("svc", 0x29);
    svcGetProcessId(&pid, s_fs);
    svcGetInfo(&prog, InfoType_ProgramId, s_fs, 0);
    flog("FS pid %lu program 0x%016lx\n", pid, prog);
    g.fs_pid = pid;
    g.fs_pid_known = 1;
    if (prog != FS_PROGRAM_ID) { dlog("handle is not FS (0x%016lx)\n", prog); count_fail(); cleanup(); return; }

    set_step("ro:dmnt");
    rc = kaihenOpenProcessMemoryService(&s_dmnt);
    if (R_FAILED(rc)) { dlog("ro:dmnt: %s\n", result_str(rc)); count_fail(); cleanup(); return; }
    h_dmnt = true;

    set_step("FS memory map");
    u32 n = 0;
    u64 a = 0;
    while (n < MAX_REGIONS) {
        MemoryInfo mi = {0};
        g.step_address = a;
        rc = query_fs(a, &mi);
        if (R_FAILED(rc)) { flog("QueryFsMemory(0x%lx) %s\n", a, result_str(rc)); break; }
        g_regions[n++] = mi;
        const u64 e = mi.addr + mi.size;
        if (!mi.size || e <= a) break;
        a = e;
    }
    write_map("02_fs_map.txt", g_regions, n);
    dlog("FS map: %u regions\n", n);
    if (!n) { count_fail(); cleanup(); return; }
    count_ok();

    u64 want = 0;
    for (u32 i = 0; i < n; i++)
        if (g_regions[i].attr == 0 && (g_regions[i].perm & Perm_R) && readable_type(g_regions[i].type))
            want += g_regions[i].size > REGION_CAP ? REGION_CAP : g_regions[i].size;
    if (want > TOTAL_CAP) want = TOTAL_CAP;
    s64 freesp = 0;
    FsFileSystem* sd = fsdevGetDeviceFileSystem("sdmc");
    if (sd && R_SUCCEEDED(fsFsGetFreeSpace(sd, "/", &freesp)) && (u64)freesp < want + SD_SLACK) {
        dlog("SD card too full: %ld MiB free, %lu MiB needed\n", freesp >> 20, (unsigned long)((want + SD_SLACK) >> 20));
        count_fail();
        cleanup();
        return;
    }
    make_run_subdir("fs");
    FILE* man = open_run_file("02_fs_manifest.tsv", "w");
    if (!man) { count_fail(); cleanup(); return; }
    fprintf(man, "#address\tsize\ttype\tperm\tstatus\tsha256\tfile\tfailed_chunks\textra\n");
    set_step("reading FS memory");
    u64 total = 0;
    for (u32 i = 0; i < n && total < TOTAL_CAP; i++) {
        const MemoryInfo* r = &g_regions[i];
        if (r->attr != 0 || !(r->perm & Perm_R) || !readable_type(r->type)) continue;
        MemoryInfo now = {0};
        if (R_FAILED(query_fs(r->addr, &now)) || now.addr != r->addr || now.size != r->size || now.type != r->type) {
            flog("region 0x%lx changed, skipped\n", r->addr);
            count_skip();
            continue;
        }
        dump_region(man, r, &total);
        if (!appletMainLoop()) break;
    }
    fclose(man);
    dlog("FS image: %lu KiB written\n", total >> 10);
    cleanup();

    app_map();
    cleanup();
}
