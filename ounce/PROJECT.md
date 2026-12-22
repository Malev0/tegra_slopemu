# Switch 2 ("Ounce") research emulator: project guide

To set the emulator up, follow [SETUP.md](../SETUP.md). To work on it, read this first,
then `PLAN.md` in this folder (current status, findings and next steps). This file explains what the project is, how the pieces fit, and the
things that are not obvious from the code.

## Goal and approach

Run the Nintendo Switch 2 system firmware in an emulator **as close to the real
system as possible**, for research into how the system works.

- Nintendo's own system modules (the decrypted userland from the console) run
  **unmodified** on an emulated CPU, making their real system calls and IPC.
- Everything we don't have is **reimplemented faithfully**, Atmosphère-style:
  the kernel (Mesosphère), the boot-package modules (sm, pm, loader, spl, fs,
  ncm, boot, plus new Ounce-only ones such as dt, bpmpmr, clkrst), and the
  hardware (QEMU device models of the T239 SoC).
- Behaviour is matched to the console, not approximated. When guessing is
  unavoidable (memory carveouts, pool sizes, partition order), mark it
  provisional in code comments and in PLAN.md.
- HOME, the system applets and Switch 1 games run, drawn by the PC's graphics card.

"Ounce" is the Switch 2's internal platform name (`ATMOSPHERE_BOARD_NINTENDO_OUNCE`,
board `ounce-bee-001`, CPU Cortex-A78C). The SoC is NVIDIA T239 with an Ampere
GPU (`ga10f`).

## Workspace layout

All work lives in one folder (`<workspace>`, see `local-paths.md`, which is
not committed):

| Folder | What it is |
|---|---|
| `tegra_slopemu_fork` | QEMU 9.1.1 fork (branch `slop`). T239 device models under `hw/arm/tegra2/`, the virt-board changes in `hw/arm/virt.c`. The `ounce/` folder holds the plan, launch scripts and tools. Fork of alula/tegra_slopemu; remote `fork` = Malev0/tegra_slopemu. |
| `Ozone` | Atmosphère fork with Ounce support: Mesosphère kernel (qemu-virt board) and the reimplemented system modules under `stratosphere/`. Fork of alula/Ozone; remote `fork` = Malev0/Ozone. Branches: `master` has only the console's behaviour, `nx-compat` adds installing titles from the PC and `romfs-override`, `kaihen` adds what kaiHEN needs to `nx-compat`. Carry fixes between them by cherry-picking: a merge of `master` would remove the extras. |
| `libnx-ounce`, `libnx-ounce-stage` | libnx for Ounce, used **only** to build Ozone, via `LIBNX=`. Never `make install` it. |
| `fsdump` | A kaiHEN homebrew app that dumped FS's memory on the real console. Built with **libounce** (homebrew for the console uses libounce, not libnx-ounce). |

alula's original tegra_slopemu targeted the Switch 1 and its Switch 1 models
(`tegrax1.c` etc.) are not relevant here.

## What we have from the console (all local, never committed)

| Item | Notes |
|---|---|
| Firmware 23.0.1, decrypted userland (`<FIRMWARE_DIR>`) | 149 folders named by program ID, each with `exefs/main` (NSO), `exefs/main.npdm`, and `romfs/` when the program has data. No kernel and **no boot-package modules** (no FS, sm, pm, loader, spl, boot, dt, bpmpmr, clkrst). |
| NAND dump (`<NAND_DIR>`) | Raw partitions. BIS partitions are encrypted (no keys); `DeviceTreeBlob.bin` and `CalibrationBinary.bin` are usable. Assume the Switch 2 keys will never be available. |
| `fs.elf` | Stock FS code from a third party; same build as the console's (exFAT, SDK 23.3.0). Reference for the FS reimplementation. Its RELRO pointer tables are missing. |
| FS memory dumps | Taken with `fsdump` on the console (run 001 without heap, 002 with). |
| ADSP DRAM dump | The audio DSP's memory; the only kernel-side image we can get. |
| Encrypted kernel images | Present but unusable without keys. |

The user has a modded Switch 2 running **kaiHEN** (ouncebrew/kaiHEN, hot-reloadable)
and can run homebrew to gather information or dumps on request. Kernel-side
modules cannot be dumped that way. The console's FTP server is read-only for
us unless the user says otherwise.

Program IDs on Switch 2 start with `04000000000000xx` for system modules (not
`0100…` as on Switch 1). `ounce/inventory/` (generated, not committed, made by
`tools/npdm_inventory.py`) maps program IDs to names, services and permissions.
Useful ones: nvservices 0x19, nvkernel 0x4f, vi2.autogen 0x63,
gsvm/gsv1/gsv3/gsv4 0x80/0x81/0x83/0x84, omm 0x45, HOME ("System")
0x1000.

## How a boot works

1. `ounce/pack-image.ps1` packs the Mesosphère kernel loader + kernel with the
   initial processes (KIPs): sm, pm, loader, spl, fs, ncm, dt_ounce,
   bpmpmr_ounce, boot_ounce (clkrst is served from bpmpmr_ounce). It prints
   the image path.
2. `ounce/run-mesosphere-virt.ps1 -Image <img>` starts QEMU `virt` with
   `t239-memmap=on` (DRAM at 0x80000000, kernel at 0x84000000, MMIO below
   2 GiB logged as unimplemented unless modelled), GICv2 with 704 IRQs, 4 main
   CPUs plus 4 ADSP Cortex-A9 cores, 8 GiB of RAM (see "Guest RAM" below),
   `cntfrq=31250000`, QMP on
   tcp:127.0.0.1:4444. It closes the previous QEMU first. Its log goes to
   `ounce/logs/mesosphere-virt.log` (**UTF-16**; convert with
   `iconv -f UTF-16LE -t UTF-8`).
3. QEMU semihosting gives the guest host file access. `ounce/ounce-hostfs.cfg`
   has three lines: firmware directory, SD card directory (`ounce/sdcard`),
   NAND image (`ounce/nand/nand.img`, made by `tools/mknand`). Semihosting
   cannot list directories, so QEMU answers `<folder>/.dirlist` with the folder's
   current contents (`semihosting/host-dir.c`). The SD card folder is writable by
   the console, and changes made to it on the PC show while the console runs.
4. Our FS serves the firmware's programs as content, the NAND image's FAT
   partitions (PRODINFOF, SAFE, SYSTEM, USER; layout follows Switch 1 and is
   provisional), the device tree as BIS partition 35 (copy `DeviceTreeBlob.bin`
   to `ounce/dtb/`), and RomFS images from `ounce/romfs/<programid>.romfs`
   (built by `tools/build-data-romfs.ps1`).
5. boot_ounce launches boot2, which launches the stock system modules from the
   firmware (about 75 processes today), including HOME.

Debug-only boot variants: `pack-image.ps1 -Boot fatal_log` (logs fatal
reports) and `-Boot thread_dump` (dumps every thread's call stack and handle
table 75 s into the boot, useful for deadlocks).

## Launcher and game cards

- `ounce/launch.ps1` opens QEMU's window with no console (`-machine none`,
  `OUNCE_LAUNCHER`); `OUNCE_KIPS` names the image to boot. Cold boot runs on
  `nand/nand.img`. A saved image is `logs/<name>.snap` with its `.memory` record
  (`title=` names it) and `nand/<name>.img`, and runs on a copy, `nand/session.img`.
  Each console is a new QEMU started by `console-launch.ps1`; Machine > Shut down
  console returns to the launcher, Quit ends both (`ui/sdl3-launcher.cc`).
- "Install or remove titles" runs `title-manager.ps1`, which uses `tools/nand_install.py` on
  `nand/nand.img`: `add` stages NSPs in USER:/Contents/pending, `remove` drops a staged title or
  leaves `<application id>.remove` there. boot_ounce's `install_titles` variant does the rest at
  the next cold boot, through ncm, es and ns. Tickets are checked by the stock es.
- The Game card menu mounts and demounts an .xci at any time, as does the machine
  property `t239-game-card`. `semihosting/game-card.c` answers for the slot's file
  (line 5 of `ounce-hostfs.cfg`) and keeps the choice in `ounce/gamecard.txt`. The
  guest sees a card pulled out or put in and reacts with its own code.
- Tests click the window with `OUNCE_UI_CLICKS=<file>` ("x y" in window points).

## Guest RAM

- Any size from 4 to 24 GiB in 1 GiB steps (`-Memory 8G`). The kernel reads
  it at boot from `MC_EMEM_CFG_0` (0x02c10050, MiB; field layout on T239 not
  confirmed). Applet (1536 MiB) and unsafe system (256 MiB) pools are fixed,
  the application pool is the size minus 3328 MiB, the system pool gets the rest.
- The window's Hardware > DRAM menu picks a retail module (12 GB) or a custom
  size for the next cold boot, stored in `%LOCALAPPDATA%\slopemu\memory.ini`.
  `-Memory` wins over it. A snapshot records its size in `<snapshot>.memory`
  and restores only with that size (4 GiB if there is no record).
- Each choice has a maximum memory clock (MHz = half the data rate):
  `include/hw/arm/t239_dram.h`. bpmpmr_ounce reads it from the reset port
  (0x12010008) and keeps EMC (clock 0x40000039) under it. pcv's "maximum"
  request (~0) stays at the retail 3750 MHz.

## Switch 2 differences that matter

- **IPC**: Switch 2 uses TIPC-style raw commands for many services (for
  example nvkernel) alongside CMIF. sm accepts both the old and the Ounce wire
  layouts and keeps Ounce and NX registrations separate.
- **Timer**: CNTFRQ is 31.25 MHz. Timeouts are wrong if this is not set.
- **PAuth and BTI**: the firmware uses pointer authentication and BTI. EL2
  must enable PAuth for EL0/EL1 (HCR_EL2.API/APK), and BRAA/BRAB must work on
  BTI-guarded pages.
- **New SVCs and attributes**: SVC 0x80 is SetGpuMemoryAttribute.
  MemoryAttribute bit 5 is GpuSharable and bit 6 GpuShared.
- **New services** that live in the boot package and must be reimplemented:
  `dt` (device tree), `bpmpmr` (BPMP mailbox), `clkrst` (clocks and resets).
  See "Bring-up reference" in PLAN.md and
  [SwitchBrew](https://switchbrew.org/wiki/Main_Page) (Switch 2 pages).
- **GPU stack**: nvservices hosts nvdrv (registers nvdrv:s/:t/:v and
  nvdrvdbg only). Applets such as HOME receive their nvdrv session from gsv3,
  not from sm. NVN in each applet opens `/dev/nvhost-*` devices through it.
  nvkernel and the gsv* services sit between the applets and the GPU.
  vi2 drives the display through an NVKMS/RM port.
- **Audio**: audio loads the ADSP firmware it carries in its rodata onto
  four emulated Cortex-A9 cores (`hw/arm/tegra2/t239_ape`).
- **Memory pools**: the qemu-virt board's pool split (see "Guest RAM") is a
  guess sized to let HOME and Overlay start.

## Firmware accuracy

`console-dumper` runs the same calls on a console and in the emulator; compare the two
results to find what differs. Code comments mark each behaviour [STOCK] or [NOT STOCK].

- **FS error numbers.** From fsp-srv command 1400 on, stock FS registers each error it raises
  (2002-1000 and above; lower ones are ordinary answers) with glue's `ectx:w`, and returns it
  with bit 31 set and the context number in bits 22 to 30. Ours does the same when it replies
  with an error (`fssrv_emulator_error_context.cpp`). The numbers come from the stock service,
  but FS on a console also numbers the errors it handles itself, so they run ahead of ours.
- **SD card.** ns only marks a card accessible when the storage device manager (type 2) has it
  inserted and operation 19 (`IsSdExpress`) answers yes. The SD folder is such a card.
- **Not done:** the system content list (a console has 150 entries with real NCA paths, ours
  one), the encryption of the raw user area, and clock limits of three devices.

## Reverse-engineering workflow

- `tools/nso_text.py <nso> <prefix>` decompresses an NSO into `.text`,
  `.rodata`, `.data` with their load offsets. Disassemble with
  `aarch64-none-elf-objdump -D -b binary -m aarch64` (devkitA64).
- For fixed load addresses, list the program ID in
  `ounce/sdcard/atmosphere/config/no_aslr/` (one empty file per program).
  Such programs load at 0x8000000.
- GDB: QEMU's gdbstub on 127.0.0.1:1234. The gdbstub keeps CPU clusters
  separate: use `target extended-remote`, then `attach 3` for the main CPUs
  (process 2 is the ADSP).
- The debug kernel logs: every SM registration and open (`[sm]`), user
  exceptions with a call-stack walk, failing memory-state checks, and IPC
  traffic for the client/server pairs in `TracedPairs`
  (`libmesosphere/source/kern_k_server_session.cpp`). The IPC trace also
  prints the first bytes of a request's send buffer, such as the device path
  of an nvdrv Open.
- `-Debug "guest_errors,unimp"` makes QEMU log every unmodelled register
  access with the accessing CPU, which is how missing hardware shows up.
- Result codes: module = value & 0x1ff, description = (value >> 9) & 0x1fff.
  Common ones: 0x25a0b HIPC session closed (often an unknown command),
  0x1003 os OutOfMemory, 0xd401 invalid memory state, 0x10801 out of memory
  (kernel). NvError 0x30003 is FileOperationFailed.

## Building and running

See "Building" in PLAN.md for the full commands. In short:

- QEMU: MSYS2 UCRT64, `ninja qemu-system-aarch64.exe` in `build/`. Close
  QEMU first; the executable is locked while it runs. For speed, configure with
  `meson configure . -Dx86_version=3 -Dqom_cast_debug=false` (needs AVX2).
- Kernel: devkitPro MSYS2, `make -j8 qemu_virt_a57_debug` in
  `Ozone/mesosphere`. Exit code 2 is expected (the packaging step needs
  Windows Python); check that `kernel.bin` is fresh. `pack-image.ps1` does
  the packaging.
- A system module: `Ozone/build-ounce-module.sh <module> debug` from the
  devkitPro shell.
- Cold boot with `& ounce\run-mesosphere-virt.ps1 -ColdBoot -Hidden`.
  The launcher waits for the Mesosphère banner. Use `-WaitFor <regex>`
  for a later guest milestone or `-WaitFor ''` when booting paused.
  Use `-ShowDisplay` for the SDL display. Without it the sound is off as well;
  `-Sound` turns it on.
- The window's Joy-Con menu has every button of both controllers, and "Keep
  buttons open" leaves them in a panel. HOME is the Home key, capture F2 and C
  (GameChat) F3. `tools/pad.py` presses them from a script.
- Machine > "Launch blacklist..." in the window edits the list of games that may
  not start (`blacklist.json` of 0400000000000828). It writes
  `ounce/romfs-override/` (the launcher creates that copy before a boot), in
  place because the guest holds the image open. ns reads the list only while
  booting, so an edit applies after the next cold boot, not after a snapshot
  restore. `tools/test_blacklist_file.cpp` tests the file handling.
- Machine > "Save manager..." lists the users and account saves in the NAND
  image and exports a save to `ounce/saves/<nickname>/<game [title id]>/`. An
  import is put aside in `<image>.pending/` and applied by the next cold start,
  just before the guest opens the image (never on a snapshot restore, nor on a
  reset of the running emulator); the old save goes to `ounce/saves/backups/`.
  A snapshot taken before an import must not be restored after it. Names come
  from `ounce/title-names.txt` ("title id = name"), else ns's control cache.
  `tools/test_save_manager.cpp` tests the image handling.
- The power button is F7, or "Power button" and "Hold power" in the Hardware
  menu. From a script: `tools/qmp.py "qom-set /machine/pmic power-click 100"`
  (milliseconds), or the bool property `power` to press and release it.
- With the guest running at the desired point, run `& ounce\snapshot-save.ps1`.
  It saves to `ounce\logs\boot.snap` and resumes the source. The next
  launcher run restores that file and waits for migration completion.
  `-Path` on save and `-Incoming` on launch select another checkpoint.
- Use the same build, kernel image, board settings and backing files when
  restoring. Semihosting reopens files at the saved offset, so keep the
  same working directory and corresponding files. The snapshot only
  contains VM state. It does not roll back NAND or SD card data. Rebuild
  stale checkpoints with a cold boot. Never commit a snapshot.

Builds and boots take seconds to a few minutes: poll for completion in short
intervals rather than waiting on long timeouts.

## Working rules

- Commit as `Malev` with no AI attribution or co-author lines.
- Commit only explicit file lists. Many files in the QEMU repo show as
  modified because of line endings; never `git add -A`.
- Never commit firmware-derived data (inventory, dumps, fs.elf, DTB,
  calibration data, RomFS images, the ADSP dump, SD card contents),
  personal paths, or build logs (`*-build.log`, `*.rc`, `kip-*.log`).
- Commit locally; push to the `fork` remotes only when asked.
- Before starting QEMU, close the one you started before (the launcher does
  this). Stop only processes you started.
