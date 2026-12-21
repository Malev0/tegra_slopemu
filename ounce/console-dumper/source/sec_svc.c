// SPDX-License-Identifier: ISC
// Section 1: svcGetInfo / svcGetSystemInfo on ourselves, own memory map,
// own resource limit. SwitchBrew documents InfoTypes 0-38 (29-33 tagged [S2]);
// the VALUES on Switch 2 are what is collected here.
#include "dump.h"

static const char* mem_type_name(u32 t) {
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

void sec_svc(void) {
    static const struct { Handle h; const char* name; } handles[] = {
        {CUR_PROCESS_HANDLE, "self-process"}, {INVALID_HANDLE, "handle0"}, {0xFFFF8000u, "self-thread"},
    };
    Handle reslimit = INVALID_HANDLE;

    set_step("svcGetInfo sweep");
    flog("# svcGetInfo: id subtype handle -> rc value (hex)\n");
    for (u32 id = 0; id <= 40; id++) {
        for (u32 hi = 0; hi < 3; hi++) {
            for (int sub = -1; sub <= 4; sub++) {
                if (!gate("svc", 0x29)) { count_fail(); return; }
                u64 out = 0;
                const Result rc = svcGetInfo(&out, id, handles[hi].h, (u64)(s64)sub);
                if (R_SUCCEEDED(rc)) {
                    flog("GetInfo id=%u sub=%d h=%s rc=0x0 value=0x%016lx\n", id, sub, handles[hi].name, out);
                    count_ok();
                    if (id == 9 && hi == 0 && sub == 0) reslimit = (Handle)out;
                    else if (id == 9) svcCloseHandle((Handle)out);
                } else {
                    flog("GetInfo id=%u sub=%d h=%s rc=%s\n", id, sub, handles[hi].name, result_str(rc));
                }
            }
        }
        beat();
    }
    dlog("svcGetInfo: %u values\n", g.ok);

    set_step("svcGetSystemInfo sweep");
    flog("# svcGetSystemInfo: id subtype handle -> rc value\n");
    u32 si = 0;
    for (u32 id = 0; id <= 40; id++) {
        for (int sub = 0; sub <= 4; sub++) {
            if (!gate("svc", 0x6F)) { count_fail(); return; }
            u64 out = 0;
            const Result rc = svcGetSystemInfo(&out, id, INVALID_HANDLE, (u64)sub);
            if (R_SUCCEEDED(rc)) {
                flog("GetSystemInfo id=%u sub=%d rc=0x0 value=0x%016lx\n", id, sub, out);
                count_ok();
                si++;
            } else {
                flog("GetSystemInfo id=%u sub=%d rc=%s\n", id, sub, result_str(rc));
            }
        }
    }
    dlog("svcGetSystemInfo: %u values\n", si);
    if (!si) count_fail();

    set_step("resource limit of this process");
    if (reslimit != INVALID_HANDLE) {
        flog("# own resource limit (InfoType 9): which limit current peak\n");
        for (u32 w = 0; w < 8; w++) {
            s64 lim = 0, cur = 0, peak = 0;
            if (!gate("svc", 0x30) || !gate("svc", 0x31) || !gate("svc", 0x7D)) break;
            const Result r1 = svcGetResourceLimitLimitValue(&lim, reslimit, (LimitableResource)w);
            const Result r2 = svcGetResourceLimitCurrentValue(&cur, reslimit, (LimitableResource)w);
            const Result r3 = svcGetResourceLimitPeakValue(&peak, reslimit, (LimitableResource)w);
            flog("ResLimit which=%u limit=%ld(rc %s) current=%ld(rc %s) peak=%ld(rc %s)\n", w, lim,
                 result_str(r1), cur, result_str(r2), peak, result_str(r3));
            if (R_SUCCEEDED(r1)) count_ok();
        }
        gate("svc", 0x19);
        svcCloseHandle(reslimit);
    } else {
        flog("no resource limit handle (InfoType 9 failed)\n");
        count_skip();
    }

    set_step("svcQueryMemory loop");
    flog("# own memory map: addr size type perm attr ipc dev pageinfo\n");
    u64 addr = 0;
    u32 n = 0;
    while (n < 4096) {
        if (!gate("svc", 0x06)) { count_fail(); return; }
        MemoryInfo mi = {0};
        u32 page = 0;
        const Result rc = svcQueryMemory(&mi, &page, addr);
        if (R_FAILED(rc)) { flog("QueryMemory(0x%lx) rc=%s\n", addr, result_str(rc)); break; }
        flog("0x%016lx 0x%016lx %-18s type=0x%02x perm=0x%x attr=0x%x ipc=%u dev=%u page=0x%x\n", mi.addr,
             mi.size, mem_type_name(mi.type), mi.type, mi.perm, mi.attr, mi.ipc_refcount, mi.device_refcount, page);
        n++;
        const u64 end = mi.addr + mi.size;
        if (mi.size == 0 || end <= addr) break;
        addr = end;
    }
    dlog("own map: %u regions\n", n);
    if (n) count_ok(); else count_fail();
}
