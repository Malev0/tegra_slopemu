# Switch 2 ("Ounce") research emulator: working plan

Goal: run Switch 2 firmware as close to the real system as possible. Nintendo's own
system modules run unmodified; the pieces we don't have (kernel, secure monitor, FS and
the other boot-package modules) are replaced Atmosphère-style by faithful
reimplementations (Ozone / Mesosphère / stratosphere, plus our own FS).

## Pieces and where they live

| Piece | Location | Notes |
|---|---|---|
| QEMU (machine models) | this repo (branch `slop`), built in `build\` with MSYS2 UCRT64 | Build: see "Building" below |
| Kernel (Mesosphère), stratosphere | Ozone fork, checked out next to this repo | alula's Atmosphère fork with Ounce board work. Build with `LIBNX=<libnx-ounce>/nx`; never `make install` libnx-ounce |
| Firmware 23.0.1 (decrypted userland) | `<FIRMWARE_DIR>` (local) | 90 system programs; no kernel, no boot-package modules |
| FS reference | `<FS_ELF>` (stock code) and our own FS dumps (full data + memory map), kept locally | Same build. Neither copy has RELRO |
| Module inventory | `ounce\inventory\` (generated locally, not committed) | Made by `ounce\tools\npdm_inventory.py` |

## Userland boot status

The seven initial processes are sm, pm, loader, spl, fs, ncm and boot_ounce, in that order.
FS mounts four FAT partitions from a sparse GPT image. System saves use working and
committed directories plus metadata, without the console's journal format.
The partition order follows Switch 1 and remains provisional.

NCM and LR started on both a fresh test NAND and a reused image. The latest
normal boot launched stock boot2, PCV, PSC, Bus, Settings, USB and HTC.

- SM accepts the existing and Ounce wire layouts for service registration and
  unregistration. It stores Ounce and NX registrations separately and preserves
  the existing access and ownership checks. Client lookup still uses the native
  namespace. PSC no longer closes its startup session and HTC passes its PSC wait.
- SPL sends the Ounce general commands on spl:mig. Settings can read its system
  RomFS and passes the observed SPL calls with the virtual device ID and a zero
  response to command 4, whose full meaning is still undocumented. Boot2 and
  USB got past their set:sys wait. See the
  [SPL command table](https://www.switchbrew.org/wiki/SPL_services).
- QEMU virt now accepts num-spis. The launcher sets 672 SPIs for 704 total IRQs.
  The monitor confirmed both the original 288-IRQ default and the 704-IRQ
  configuration. This clears Bus's kernel OutOfRange launch error.
- PCV, Bus and USB now wait for dt. PCIe returns kernel InvalidAddress
  (0xcc01) during process creation, before its entry point runs.
- Debug PM logs failed launches and Mesosphère logs four-byte panic results.
  An opt-in fatal:u logger captured Settings' error during bring-up. The normal
  KIP leaves fatal:u available for the firmware.

### Running the userland image

From the Ozone mesosphere directory in PowerShell after building the debug modules:

    $b = 'qemu_virt_arm64_armv8a/debug'
    $kips = foreach ($k in 'sm','pm','loader','spl','fs','ncm','boot_ounce') {
        (Resolve-Path "../stratosphere/$k/out/nintendo_ounce_arm64_armv8a/debug/$k.kip" -ErrorAction Stop).Path
    }
    python build_mesosphere.py "kernel_ldr/out/$b/kernel_ldr.bin" "kernel/out/$b/kernel.bin" "out/$b/mesosphere-kips.bin" @kips

From this repo's ounce directory, configure ounce-hostfs.cfg using the example.
Use tools/mknand/mknand.exe only on a new image path. Rebuilding a disk erases its saves.
Run tools/build-data-romfs.ps1 to pack the extracted Settings data directory into
romfs/0400000000000818.romfs. Use -DataId for additional extracted system data titles.
Rebuild the QEMU executable before running the updated launcher.
Run run-mesosphere-virt.ps1 with the default max CPU and mesosphere-kips.bin.
The cortex-a57 CPU stopped after listing the initial processes in testing.
Use only trusted inputs because the emulator enables native semihosting.

## Earlier kernel bring-up (2026-12-18)
- QEMU builds from the fork on Windows. `scripts/symlink-install-tree.py` now skips the
  `qemu-bundle` tree when Windows refuses symlinks (no Developer Mode); data files come from
  `-L pc-bios` instead.
- Mesosphère's `qemu_virt_a57_debug` target builds and **boots in QEMU**: through the kernel loader,
  MMU and KASLR relocation, core init, and in the kernel-only build stops because no initial processes
  (INI1) are packed in yet. Three fixes in the Ozone fork:
  1. `libmesosphere/.../board/qemu/virt/kern_k_memory_layout.hpp`: add the missing
     `MinimumMemoryManagerAlignmentShifts`.
  2. `mesosphere/kernel/source/arch/arm64/init/start.s`: include `kern_assembly_macros.h`
     (the EL2-to-EL1 path, only built for non-NX boards, uses `ERET_WITH_SPECULATION_BARRIER`).
  3. `mesosphere/kernel_ldr/kernel_ldr.ld`: align the end of `.data` to 8 bytes. A 1-byte
     global left `__bss_start__` odd, and the loader's 8-byte BSS clear faults with the MMU off.
     (The linker script isn't a make dependency: delete `kernel_ldr.elf` to relink.)
- Launch: `ounce\run-mesosphere-virt.ps1` (visible console window, log in `ounce\logs\`,
  QMP on 127.0.0.1:4444, `ounce\tools\qmp.py` sends monitor commands; `gdbserver tcp::1234`
  through QMP then `aarch64-none-elf-gdb` for exception registers).

## What the firmware needs (from the inventory)

- **Kernel version declared: 27.0** by every module (Switch 1 firmware 20.x declares 19.x/20.x-era values).
- **73 of 90 modules are pure software**: only system calls and IPC, no hardware. These are the
  first ones that can run unmodified once the kernel and sm/pm/loader/fs are up.
- **17 modules touch hardware**: Bus, nvservices, nvkernel, host1x, gsv1/3/4, vi2.autogen,
  tsec.autogen, usb.gen2, pcie, audio, hid, sdcard, gc, ptm.prod, pcv. The physical ranges and
  IRQs they declare are the T239 device map to model, in the locally generated inventory.
- **New system calls** beyond Switch 1's table: 0x80 (SetMemoryAttribute-like, GpuSharable;
  documented by ouncebrew) and **0x81, 0x82, 0x84, 0x85, 0x87, 0x88 (undocumented)**, used only by
  nvkernel, gsv1 and nvservices: the GPU stack. They block the GPU path, not the early boot.

## Next steps, in order

1. **Serve the emulated device tree.** Add a read-only dt TIPC service with a
   validated DTB and actual emulated devices. A libfdt-backed service is the
   proposed starting point. Preserve the distinction between a successful
   lookup with no match and an IPC failure.
   [Public DT service reference](https://www.switchbrew.org/wiki/Switch_2%3A_DT_services).
   - PCV and Bus first send command 24 with a compatible string and start
     offset -1. The reply is Result, signed node offset, then signed lookup
     status. A negative lookup status ends the search. PCV first looks for
     dlg,da9092 and Bus for nvidia,tegra239-aowake.
   - PCV follows a match with command 4 to get the parent. It then uses
     command 12 to read #nintendo,devicecode-cells. The latter takes the
     property-name input buffer, an output buffer, the node and a byte offset.
     It returns the number of bytes written.
   - Bus requests register ranges with command 18 after a match. It sends
     two output buffers and six u32 words in the order count, node,
     address width, size width, register index and flags.
2. **Separate T239 MMIO from guest RAM.** Investigate the exact PCIe capability
   rejected with 0xcc01. The current virt RAM starts at 0x40000000 and overlaps
   some of PCIe's requested T239 ranges. Build the T239 memory map and preserve
   the kernel's mapping checks. Bring up clocks, GPIO, I2C, RTC and other devices
   in the order the firmware asks for them.
3. **Trace the next boot2 wave.** Verify service readiness for the remaining
   boot modules. Use boot logs and the fatal reporter to identify failures.
   Validate the savedata and ROMFS operations that the newly launched modules use.
4. **Complete the Ounce kernel and graphics path.** Move toward the T239 CPU,
   memory and interrupt topology, implement the documented GPU memory behavior,
   and bring up host1x, the display stack and rendering. Validate a homebrew
   program and the firmware UI before declaring the emulator working.

## Building

QEMU (MSYS2 UCRT64 shell):

    cd <workspace>/tegra_slopemu_fork/build
    ../configure --target-list=aarch64-softmmu --enable-gcrypt --enable-sdl3 --enable-opengl \
      --enable-slirp --disable-werror --disable-docs --disable-gtk --disable-guest-agent --disable-tools
    ninja qemu-system-aarch64.exe

Mesosphère (devkitPro MSYS2 shell), then package with Windows Python because the devkitPro
shell has no `python`:

    cd <workspace>/Ozone/mesosphere && make -j8 qemu_virt_a57_debug
    python build_mesosphere.py kernel_ldr/out/qemu_virt_arm64_armv8a/debug/kernel_ldr.bin \
      kernel/out/qemu_virt_arm64_armv8a/debug/kernel.bin out/qemu_virt_arm64_armv8a/debug/mesosphere.bin

### Optional early fatal report logging

Use this diagnostic image if a module waits for fatal:u before the firmware
crash reporter starts. It logs the caller, Result and policy for fatal reports.
To build it, copy boot_ounce.json to a separate descriptor and add
svcCreateSession (0x40), svcAcceptSession (0x41), svcReplyAndReceive (0x43),
svcReplyAndReceiveWithUserBuffer (0x44) and svcCreateEvent (0x45) under the
existing syscalls capability. Build boot_ounce with the usual Ounce debug
settings plus these make overrides. APP_JSON must be an absolute MSYS path.

    'ATMOSPHERE_BUILD_SETTINGS=-DAMS_BUILD_FOR_DEBUGGING -DAMS_OUNCE_BOOT_FATAL_LOG'
    ATMOSPHERE_BUILD_DIR=build/fatal_log
    ATMOSPHERE_OUT_DIR=out/fatal_log
    APP_JSON=<absolute-msys-path-to-diagnostic-descriptor>

Substitute the diagnostic KIP for boot_ounce when packing a separate debug image.
Keep the normal boot KIP for testing firmware ownership of fatal:u.
