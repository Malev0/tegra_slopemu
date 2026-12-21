// SPDX-License-Identifier: ISC
//
// THE ALLOW-LIST. This is the complete set of IPC commands and SVCs that
// ounce-dumper may send. Anything not listed here is refused at run time by
// gate() (and counted: summary.txt shows "blocked N").
//
// Rules for adding a line: it must be a pure getter (or the creation of a
// session object on a service the console already runs), documented as such
// on SwitchBrew or evident from libnx's / Atmosphere's source, and it must not
// return secrets (keys, tickets, serial number, device certificates, PRODINFO).
// If unsure, leave it out and add it to the README's "left out" list.
//
// The service names are our own interface labels; they only group entries.

#include "dump.h"
#include <kaihen.h>
#include <kaihen/patch.h>

#define E(svc, cmd, name, why) { svc, (u32)(cmd), name, why }

static const AllowEntry kAllow[] = {
    // --- SVCs (cmd = SVC number) -------------------------------------------------------------
    E("svc", 0x06, "svcQueryMemory",              "reads the address-space map of the calling process"),
    E("svc", 0x19, "svcCloseHandle",              "closes handles this program itself received"),
    E("svc", 0x24, "svcGetProcessId",             "reads the id behind a process handle"),
    E("svc", 0x29, "svcGetInfo",                  "kernel info getter; no state change"),
    E("svc", 0x30, "svcGetResourceLimitLimitValue",   "reads a resource limit's limit"),
    E("svc", 0x31, "svcGetResourceLimitCurrentValue", "reads a resource limit's current use"),
    E("svc", 0x7D, "svcGetResourceLimitPeakValue",    "reads a resource limit's peak use"),
    E("svc", 0x6F, "svcGetSystemInfo",            "kernel system-info getter"),
    E("svc", 0x2D, "svcCancelSynchronization",    "only used by the watchdog on this program's own stuck thread"),

    // --- kaiHEN HEN homebrew session (ldr:ro -> GetHomebrewSession) ---------------------------
    E("ro",  KaihenRoCommand_GetHomebrewSession, "GetHomebrewSession", "opens a session object; hbloader hands every NRO this service"),
    E("hen", HenHomebrewCommand_GetStatus,           "GetStatus",             "HEN protocol version / pid"),
    E("hen", HenHomebrewCommand_GetLayeredFsStatus,  "GetLayeredFsStatus",    "reports LayeredFS state"),
    E("hen", HenHomebrewCommand_GetFilesystemProcess,"GetFilesystemProcess",  "returns a COPY of FS's process handle (used only with the read-only ro:dmnt commands below)"),

    // --- ro:dmnt (kaiHEN RO): READ-ONLY commands only -----------------------------------------
    E("ro:dmnt", OuncehenRoQueryFsMemoryCommand,        "QueryFsMemory",        "svcQueryProcessMemory on FS"),
    E("ro:dmnt", OuncehenRoProcessReadCodeCommand,      "ProcessReadCode",      "reads FS code/rodata/data"),
    E("ro:dmnt", OuncehenRoReadFsHeapCommand,           "ReadFsHeap",           "reads FS heap memory"),
    E("ro:dmnt", KaihenRoMemoryCommand_GetApplicationProcess,  "GetApplicationProcess",  "returns a COPY of the application's process handle"),
    E("ro:dmnt", KaihenRoMemoryCommand_QueryApplicationMemory, "QueryApplicationMemory", "reads the application's memory map"),
    // NOT listed (never sent): WriteApplicationMemory, WriteCode, MapJit*, SetFsTextPermission, ReplaceFsHeap, ...

    // --- sm: ------------------------------------------------------------------------------------
    E("sm:", 1, "GetServiceHandle", "opens a session to a service by name; closed again at once"),

    // --- spl (all spl:* interfaces; S2 numbering per SwitchBrew SPL_services and libnx-ounce) --
    E("spl", 1, "GetConfig",           "S2: reads one config item (u64). DeviceId (item 8) is masked in the logs"),
    E("spl", 3, "IsDevelopment",       "S2: reads a bool"),
    E("spl", 5, "GetConfigWithBuffer", "S2: reads the full config value of one item (SwitchBrew). Item 8 is masked"),

    // --- fsp-srv --------------------------------------------------------------------------------
    E("fsp-srv", 12,   "OpenBisStorage",              "creates a storage object for a partition id; only Read/GetSize are ever sent on it"),
    E("fsp-srv", 27,   "IsExFatSupported",            "bool getter"),
    E("fsp-srv", 612,  "GetFreeSpaceSizeForSaveData", "s64 getter for a save data space id"),
    E("fsp-srv", 631,  "IsSdCardAccessible",          "bool getter"),
    E("fsp-srv", 640,  "IsSignedSystemPartitionOnSdCardValid", "bool getter"),
    E("fsp-srv", 1005, "GetGlobalAccessLogMode",      "u32 getter"),
    E("fsp-srv", 1011, "GetProgramIndexForAccessLog", "two u32 getters"),
    E("fsp-srv", 1012, "GetFsStackUsage",             "u32 getter for a stack type"),
    E("fsp-srv", 1021, "GetFsVariant",                "u8 getter [23.0.0+]"),
    E("fsp-srv:IStorage", 0, "Read",    "read-only. Capped in code to the GPT header + entry array of BIS 20 (<= 64 KiB, offset < 1 MiB)"),
    E("fsp-srv:IStorage", 4, "GetSize", "s64 getter"),

    // --- pm ---------------------------------------------------------------------------------------
    E("pm:info", 0, "GetProgramId",                    "pid -> program id"),
    E("pm:info", 1, "GetAppletCurrentResourceLimitValues", "[14.0.0+] reads resource limit use"),
    E("pm:info", 2, "GetAppletPeakResourceLimitValues",    "[14.0.0+] reads resource limit peaks"),
    E("pm:dmnt", 0, "GetExceptionProcessIdList",      "pid list"),
    E("pm:dmnt", 2, "GetProcessId",                   "program id -> pid"),
    E("pm:dmnt", 4, "GetApplicationProcessId",        "pid getter"),

    // --- clkrst (getters only; no Set/Enable/Disable/Assert/Deassert) --------------------------
    E("clkrst",         0, "OpenSession",                  "creates a session object for a device code; no hardware change"),
    E("clkrst",         3, "GetClkrstStateTable",          "reads the state table"),
    E("clkrst",         5, "GetClkrstStateTableCount",     "reads the table size"),
    E("clkrst:session", 6, "GetModuleState",               "reads the module state"),
    E("clkrst:session", 8, "GetClockRate",                 "reads the current rate"),
    E("clkrst:session",10, "GetPossibleClockRates",        "reads supported rates"),
    E("clkrst:session",11, "GetDvfsTable",                 "reads the DVFS table"),

    // --- ncm / lr ------------------------------------------------------------------------------
    E("ncm",    5, "OpenContentMetaDatabase", "creates a database object for a storage id"),
    E("ncm:db", 5, "List",                    "lists content meta keys"),
    E("ncm:db", 6, "GetLatestContentMetaKey", "key getter"),
    E("lr",     0, "OpenLocationResolver",    "creates a resolver object for a storage id"),
    E("lr:res", 0, "ResolveProgramPath",      "program id -> path string"),

    // --- set:sys ---------------------------------------------------------------------------------
    E("set:sys", 4, "GetFirmwareVersion2",    "reads the firmware version struct (no serial number)"),
};

const AllowEntry* allow_table(size_t* count) {
    *count = sizeof(kAllow) / sizeof(kAllow[0]);
    return kAllow;
}

bool gate(const char* svc, u32 cmd) {
    for (size_t i = 0; i < sizeof(kAllow) / sizeof(kAllow[0]); i++)
        if (kAllow[i].cmd == cmd && strcmp(kAllow[i].svc, svc) == 0)
            return true;
    g.blocked++;
    dlog("!! BLOCKED by allow-list: %s cmd %u\n", svc, cmd);
    return false;
}
