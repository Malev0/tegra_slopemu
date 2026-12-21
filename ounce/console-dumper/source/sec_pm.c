// SPDX-License-Identifier: ISC
// Section 6: pm:info / pm:dmnt getters.
// SwitchBrew (Process_Manager_services): pm:info 0 GetProgramId, 1/2
// GetAppletResourceLimitCurrent/PeakValue [14.0.0+] (arguments not described);
// pm:dmnt 0 GetExceptionProcessIdList, 2 GetProcessId, 4 GetApplicationProcessId.
// Commands exist per SwitchBrew; the Switch 2 values (pids, program ids, limits) are what is collected.
// NOT sent: any pm:shell command (Launch/Terminate/Boost*), pm:dmnt StartProcess/Hook*.
#include "dump.h"
#include "gen_lists.h"

void sec_pm(void) {
    Service info, dmnt;
    QReply rep;

    set_step("pm:info");
    if (R_SUCCEEDED(smGetService(&info, "pm:info"))) {
        u64 own = 0;
        gate("svc", 0x24);
        svcGetProcessId(&own, CUR_PROCESS_HANDLE);
        flog("own pid %lu\n", own);
        u32 shown = 0;
        for (u64 pid = 1; pid <= 0xC0; pid++) {
            Result rc = q_call("pm:info", &info, 0, "GetProgramId", &pid, 8, (SfDispatchParams){0}, &rep, 0);
            if (R_SUCCEEDED(rc) && rep.payload_len >= 8) {
                u64 prog;
                memcpy(&prog, rep.payload, 8);
                flog("pid %lu -> program 0x%016lx\n", pid, prog);
                count_ok();
                shown++;
            }
            if (pid % 16 == 0) beat();
        }
        dlog("pm:info: %u pid->program mappings\n", shown);
        if (!shown) count_fail();
        for (u32 c = 1; c <= 2; c++) {
            Result rc = q_call("pm:info", &info, c, c == 1 ? "GetAppletCurrentResourceLimitValues" : "GetAppletPeakResourceLimitValues",
                               NULL, 0, (SfDispatchParams){0}, &rep, 0);
            if (R_SUCCEEDED(rc)) count_ok(); else count_fail();
        }
        serviceClose(&info);
    } else {
        flog("pm:info unavailable\n");
        count_fail();
    }

    set_step("pm:dmnt");
    if (R_SUCCEEDED(smGetService(&dmnt, "pm:dmnt"))) {
        Result rc = q_call("pm:dmnt", &dmnt, 4, "GetApplicationProcessId", NULL, 0, (SfDispatchParams){0}, &rep, 0);
        if (R_SUCCEEDED(rc)) count_ok(); else count_skip();

        u64 pids[32] = {0};
        SfDispatchParams p = {0};
        p.buffer_attrs.attr0 = SfBufferAttr_HipcMapAlias | SfBufferAttr_Out;
        p.buffers[0].ptr = pids;
        p.buffers[0].size = sizeof(pids);
        rc = q_call("pm:dmnt", &dmnt, 0, "GetExceptionProcessIdList", NULL, 0, p, &rep, 0);
        if (R_SUCCEEDED(rc)) { flog_hex("exception pid buffer", pids, sizeof(pids)); count_ok(); } else count_skip();

        u32 found = 0;
        for (unsigned i = 0; i < sizeof(kPrograms) / sizeof(kPrograms[0]); i++) {
            u64 prog = kPrograms[i].id;
            rc = q_call("pm:dmnt", &dmnt, 2, kPrograms[i].name, &prog, 8, (SfDispatchParams){0}, &rep, 0);
            if (R_SUCCEEDED(rc) && rep.payload_len >= 8) {
                u64 pid;
                memcpy(&pid, rep.payload, 8);
                flog("program 0x%016lx (%s) -> pid %lu\n", prog, kPrograms[i].name, pid);
                found++;
            }
            beat();
        }
        dlog("pm:dmnt: %u of %u reference modules running\n", found, (unsigned)(sizeof(kPrograms) / sizeof(kPrograms[0])));
        if (found) count_ok(); else count_fail();
        serviceClose(&dmnt);
    } else {
        flog("pm:dmnt unavailable\n");
        count_fail();
    }
}
