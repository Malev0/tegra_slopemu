# ounce-dumper

A **read-only** Switch 2 homebrew (NRO) that collects ground truth from a console
running kaiHEN, so our Ozone replacement modules can match stock behaviour.
Built with libounce. **It has not been run on hardware**: everything below marked
"reachable" is expected, not verified.

## Safety model

- Creates files only below `sdmc:/ouncedump/run-NNN/`.
- Every IPC command and SVC it may send is in the table in `source/allow.c`, with a
  comment saying why it is a getter. `gate()`/`q_call()` refuse everything else and
  count it (`blocked` in `summary.txt`, must be 0).
- Never sent: Set*/Delete*/Format*/Create*/Register*/Commit/Push, any clock change
  (clkrst only gets the manager state table, per-device rate/state/DVFS getters),
  any process patch, any ro:dmnt write command (WriteApplicationMemory, WriteCode,
  Map*Jit*, ReplaceFsHeap, SetFsTextPermission), BIS `Write/SetSize/Flush`.
- BIS: only `OpenBisStorage` + `GetSize` on ids that exclude calibration (27, 28),
  and `Read` on BIS 20 limited in code to the GPT header and entry array
  (<= 64 KiB, offset < 1 MiB). Partition names, type GUIDs and sizes are logged;
  disk and per-partition unique GUIDs are masked, no contents are read.
- Not dumped: keys, PRODINFO/calibration, tickets, account/save data, serial number,
  device certificates. spl ConfigItem 8 (DeviceId) is masked (its reply bytes are not
  written). `set:sys` GetFirmwareVersion2 is logged (no serial number in it).
- A failed service open is logged and skipped. Each section runs in a crash-recovery
  frame and under a watchdog thread (`hang.txt`, then the process exits if a stuck
  IPC cannot be cancelled).

## Build

```sh
C:\devkitPro\msys2\usr\bin\bash.exe -lc "export DEVKITPRO=/opt/devkitpro DEVKITA64=/opt/devkitpro/devkitA64; cd <this folder> && make"
```
Output: `ounce-dumper.nro`. Builds without warnings (`-Wall -Wextra`).

## Run

1. Optional but recommended for an unpatched FS image: `[layeredfs] enabled = 0` in
   `sdmc:/kaihen/config/kaihen.ini`, restart. The dumper reports LayeredFS state.
2. Copy `ounce-dumper.nro` to `sdmc:/switch/ounce-dumper/`, start it from hbmenu.
   For the application map (section 2), have a game running that kaiHEN's attach
   module covers, or start the dumper as the application.
3. **A** runs all sections, **X** lets you pick (Up/Down, A toggle, + run, B back),
   **+** quits. Order: svc, fsproc, spl, fsp, pm, clkrst, ncm, misc, **sm last**
   (a blocked service lookup can stall the sm session).
4. Pull `sdmc:/ouncedump/run-NNN/` and run `python summarize.py <that folder>`.

## Output files

`summary.txt` (per-section status, rewritten after every section), `hang.txt` (only
after a stall), `01_svc.txt`, `02_fsproc.txt` + `02_fs_map.txt` + `02_fs_manifest.tsv` +
`fs/*.bin` (FS regions, SHA-256 in the manifest) + `02_app_map.txt`, `03_spl.txt`,
`04_fsp.txt`, `05_sm.txt`, `06_pm.txt`, `07_clkrst.txt`, `08_ncm_lr.txt`, `09_misc.txt`.
IPC records read `CALL <svc> cmd=N label / in=<hex> rc=... cmif_rc=... payload=<hex>
reply_raw=<hex>`; every line is flushed at once so a crash keeps the data.

## SwitchBrew research first (scope change)

Pages read (WebFetch, page text treated as data): Filesystem_services, SPL_services,
PCV_services, Process_Manager_services, NCM_services, SVC, Services_API,
Switch_2:_BPMP_services, Loader_services, RO_services. `Switch_2` does not exist (404).
The `[S2]` tag is not defined on those pages; it is read as Switch 2 (the RO page's "S2" is a ServiceSpaceSet).
Decision: (a) documented for Switch 2, dropped; (b) documented for Switch 1 or unclear,
kept as confirm-on-Switch-2; (c) undocumented, kept.

| # | Item | SwitchBrew page | What it says | Covers | Decision |
|---|------|-----------------|--------------|--------|----------|
| 1 | svcGetInfo | SVC | InfoTypes 0-38 with subtypes; 29-33 `[S2]` (RemoteRegion Address/Size, RemoteMemoryUsage/Peak, ProcessPageSize); 35 absent; SystemInfo 0-2 | S1 + S2 names | (b) names known, values are not: sweep 0..40 kept |
| 1 | own memory map | SVC | svcQueryMemory | S1 | (b) kept (layout of our process on S2) |
| 2 | FS process image | none | nothing on S2 FS memory | - | (c) kept |
| 2 | application map | none | - | - | (c) kept (map only) |
| 3 | spl GetConfig | SPL_services | S2: 0 GenerateRandomBytes, 1 GetConfig, 2 DeviceId bytes, 3 IsDevelopment, 4 unknown u32, 5 GetConfigWithBuffer (full value) | S2 | command ids (a); item VALUES 0..64 undocumented: (b)/(c) kept via 1 and 5 |
| 3 | spl other interfaces | SPL_services | spl:da (8000-8010, 5000), spl:nv (6000 none, 6001, 6002), spl:gc (no table), ssl 3000, ldn 7000-7005, lrp 12000-12001 | S2 | (a) not dumped (mostly crypto/keys) |
| 4 | fsp-srv getters 27,612,631,1005,1011,1012,1021 | Filesystem_services | exist; 1021 GetFsVariant; no value tables | S1+S2 | (b) kept for values |
| 4 | IDeviceOperator (SD/MMC/gamecard getters) | Filesystem_services | commands 0-117 and 400-402 **removed on S2**; 800 OpenStorageDeviceManager added | S2 | (a) dropped |
| 4 | BIS sizes, GPT | Filesystem_services | IStorage Read/GetSize documented; S2 BIS ids/layout not | S1 | (c) kept |
| 5 | sm service names | Services_API | S2-only name list; sm GetServiceHandle; no existence-check command documented | S2 names | (b) names from there + reference modules, existence probes kept |
| 6 | pm:info / pm:dmnt | Process_Manager_services | pm:info 0, 1, 2 (1,2 `[14.0.0+]`, args not described); pm:dmnt 0,2,4; only pm:shell 11 is S2 | S1 (+S2 note) | (b) kept; pid/program/limit values |
| 6 | resource limits | SVC / pm | svcGetInfo 9 handle + svcGetResourceLimit*; pm:info 1,2 | S1 | (b) kept |
| 7 | clkrst manager/session | PCV_services | cmds 0-7 / 0-15; 5 returns 0x1A (S1); S2: GetPossibleClockRates only min and max; pcv absent on S2; codes: modules table | S1 + S2 note | (b) kept: values and S2 device codes unknown (c) |
| 7 | bpmpmr | Switch_2:_BPMP_services | only bpmpmr:i ExecuteI2cCommands documented | S2 | not dumped (no safe getter) |
| 8 | ncm / lr | NCM_services | full command lists; S2: extra 0x10-byte input on Redirect/Register only; ContentMetaPlatform 1 = Ounce | S1 + S2 note | (b) kept: system title ids, versions, paths |
| 9 | Ozone-guessed getters | various | see "Facts that Ozone guesses or gets wrong" | | folded into the sections above |

## Left out of the allow-list (unsure or not a pure getter)

- spl 0 GenerateRandomBytes, 2 (DeviceId), 4 (unknown u32, side effects unknown).
- fsp-srv 400 OpenDeviceOperator and IDeviceOperator 800 OpenStorageDeviceManager
  (S2, undocumented args); 800 GetAndClearErrorInfo, 1009 GetAndClearMemoryReportInfo
  (they clear); 616 GetSaveDataCommitId; all Open*FileSystem; BIS 27/28.
- clkrst manager 1 GetTemperatureThresholds, 4 GetClkrstStateTableUpdateEvent,
  6 PrintClockTree, 7 (unnamed [20.0.0+]); session 12 IsParentClock, 14/15 (unnamed).
- pm:dmnt 7 GetProgramIdDebug, pm:bm GetBootMode/2/3, anything on pm:shell.
- ncm ListApplication (would list installed games), IContentStorage anything; lr other Resolve*.
- sm: no HasService-style command is documented, so lookups use GetServiceHandle on a worker thread with a timeout.
- libnx's own startup (fs `SetCurrentProcess`, ConvertToDomain, sm RegisterClient) is not ours and not logged.

## Reachable vs only hoped for (unverified on hardware)

Expected: svc sweeps, own map, set:sys, GetHomebrewSession/GetFilesystemProcess/ro:dmnt
map and reads (same path as the earlier fsdump, which ran). Hoped for: spl access from
the hbloader's sm identity, fsp-srv BIS opens (FS permissions), GPT at BIS 20 (the S2
storage may not expose a raw GPT), pm:info 1/2 layouts, clkrst access and the S2 device
codes, ncm/lr access, the application handle (needs an ldr:ro session in the game),
`sm` probes finishing without a blocked lookup, TLS reply capture on domain sessions.

## Facts from SwitchBrew that our Ozone modules guess or get wrong (not edited here)

1. `Ozone/stratosphere/spl/source/spl_general_service.hpp:33,86` `NvUnknown6000(u32 engine)`:
   SwitchBrew (spl:nv) says 6000 has no input and no output. 6001 (type-0x9 in buffer + u32) is missing
   (`:33-34` list only 6000 and 6002).
2. `Ozone/libraries/libstratosphere/include/stratosphere/spl/impl/spl_general_interface.hpp:27` says
   "TODO: 2, 4 and 5": SwitchBrew documents 2 = first 0xD bytes of ConfigItem 8 byte-swapped (so
   `spl_general_service.hpp:30,71` `GetDeviceId` should be derived from ConfigItem 8), 5 =
   GetConfigWithBuffer(u32 item) -> type-0xA buffer with the full value. 4 is an unknown u32 (usually zero).
3. `Ozone/libraries/libstratosphere/include/stratosphere/fssrv/sf/fssrv_sf_i_device_operator.hpp:54-70`
   serves IDeviceOperator 0-5, 100-114, 200-218, which SwitchBrew says were removed on S2
   (0-117 and 400-402); only 800 exists there. Our SD/MMC "emulator" answers do not exist on stock S2.
4. `Ozone/stratosphere/bpmpmr_ounce/source/bpmpmr_service.cpp:227` `GetClkrstStateTableCount` returns the
   number of opened devices; SwitchBrew gives 0x1A on S1 (a fixed table size, S2 value unknown: collected).
5. `bpmpmr_service.cpp:40-41,153-161` `GetPossibleClockRates` returns the fixed pair 32768 Hz / 1.6 GHz for
   every device; SwitchBrew says S2 returns each device's own min and max (values collected in 07).
6. `bpmpmr_service.hpp:76,80` (manager `Unknown7(Out<u32>)`, session `Unknown14/15`): SwitchBrew lists
   them only as unnamed [20.0.0+] / [18.0.0+] with no layout, so the out parameter is a guess.
7. `Ozone/libraries/libmesosphere/source/svc/kern_svc_info.cpp:121-125,129-132` names types
   `RemoteMemorySize` / `RemoteMemoryUsageMax`; SwitchBrew names 31 RemoteMemoryUsage and 32
   RemoteMemoryUsagePeak (29 RemoteRegionAddress, 30 RemoteRegionSize, 33 ProcessPageSize) and these return
   0 in our kernel; real values are collected in 01.
8. `Ozone/stratosphere/spl/source/spl_main.cpp:84-90`: session counts of spl:da/spl:gc/ldn/lrp are 2
   ("official: 1"); SwitchBrew lists max 1 for spl:da and spl:gc. (Intentional slack, noted.)
9. `libnx-ounce`'s `splSetConfig` (cmd 5) is not conditional on `__SWITCH2__` while SwitchBrew/libounce
   make 5 GetConfigWithBuffer on S2: do not rely on it.

## Findings from the first console runs (1.0.0)

- `svcGetSystemInfo` ended the program at its first call; 1.1.0 no longer calls it.
- fsp-srv 640 never returned a reply and ended the run; 1.1.0 leaves it out.
- spl GetConfigWithBuffer needs a type-0xA buffer; 1.0.0 sent another type, which closed the
  session, so every later item only reported 2001-0123. 1.1.0 also reopens a closed session.
- spl GetConfig(0) fails with 2026-0002.
- Homebrew process: InfoTypes 29, 30, 37 and 38 are 0, 31 and 32 are not, 33 (page size) is 0x1000,
  35 with handle 0 is 0 and 36 is 1 << 39.
- FS's RELRO is permission-locked (attribute 0x10) and kaiHEN's reader refuses any attribute,
  so the pointer tables are still missing.

## Keep the output private

`fs/` is a copy of the FS module's memory. Besides code it can hold keys and
other console-specific data, so do not upload or share a run folder.
