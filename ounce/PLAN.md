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
- dt (`stratosphere/dt_ounce`, program ID 0x0400000000000007, provisional) serves
  the console's own device tree from the DeviceTreeBlob BIS partition. Copy
  `DeviceTreeBlob.bin` from the NAND dump to `ounce\dtb\` (gitignored); FS serves
  it as BIS partition 35. See the command table below.
- QEMU runs virt with `t239-memmap=on`: DRAM at 0x80000000, the kernel loaded at
  0x84000000 above the firmware's DRAM carveouts, no flash/PCIe/RTC/GPIO/virtio,
  and an unimplemented-device region over 0x0-0x80000000 that logs every
  register access the firmware makes (`-d unimp`). virt's GIC and UART stay.
- With PAuth enabled at EL2 (HCR_EL2.API/APK, in the kernel and in QEMU's PSCI
  CPU start), boot2 launches the whole system: 52 processes, including am, ns,
  account, audio, es, fatal and the GPU services (gsvm, gsv1/3/4).
- bpmpmr (`stratosphere/bpmpmr_ounce`, program ID 0x0400000000000011, provisional)
  serves clkrst (the Switch 1 IClkrstManager/IClkrstSession layout, which Bus's
  proxies match), bpmpmr:i (PMIC and RTC I2C through the BPMP; reads return
  zeros so far) and placeholders for bpmpmr:m/u that log every command. This
  broke the pcv/Bus deadlock (Bus was waiting for clkrst): Bus registers gpio,
  pinmux, i2c, uart, pwm, spi and pcv registers rgltr.
- QEMU's Tegra I2C model (`hw/arm/tegra2/apb/i2c`) gained a `t239` mode with the
  MST_FIFO registers. The T239 machine has the eight MMIO I2C controllers from
  the device tree, with register-bank devices at every device-tree address. The
  BPMP-only bus (0x031a0000) is served by bpmpmr:i instead.
- dt: FindCompatibleNode takes a *list* of compatible strings and returns the
  index of the one that matched (Bus uses it to tell the main GPIO controller
  from the always-on one). Command 1 is GetNodeByPhandle (usb.gen2).
- FS serves the CalibrationBinary (PRODINFO) BIS partition from
  `ounce\dtb\CalibrationBinary.bin`, copied from the NAND dump (gitignored); it
  is readable as dumped (CAL0). Settings needs it for set:cal (ptm).
- `tools\build-data-romfs.ps1` packs every system data title in the dump (80);
  glue needs 0x040000000000080e (time zones).
- 61 processes run. Known failures:
  - usb.gen2: fatal 0x58486 after polling its USB-C PD controller (Cypress
    CYPD6228, I2C 0x08, HPI with 16-bit registers: 8 bytes at 0x0020, DEVICE_MODE
    at 0x0000, then the response register 0x007E three times). Needs a CCG model.
    eth, omm and ptm wait on usb:hs, usb:dock and usb:pm.
  - glue (time:u, ectx, bgtc): fatal 0x322bf. ssl, account, capsrv, sdb, erpt,
    sdcard and npns wait on it; nifm, nim, es and ns wait behind ssl.
  - host1x: Break with result 0. vi2, tsec and camera wait on host1x/syncpt;
    gsv1/3/4 on vi2:v.
  - nvkernel: fatal 0x1003 (os OutOfMemory). nvservices (0x19): the loader
    rejects its NPDM (0x809, InvalidMeta); am waits for nvdrv:s.
  - pcie: fatal 0xc06 (dd OutOfResource) after registering pcie and pcie:log.
  - Programs 0x...d659 and 0x...d65f are not in the dump (0x7d402).
  - gc waits for spl:gc, which our spl does not register.
- Debug PM logs failed launches and Mesosphère logs four-byte panic results.
  An opt-in fatal:u logger captured Settings' error during bring-up. The normal
  KIP leaves fatal:u available for the firmware.

### Running the userland image

From the Ozone mesosphere directory in PowerShell after building the debug modules:

    $b = 'qemu_virt_arm64_armv8a/debug'
    $kips = foreach ($k in 'sm','pm','loader','spl','fs','ncm','dt_ounce','boot_ounce') {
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
`-Debug "guest_errors,unimp,int"` also logs every exception, to logs\qemu-debug.log.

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

1. **Serve the emulated device tree.** Done for the commands pcv, Bus and USB
   use. [Public DT service reference](https://www.switchbrew.org/wiki/Switch_2%3A_DT_services).
   Layouts come from the clients' code. Node offsets are struct-block offsets
   (root 0). Results are module 28: description 1 (0x21c) when a node lookup
   finds nothing (first child, next sibling, child by path, path), description 2
   (0x41c) for a missing property or the root's parent.

   | Cmd | Request | Reply |
   |---|---|---|
   | 0 | A: path | node |
   | 4 | node | parent |
   | 5 | A: path, node | child |
   | 7 | B: s32[count], count, node | written count |
   | 9 | node | bool enabled (status absent, "okay" or "ok") |
   | 10 | A: name, node | bool |
   | 11 | A: name, node | size |
   | 12 | A: name, B: out, node, byte offset | bytes written |
   | 15 | node | interrupt count |
   | 16 | B: 12-byte entries, count, node, index | written count; entry = GIC id (SPI n + 32), flags, 0 |
   | 18 | B: addresses, B: sizes, count, node, address width, size width, index, u8 flags | written count |
   | 19, 20 | node | first child / next sibling |
   | 21 | B: path, node | (none) |
   | 24 | A: compatible, start (-1 = root) | node, status (negative ends the search) |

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
2. **Reimplement clkrst and bpmpmr.** Done for the commands Bus uses (see the
   status above). Work out their command layouts from
   the clients (Bus, pcie, host1x, ptm, usb), as for dt, and serve them from a
   new boot module. Clocks and resets on T239 go through the BPMP, so bpmpmr is
   likely the transport and clkrst a client of it. Known so far:
   - [SwitchBrew: Switch 2 BPMP services](https://switchbrew.org/wiki/Switch_2:_BPMP_services):
     bpmpmr is a KIP that talks to the BPMP firmware. bpmpmr:i command 0
     (ExecuteI2cCommands) runs I2C transfers on buses only the BPMP can reach
     (device tree `nintendo,driver = "bpmpmrq"`): a byte array of
     [u8 address][u8 dir (0 write, 1 read)][u8 len][data], batched. bpmpmr:u
     (USB) and bpmpmr:m (PTM) are undocumented.
   - Bus opens clkrst through a CMIF object and calls the manager's
     OpenSession(device code, 3), which matches the Switch 1 IClkrstManager
     ([SwitchBrew: PCV services](https://switchbrew.org/wiki/PCV_services)).
     SwitchBrew notes that on Switch 2 GetPossibleClockRates returns only the
     minimum and maximum rate. Session layouts still need confirming from the
     clients' code.
3. **Model the T239 devices the firmware waits on.** The address map and the
   I2C controllers are done (see above). Next are the devices behind them that
   the firmware checks (USB-C PD controller, PMIC, fuel gauge), then GPIO and
   RTC, in the order the firmware asks for them. The unimplemented-device log shows each register access. The Switch 2
   device names, io pool extents and DRAM carveout layout are still provisional;
   the debug kernel logs AttachDeviceAddressSpace and CreateIoPool/CreateIoRegion.
4. **Trace the next boot2 wave.** Verify service readiness for the remaining
   boot modules. Use boot logs and the fatal reporter to identify failures.
   Validate the savedata and ROMFS operations that the newly launched modules use.
5. **Complete the Ounce kernel and graphics path.** Move toward the T239 CPU,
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

### Diagnostics

- `ounce\pack-image.ps1` packs the kernel with the KIPs (`-Boot fatal_log` for
  the diagnostic boot module) and prints the image path for the launcher.
- The debug kernel can log IPC requests and replies between chosen processes
  (`TracedPairs` in `kern_k_server_session.cpp`), as raw message words.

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
The diagnostic KIP also asks the debug kernel (svcKernelDebug, 0x3C in the
descriptor) for every thread's state and call stack, then every handle table
and port, shortly after boot. A thread blocked in svcSendSyncRequest shows its
session handle in X0; the handle dump names the process holding the server end
and whether any of its threads is receiving.
Keep the normal boot KIP for testing firmware ownership of fatal:u.
