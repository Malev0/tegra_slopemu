// SPDX-License-Identifier: ISC
//
// ounce-dumper: a READ-ONLY ground-truth collector for kaiHEN consoles.
// See README.md for the safety model, the allow-list and how to run it.
#include <setjmp.h>
#include <stdlib.h>
#include "dump.h"

PadState g_pad;

alignas(16) u8 __nx_exception_stack[0x4000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);

static jmp_buf g_recover;
static volatile bool g_armed;
static volatile bool g_crashed;
static ThreadExceptionDump g_crash;

void __libnx_exception_handler(ThreadExceptionDump* ctx) {
    if (!g_armed || g_crashed) return;
    g_armed = false;
    g_crashed = true;
    memcpy(&g_crash, ctx, sizeof(g_crash));
    longjmp(g_recover, 1);
}

static const Section kSections[] = {
    {"svc",    "svcGetInfo, own memory map",  "01_svc.txt",       sec_svc,    120},
    {"fsproc", "FS process image + application map",       "02_fsproc.txt",    sec_fsproc, 300},
    {"spl",    "spl: config items",                         "03_spl.txt",       sec_spl,    60},
    {"fsp",    "fsp-srv getters, BIS sizes, GPT",           "04_fsp.txt",       sec_fsp,    60},
    {"sm",     "service existence probes (runs last)",      "05_sm.txt",        sec_sm,     240},
    {"pm",     "pm:info / pm:dmnt, resource limits",        "06_pm.txt",        sec_pm,     60},
    {"clkrst", "clkrst getters per device code",            "07_clkrst.txt",    sec_clkrst, 120},
    {"ncm",    "ncm / lr system titles and paths",          "08_ncm_lr.txt",    sec_ncm,    120},
    {"misc",   "guessed getters, firmware version",         "09_misc.txt",      sec_misc,   60},
};
#define NSEC ((int)(sizeof(kSections) / sizeof(kSections[0])))
// Run order: sm last, so a service lookup that blocks cannot stop the others.
static const int kOrder[NSEC] = {0, 1, 2, 3, 5, 6, 7, 8, 4};

typedef enum { St_NotRun, St_Ok, St_Partial, St_Failed, St_Crashed, St_Hung, St_Running } Status;
static const char* const kStatusName[] = {"not run", "OK", "PARTIAL", "FAILED", "CRASHED", "HUNG", "STARTED"};
static struct { Status st; u32 ok, fail, skip, blocked; } g_res[NSEC];
static bool g_sel[NSEC];

static volatile int g_running = -1;      // index of the running section, -1 none
static volatile bool g_wd_quit;
static Handle g_main_thread;

static void write_summary(void) {
    FILE* f = open_run_file("summary.txt", "w");
    if (!f) return;
    fprintf(f, "ounce-dumper %s\nrun %s\n\n", DUMPER_VERSION, g.run_dir);
    u32 hos = hosversionGet();
    fprintf(f, "hos_version %u.%u.%u\n\n", HOSVER_MAJOR(hos), HOSVER_MINOR(hos), HOSVER_MICRO(hos));
    for (int i = 0; i < NSEC; i++) {
        fprintf(f, "%-7s %-8s ok=%u fail=%u skipped=%u blocked=%u  %s  (%s)\n", kSections[i].id,
                kStatusName[g_res[i].st], g_res[i].ok, g_res[i].fail, g_res[i].skip, g_res[i].blocked,
                kSections[i].file, kSections[i].title);
    }
    fprintf(f, "\n'blocked' counts commands refused by the allow-list; it must be 0.\n");
    fclose(f);
}

static void watchdog(void* arg) {
    (void)arg;
    const u64 freq = armGetSystemTickFreq();
    while (!g_wd_quit) {
        svcSleepThread(500000000ull);
        int s = g_running;
        if (s < 0) continue;
        const u64 limit = (u64)kSections[s].timeout_s * freq;
        if (armGetSystemTick() - g.heartbeat <= limit) continue;

        // No progress for timeout_s: record, try to cancel the wait, then give up.
        FILE* f = open_run_file("hang.txt", "a");
        if (f) {
            fprintf(f, "section %s: no progress for %u s; step '%s' address 0x%016lx\n", kSections[s].id,
                    kSections[s].timeout_s, g.step ? g.step : "-", g.step_address);
            fclose(f);
        }
        g_res[s].st = St_Hung;
        g_res[s].ok = g.ok; g_res[s].fail = g.fail; g_res[s].skip = g.skip; g_res[s].blocked = g.blocked;
        write_summary();
        svcCancelSynchronization(g_main_thread);
        svcSleepThread(5000000000ull);
        if (g_running == s && armGetSystemTick() - g.heartbeat > limit) {
            f = open_run_file("hang.txt", "a");
            if (f) { fprintf(f, "section %s still stuck after cancel: exiting the process\n", kSections[s].id); fclose(f); }
            svcExitProcess();
        }
        g.heartbeat = armGetSystemTick();
    }
}

static void run_section(int i) {
    const Section* sec = &kSections[i];
    memset(&g_res[i], 0, sizeof(g_res[i]));
    g.ok = g.fail = g.skip = g.blocked = 0;
    g.step = NULL;
    g.step_address = 0;
    printf("\n=== %s: %s ===\n", sec->id, sec->title);
    consoleUpdate(NULL);
    if (!open_section_file(sec->file)) {
        printf("cannot create %s\n", sec->file);
        g_res[i].st = St_Failed;
        return;
    }
    flog("# ounce-dumper %s section %s\n", DUMPER_VERSION, sec->id);
    beat();
    g_crashed = false;
    // If the program dies inside the section, summary.txt keeps "STARTED" for it.
    g_res[i].st = St_Running;
    write_summary();
    g_running = i;
    if (setjmp(g_recover) == 0) {
        g_armed = true;
        sec->run();
        g_armed = false;
        g_res[i].st = (g.fail == 0) ? St_Ok : (g.ok ? St_Partial : St_Failed);
        if (g_res[i].st == St_Ok && g.ok == 0) g_res[i].st = St_Failed;
    } else {
        g_res[i].st = St_Crashed;
        flog("CRASH during '%s' at 0x%016lx: pc 0x%016lx lr 0x%016lx far 0x%016lx esr 0x%x\n",
             g.step ? g.step : "-", g.step_address, g_crash.pc.x, g_crash.lr.x, g_crash.far.x, g_crash.esr);
        printf("*** crashed during '%s'; continuing\n", g.step ? g.step : "-");
    }
    g_running = -1;
    if (g_res[i].st != St_Hung) {
        g_res[i].ok = g.ok; g_res[i].fail = g.fail; g_res[i].skip = g.skip; g_res[i].blocked = g.blocked;
    }
    flog("# end: %s ok=%u fail=%u skipped=%u blocked=%u\n", kStatusName[g_res[i].st], g.ok, g.fail, g.skip, g.blocked);
    close_section_file();
    write_summary();
    printf("  -> %s (ok %u, fail %u, skipped %u, blocked %u)\n", kStatusName[g_res[i].st], g.ok, g.fail,
           g.skip, g.blocked);
    consoleUpdate(NULL);
}

static void run_selected(void) {
    if (!make_run_dir()) {
        printf("cannot create " OUT_ROOT "/run-NNN: is the SD card writable?\n");
        return;
    }
    printf("output: %s\n", g.run_dir);
    for (int i = 0; i < NSEC; i++) g_res[i].st = St_NotRun;
    write_summary();
    for (int k = 0; k < NSEC; k++) {
        const int i = kOrder[k];
        if (g_sel[i]) {
            if (!appletMainLoop()) break;
            run_section(i);
        }
    }
    write_summary();
    printf("\n==== SUMMARY (summary.txt) ====\n");
    for (int i = 0; i < NSEC; i++)
        printf("%-7s %-8s ok=%u fail=%u skip=%u blocked=%u\n", kSections[i].id, kStatusName[g_res[i].st],
               g_res[i].ok, g_res[i].fail, g_res[i].skip, g_res[i].blocked);
    printf("\nPull %s from the SD card, then run summarize.py.\n", g.run_dir);
    consoleUpdate(NULL);
}

static void choose_sections(void) {
    int cur = 0;
    bool dirty = true;
    while (appletMainLoop()) {
        padUpdate(&g_pad);
        const u64 d = padGetButtonsDown(&g_pad);
        if (d & HidNpadButton_B) return;
        if (d & HidNpadButton_Plus) { run_selected(); return; }
        if (d & HidNpadButton_Down) { cur = (cur + 1) % NSEC; dirty = true; }
        if (d & HidNpadButton_Up) { cur = (cur + NSEC - 1) % NSEC; dirty = true; }
        if (d & HidNpadButton_A) { g_sel[cur] = !g_sel[cur]; dirty = true; }
        if (dirty) {
            consoleClear();
            printf("Choose sections: Up/Down move, A toggle, + run, B back\n\n");
            for (int i = 0; i < NSEC; i++)
                printf("%c [%c] %-7s %s\n", i == cur ? '>' : ' ', g_sel[i] ? 'x' : ' ', kSections[i].id,
                       kSections[i].title);
            dirty = false;
        }
        consoleUpdate(NULL);
    }
}

static void print_menu(void) {
    consoleClear();
    printf("ounce-dumper " DUMPER_VERSION " - READ-ONLY ground-truth collector (kaiHEN)\n\n");
    printf("  A  run all sections\n  X  choose sections\n  +  quit\n\n");
    printf("Writes only below " OUT_ROOT "/. Nothing on the console is changed.\n");
    printf("Every command is on the allow-list in source/allow.c.\n\n");
}

int main(int argc, char* argv[]) {
    (void)argc; (void)argv;
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&g_pad);
    g_main_thread = threadGetSelf()->handle;
    for (int i = 0; i < NSEC; i++) g_sel[i] = true;

    Thread wd;
    bool have_wd = R_SUCCEEDED(threadCreate(&wd, watchdog, NULL, NULL, 0x4000, 0x2C, -2)) &&
                   R_SUCCEEDED(threadStart(&wd));

    print_menu();
    consoleUpdate(NULL);
    bool done = false;
    while (appletMainLoop() && !done) {
        padUpdate(&g_pad);
        const u64 d = padGetButtonsDown(&g_pad);
        if (d & HidNpadButton_Plus) break;
        if (d & HidNpadButton_A) {
            for (int i = 0; i < NSEC; i++) g_sel[i] = true;
            run_selected();
            done = true;
        } else if (d & HidNpadButton_X) {
            choose_sections();
            print_menu();
        }
        consoleUpdate(NULL);
    }
    if (done) {
        printf("\nPress + to exit.\n");
        while (appletMainLoop()) {
            padUpdate(&g_pad);
            if (padGetButtonsDown(&g_pad) & HidNpadButton_Plus) break;
            consoleUpdate(NULL);
        }
    }
    g_wd_quit = true;
    if (have_wd) { threadWaitForExit(&wd); threadClose(&wd); }
    consoleExit(NULL);
    return 0;
}
