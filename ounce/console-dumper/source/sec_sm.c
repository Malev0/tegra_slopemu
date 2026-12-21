// SPDX-License-Identifier: ISC
// Section 5: which services exist, by name.
//
// SwitchBrew (Services_API) lists the Switch 2 service names (item documented
// for the names; whether each is reachable from homebrew is not). sm's
// GetServiceHandle for an unregistered name may BLOCK (the request can be
// deferred), so every lookup runs on its own worker thread with a timeout. A
// lookup that does not return in time is recorded as "timeout" and the
// section stops (a blocked lookup also blocks later lookups on this sm
// session); this is why the section runs last.
#include "dump.h"
#include "gen_lists.h"

#define PROBE_TIMEOUT_NS  3000000000ull

typedef struct {
    volatile bool done;
    Result rc;
    Handle handle;
    char name[16];
} Probe;

static void worker(void* arg) {
    Probe* p = arg;
    Handle h = INVALID_HANDLE;
    p->rc = smGetServiceOriginal(&h, smEncodeName(p->name));
    p->handle = h;
    p->done = true;
}

// Returns 1 found, 0 not found/denied (rc set), -1 timeout.
static int probe_one(const char* name, Result* rc_out) {
    static Probe pr;
    memset(&pr, 0, sizeof(pr));
    pr.handle = INVALID_HANDLE;
    snprintf(pr.name, sizeof(pr.name), "%s", name);
    static Thread th;
    static u8 stack_dummy;
    (void)stack_dummy;
    if (!gate("sm:", 1)) return 0;
    if (R_FAILED(threadCreate(&th, worker, &pr, NULL, 0x4000, 0x2C, -2)) || R_FAILED(threadStart(&th))) {
        *rc_out = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
        return 0;
    }
    u64 waited = 0;
    while (!pr.done && waited < PROBE_TIMEOUT_NS) {
        svcSleepThread(2000000ull);
        waited += 2000000ull;
        beat();
    }
    if (!pr.done) {
        svcCancelSynchronization(th.handle);
        svcSleepThread(1000000000ull);
        if (!pr.done) { *rc_out = 0; return -1; }
    }
    threadWaitForExit(&th);
    threadClose(&th);
    *rc_out = pr.rc;
    if (R_SUCCEEDED(pr.rc)) {
        gate("svc", 0x19);
        svcCloseHandle(pr.handle);
        return 1;
    }
    return 0;
}

static bool run_list(const char* const* list, unsigned n, const char* group) {
    flog("# group: %s\n", group);
    for (unsigned i = 0; i < n; i++) {
        if (strlen(list[i]) > 8) { flog("%-8s skipped (name longer than 8)\n", list[i]); count_skip(); continue; }
        set_step(list[i]);
        Result rc = 0;
        const int r = probe_one(list[i], &rc);
        if (r < 0) {
            flog("%-8s TIMEOUT (blocked lookup); stopping the section\n", list[i]);
            dlog("sm lookup of '%s' blocked: stopping probes\n", list[i]);
            count_fail();
            return false;
        }
        flog("%-8s %s rc=%s\n", list[i], r ? "EXISTS" : "no", result_str(rc));
        if (r) count_ok(); else count_skip();
        if (!appletMainLoop()) return false;
    }
    return true;
}

void sec_sm(void) {
    if (!run_list(kServicesHosted, sizeof(kServicesHosted) / sizeof(kServicesHosted[0]), "expected (hosted by the reference firmware modules)")) return;
    run_list(kServicesOther, sizeof(kServicesOther) / sizeof(kServicesOther[0]), "other names (SwitchBrew / Switch 1)");
}
