# Switch 2 ("Ounce") research emulator: working plan

Goal: run Switch 2 firmware as close to the real system as possible. Nintendo's own
system modules run unmodified; the pieces we don't have (kernel, secure monitor, FS and
the other boot-package modules) are replaced Atmosphère-style by faithful
reimplementations (Ozone / Mesosphère / stratosphere, plus our own FS).

## TOTK status (2026-12-22, latest): 30 fps, terrain complete

The game plays with moving, camera, HUD, lighting, menus, dialogue and
cutscenes, at the 30 fps it is made for in the cave and in menus. Turning the
camera and larger rooms give 17-28.

What made it fast (real pictures per second in the cave, `changed` in `T239_PERF`):

| Step | fps |
|---|---|
| Image cache, `gpu/core/images.*`: one set of host textures for targets, textures, storage images and copies | 6-7 |
| Overlapping images copy on the renderer, not through guest memory | 8 |
| Buffer cache, `gpu/core/buffers.*`: storage, vertex and index buffers stay on the renderer | 13-14 |
| Upload ring fences per MiB, not per draw | 18-20 |
| **GPU timestamps from the guest's clock**, not the host's uptime | **30** |

The game picks 20 or 30 fps by comparing GPU timestamps with CPU time, so with
the wrong clock it stayed at 20 however fast we were.
Also: translations are kept until the guest invalidates the GPU's TLB, the GPU
writes DRAM without the dirty log, and system calls, faults, exception returns
and counter reads take no BQL.

Switches: `T239_GPU_BUFFER_CACHE=0`; `T239_GPU_IMAGE_STRICT` (1: targets get
other shapes' contents too, 2: through memory only); `T239_GPU_IMAGE_LOG=1`;
`T239_GPU_DRAW_TRACE=<file>` (one record per draw or report);
`T239_GPU_DRAW_LOG=<dir>` (create `<dir>/go`: the next 2200 draws with samples
passed, clears, copies, uploads and dispatches go to `draws.txt`, with pictures
of the color targets); `T239_TRACE_WINDOWS=1`
(when window updates arrive and latch).

Save points (10 GB guest, 8 cores, card inserted), each with its storage in
`nand/`: `logs/totk.snap` (cave) and `logs/mural.snap` (mural cutscene).
Restoring takes about 20 s and comes up paused (`qmp.py cont`). A restored
machine reopens the image path saved in it, `nand/nand.img`; set
`OUNCE_RESTORE_NAND=<copy>` to use another one.

Terrain that dropped out (whole cutscenes, or a moment at camera cuts) was
**conditional rendering**, which was missing. TOTK wraps the first clear of each
target in SET_RENDER_ENABLE 0x1550 with mode 4: run if the values at the address
and 16 bytes on differ. The CPU sets the value to 1 when a target is new, the GPU
resets it to 0 after one clear. Ignoring it wiped the light buffer between the two
halves of the light pass, so scenery was lit black. `Channel::render_condition()`
now decides for draws, clears and compute. The draw log found it.

Open:
1. **New shaders stall**: the driver takes 100-250 ms to link a program that is
   not in the disk cache, and drawing waits (1.9 s for 8 of them).
2. "cannot use target" for 0xa9b96200-0xa9b97e00, and one GL error 0x502.
3. Not implemented: depth bounds, alpha test, quads, more than one viewport,
   compute programs with global memory pointers not from a constant buffer.
4. A rare boot ends in a black screen and host heap corruption (0xc0000374).
5. The cave runs at 20 fps now that the gameplay recorder works (30 without it).

6. **Video cutscenes crash**: gsv1 (video decoder) aborted with result 0xcf1b, and the
   console restarted, because NVDEC's RISC-V core never reported that it booted
   (0x465c). It now does, and `t239_nvdec.c` completes jobs. **Not tested yet**, and
   nothing is decoded: expect no picture. The first two jobs log their methods.
7. The imported save of a newer game version (data 0x49e946; the 1.0 card writes
   0x46c3c8) shows blank slots. It needs the game's update installed.

Fixed since:
- The game aborted at start when its cache key had changed (any imported save):
  fs lacked DeleteCacheStorage and GetCacheStorageSize (Ozone `game-card` branch).
- **HOME and detaching Joy-Cons froze or did nothing**: am waits for grc, grc for
  capsrv2 to stop recording, and that for the encoder, which never finished.
  `t239_nvenc.c` completes jobs with a placeholder. The status that gsv4 reads (128
  bytes, method 0x718): +4 error, +8 bits of bitstream. No video is encoded, so
  saved clips are empty.
- **Endless loading at the Nintendo Switch logo** (1 launch in 5): audio leaves a
  message queued when an ADSP mailbox is full and relies on the HSP empty
  interrupt to send it. We reset its enable off; audio never writes it. Every
  message then waited for the 5 s heartbeat. It now resets on.
- The recorder made VIC flush every render target while holding the BQL (title
  screen: 8 fps). host1x channels have their own thread, VIC drops the BQL and
  flushes only what it reads (`tegra_gpu_flush_host`): 30 fps.
- Window menu actions took no BQL: the Power button crashed QEMU.
- The log is much smaller: repeated lines are limited, and the mailbox trace goes to
  the file in `T239_APE_TRACE_HSP`.

## TOTK status (2026-12-22, later): first frames

The game shows "The Legend of Zelda", its loading icon and starts its full
renderer. What it took:
- **8 cores.** Applications run on cores 0-5, the system on 6 and 7. With our
  4, the game's worker threads spun forever. `cpu::NumCores` is 8 for qemu
  virt and the launcher passes `-smp 8`. Old snapshots need `-Cpus 4`.
  After changing it, delete the kernel's own objects: they do not follow the
  header.
- **Page table entries** (memory.cc): bit 39 of the address picks the sector
  order of GOBs (compat surfaces use the Maxwell one), bits 40 and up are the
  compression tag, and PD0 can hold a 2 MiB page itself.
- **Shaders:** jump tables whose index goes through a MOV, and opcode 0x01f
  (LOP3_SIGN, our name): the sign of a LUT of three inputs as a predicate.
  Converted Maxwell shaders use it for the overflow flag. lichii's Ampere
  front end does not have it.
Next: opcodes 0x01d and 0x18a, render target 0xc9, depth test and depth
textures, 3D/cube/array textures, textures and images in compute.
Open: one run in five stalled while loading until the debugger paused the
machine (a lost wake-up?); one ended in the audio watchdog (2153-1540: an ADSP
core did not answer for 1 s), perhaps the same cause.

## TOTK status (2026-12-22)

TOTK (Switch 1 card) launches, shows the Nintendo Switch start screen and submits its first draws. It has not shown a picture of its own yet.

Fixed on the way:
- NVENC's and NVDEC's Falcons answer, so gsv4 starts.
- gsv1 (0400000000000081) serves Switch 1 games. It needs remote memory: InfoTypes 29-32 and SVCs 0x84, 0x85, 0x87, 0x88 (0x87/0x88 are inferred from gsv1). Ozone branch `nx-compat`.
- Memory: the compatibility layer takes a fixed 3 GB and the game subtracts another 1080 MB, so 8 GB leaves a 218 MB heap and a crash. 10 GB works (`-Memory 10G`); a console has 12 GB.
- fsp-srv 22: SaveDataMetaInfo must be 8-aligned, or it is read ahead of the attribute. HOME's temporary save (type 4, space 3) was created as a bogus system save with id 0. Earlier test boots left that id 0 save in the NAND image. Ozone branch `game-card`.
- `tools/qmp.py` uses the native QMP screendump: the monitor's version holds the BQL while it waits for the GPU worker and deadlocks.

Open, in order:
1. A few seconds after the first draws QEMU stops answering. Stacks: a dma_memory_rw_relaxed worker reads unmapped memory, and memory_region_access_valid logs each access while the BQL is held. Find which engine and address (suspect the unreadable texture at 0x2f62f000), then reject unmapped ranges before the read.
2. Render targets of format 0xd6 at 0x19510000 and 0x19d80000 are refused (`threed.cc:518`), and clears of format 0xe0 (`threed.cc:1059`). Maxwell block layout is the likely cause, not confirmed.
3. Loading is slow: about 90 s from launch to the first draw. Sampled PCs were often in hid (0400000000000013) and audio (0400000000000014).
4. Then a save point with the card inserted (`.memory` file with ram_gib=10).

## Current priority

The stock HOME menu works from a clean cold boot (2026-12-21), including the
HOME button, System Settings, Album, Controllers, user page, Quick Settings,
Virtual Game Cards and the software keyboard. It also sleeps, wakes and unlocks
again, and a host gamepad works. Now: performance, first of HOME and then of
games. After that, bring our replacement modules closer to the stock ones. See
"Next steps, in order".

## Pieces and where they live

| Piece | Location | Notes |
|---|---|---|
| QEMU (machine models) | this repo (branch `slop`), built in `build\` with MSYS2 UCRT64 | Build: see "Building" below |
| Kernel (Mesosphère), stratosphere | Ozone fork, checked out next to this repo | alula's Atmosphère fork with Ounce board work. Build with `LIBNX=<libnx-ounce>/nx`; never `make install` libnx-ounce |
| Firmware 23.0.1 (decrypted userland) | `<FIRMWARE_DIR>` (local) | 90 system programs; no kernel, no boot-package modules |
| FS reference | `<FS_ELF>` (stock code) and our own FS dumps (full data + memory map), kept locally | Same build. Neither copy has RELRO |
| Module inventory | `ounce\inventory\` (generated locally, not committed) | Made by `ounce\tools\npdm_inventory.py` |

## Userland boot status

The nine initial processes are sm, pm, loader, spl, fs, ncm, dt_ounce,
bpmpmr_ounce and boot_ounce, in that order.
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
  CPU start), boot2 launches system processes including am, ns,
  account, audio, es, fatal and the GPU services (gsvm, gsv1/3/4).
- bpmpmr (`stratosphere/bpmpmr_ounce`, program ID 0x0400000000000011, provisional)
  serves clkrst (the Switch 1 IClkrstManager/IClkrstSession layout, which Bus's
  proxies match), bpmpmr:i (PMIC and RTC I2C through the BPMP), and partial
  management and user interfaces. This broke the pcv/Bus deadlock (Bus was waiting for clkrst): Bus registers gpio,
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
- The virt board now models the CCG6, GPIO, XUSB, SPI, IMU, BPMP RTC, DMA
  translation, empty PCIe ports and selected register banks. USB registers
  usb:hs, usb:dock and usb:pm. Glue registers time:u, ectx and bgtc services.
  Host1x and syncpt:s register too. Registration alone does not test the devices.
- The 4 GiB configuration has 1 GiB application, 512 MiB applet and a provisional
  256 MiB SystemNonSecure pool. SVC 0x90 uses SystemNonSecure and the system
  resource limit. The earlier 128 MiB test ran out when chat requested 128 MiB
  after nvkernel and nvservices had mapped 6 and 10 MiB. SVC 0x48 is separate.
- The loader applies the [19.0.0+ NPDM descriptor rules](https://switchbrew.org/wiki/NPDM#DescVersion).
  nvservices has DescVersion 3 and DescVersion2 19. It now launches without 0x809.
- The virt kernel implements SetGpuMemoryAttribute and exclusive GPU
  share transitions (0x80 through 0x82). Lock returns the first contiguous
  physical run from an opted-in mapping. Duplicate locks are rejected.
  Both the normal and fatal_log images reached gpuk:gsv, gpuk:drv, nvdrv:v,
  nvdrv:s and nvdrv:t. The normal run logged 71 process starts. AM passed
  nvdrv:s and later waited on caps:sc. Chat passed its allocation and waited
  on appletAE. There is no display output yet.
- Display and GPU bring-up (2026-12-19). vi2 now gets through device mapping,
  NVKMS and VIC start-up and registers disp:s, disp:omm and vic:u:
  - The virt kernel lets a device address space map IoRegister ranges that the
    owning process has locked. This cleared vi2's 0xd401.
  - NVKMS's ALLOC_DEVICE failed with "DSI connectors are unsupported!" until
    nvdisplay reported DSI0 in SYS_CAP (0x610060 bit 20; vi2's RM copies it
    into the C673 capability). A DPAUX model (0x155c0000) grants the AUX
    semaphore and times out transactions, since no sink is attached.
  - VIC (0x15340000, falcon at +0x1000) is a high-level falcon: DMA and the
    host1x boot handshake (0x1788 bit 7, 0x1094 cleared) complete without
    running its firmware.
  - nvservices runs nvgpu itself (it maps the whole GPU aperture at
    0x17000000). `t239-gpu` reports GA10F (PMC_BOOT_0 0x17e000a1; nvgpu
    accepts BOOT_0 & 0x1ff00000 == 0x17e00000). It also reports a provisional
    topology (1 GPC, 6 TPC, 3 PES, 2 LTC with 2 slices, 1 FBP, 1 HSHUB), the
    TOP device-info engine list (GR plus two LCEs) and runlist registers.
    PMU RISC-V fuses (fuse_pmu_dcs, bre_en) and a boot ROM that passes at once
    stand in for the PMU. GR broadcast writes reach each GPC and TPC.
    MMU FIFO, flush and PRI ring handshakes complete at once, and polls are
    logged after 50 reads. Register meanings come from nvgpu's ga10b headers
    (OE4T/linux-nvgpu, l4t-35.6.0).
  - FECS is high level. Starting it posts init complete in mailbox 0, and
    pushed methods get the mailbox answers nvgpu's op table waits for.
    Context image sizes are provisional.
  - GPU power-on now completes its initial callback table. FECS accepted
    init complete before the former -1. The driver rejected a zero rate from
    clkrst clock 0x40000429 when it configured the FECS watchdog. The board
    now starts that clock at a provisional 300 MHz.
  - Four ZCULL banks per GPC pass the driver's topology check. The CBC
    geometry describes a 64 KiB page across two LTCs with two slices each.
    The driver now allocates its 16 MiB compression-tag backing store.
    The virtual GPU exposes its zero-valued device identifier at reset.
  - nvservices now finishes starting and registers nvdrvdbg, nvgem:c,
    nvgem:cd, nvdrv:v, nvdrv:s and nvdrv:t; vi2 then registers vi2:v, vi2:m1
    and vi2:m2. What it took (2026-12-19):
    - GSP: hwcfg (0x110108: 64 KiB IMEM/DMEM; 0x11012c: one IMEM/DMEM port,
      DMEM tag width 8 so EMEM starts at DMEM 0x10000) and 8 KiB of EMEM
      (0x110abc). Starting it through the falcon CPUCTL (0x110100) sets the
      boot ROM result (0x11165c) and runs a stand-in for the GSP scheduler
      firmware. It posts the init message (command queue log id 0 at EMEM 0,
      message queue log id 1 at 0x1000), answers every command with a STATUS
      reply of the same unit and sequence, and answers QUERY_NO_OF_DOMAINS
      with 1. The protocol is nvgpu rel-36's (gsp_cmd.h, gsp_msg.c).
    - Falcon IMEM/DMEM ports (auto-increment) for the PMU, GSP, FECS, GPCCS
      and GPC0 GPCCS; DMEM is stored, IMEM discarded.
    - The Ampere interrupt tree at 0xb80000 (leaf, leaf enable set/clear,
      top, top enable) drives four GIC lines: nonstall SPI 67, stall SPIs 68,
      70 and 71 (nvservices' CreateInterruptEvent 100, 102 and 103). The
      GSP's vector is 0x9b. GICv2m is no longer created with t239-memmap
      (it claimed SPIs 48-111).
    - Runlist doorbell IDs 0 and 1 and two copy engines (0x022444): nvgpu
      needs an async copy engine on its own runlist (-22 otherwise).
  - Host1x syncpoints (`hw/arm/tegra2/t239_host1x`): per-VM apertures at
    0x13e40000 + n*0x10000 (n = 0 nvservices, 1 gsv1, 3 gsv3, 4 gsv4,
    5 vi2.autogen; interrupt SPI 320 + 8n). Syncpoint values and thresholds
    are shared, interrupt enable and status are per VM. CPU_INCR, INT_STATUS,
    INT_ENABLE/DISABLE, SYNCPT and INT_THRESH offsets are inferred from
    the clients' accesses. This ended gsv4's 44k-read poll.
  - The loader skips ASLR for a program when the SD card holds
    `atmosphere/config/no_aslr/<program id>`. nvservices is marked, so it
    loads at 0x8000000 and GDB breakpoints work. Attach right after
    `gdbserver` through `tools\qmp.py`.
- Boot failures cleared on 2026-12-19 (the latest normal boot: 72 starts, one
  termination, audio's):
  - FS: IDeviceOperator (SD card inserted, eMMC HS400, no game card) and the
    [S2] command 800 OpenStorageDeviceManager, IStorageDeviceManager (IsInserted
    false; OpenOperator; OpenDetectionEvent, 3, OpenDevice, OpenStorage and
    Invalidate fail with UnsupportedOperation as on the console) and
    IStorageDeviceOperator (every operation unsupported, IDs logged). The
    operator's signatures come from erpt's proxy; its buffers carry attribute
    0x45/0x46 and arrive with HIPC mode 1 (NonSecure). erpt queries device
    types 2, 3 and 4. Also SetSdCardEncryptionSeed (ignored),
    SetSdCardAccessibility/IsSdCardAccessible, DeleteSaveDataFileSystem-
    BySaveDataAttribute, OpenImageDirectoryFileSystem (/Album on User,
    /Nintendo/Album on the SD card), commands 502/503 (awaken-ready
    notifiers), GetAndClearErrorInfo and GetAndClearMemoryReportInfo (empty),
    and save data info readers (commands 60, 61, 68; ISaveDataInfoReader).
  - spl:gc 2002 (gc's first request): an output pointer buffer, three input
    pointer buffers and a u32. gc sends 0x60 bytes, a 12-byte and a 16-byte
    value with index 0 and wants 0x60 bytes back, which looks like AES-GCM
    with a secure-monitor key. The inputs are logged; the output is zeroed.
  - pcv's zero-result break was its power-off path: ptm asked bpc to shut the
    console down, pcv wrote the PMIC and aborted when the machine kept
    running. With empty TMP451 and MAX17050 registers ptm saw an empty
    battery. Both now use the Switch 1 machine's register tables
    (`hw/arm/tegra2/sensors.c`, shared with tegrax1.c). T239's MAX77986
    register bank (0x6b on 0x03190000) reports a healthy battery with no
    charger attached. Synthetic I2C checks verified its ID, status and
    writable interrupt mask. Charging and attach transitions are pending.
  - Diagnostics: sm logs each process's first connection to each service;
    the sf server logs the command ID, buffer counts and buffer modes of a
    request it rejects; the kernel logs CreateInterruptEvent calls and caps
    the "[ipc] ... server side closed" report at 64; bpmpmr collapses
    identical repeated I2C transactions (Bus polls PMIC register 0x1d).
- Debug PM logs failed launches and Mesosphère logs four-byte panic results.
  An opt-in fatal:u logger captured Settings' error during bring-up. The normal
  KIP leaves fatal:u available for the firmware.

### Display scanout and Ampere code reuse

- QEMU ramfb on the T239 board displayed two pixel-checked XRGB8888 frames
  with a padded stride. NVDisplay reads guest C67E window buffers through
  the T239 SMMU. It accepts 32-bit RGB and BGR pixels in pitch-linear and
  block-linear layouts with cropping and nearest-neighbor scaling. The
  old Tegra display engine shares the block-linear address calculation.
- The CPU compositor handles up to six windows on the first head. C67D
  assigns ownership and the viewport, C67B sets window position, and C67E
  sets content, depth and blend factors. Interlocked position and image
  submissions latch together in either order. The display looks up each
  DMA handle on its submitting channel. A pollable notifier records
  presentation after a successful latch.
- Synthetic qtest and QMP runs checked RGB/BGR scanout, padded linear and
  tiled layouts, crop and scaling, pushbuffer wrap, and window disable.
  The two-window test checks alpha, depth, clipping, interlock, ownership,
  and notifier bounds on DMA failure. Run it with
  `python ounce/tools/test_nvdisplay.py`. It needs only the QEMU build.
- The normal boot still registers nvdrv:s and vi2:v with the compositor
  enabled. Vi2 opens window and immediate channels without submitting a
  frame in the observed boot. Head 0 now generates vblank from the
  committed raster size and pixel clock. Qtest verified the vblank and
  window awaken events, interrupt masking and acknowledgment on GIC IRQ
  226. Verify that IRQ during a stock modeset. The stock HOME frame,
  vblank-aligned presentation, YUV and additional heads remain open.
- [SeriyOunce](https://github.com/ouncebrew/seriyounce) at `c8db0d47f1c8` is
  an MIT-licensed reference. Its shader translator is the smallest reuse
  boundary. A standalone .NET probe used `IGpuAccessor` to translate a
  synthetic SM80 compute shader to a 901-byte GLSL string and a 1,016-byte
  SPIR-V module. This verified translation only. QEMU has no integration
  with the translator yet.
- For Ampere command handling, start with SeriyOunce's
  `RootTableUpdater.cs`, `ComputeQmdV3.cs` and `ThreedClassState.cs` for
  root-table slots, compute queue metadata and shader addresses. Its GPU
  engine depends on Ryujinx guest memory, synchronization and graphics
  APIs. The existing Maxwell implementation in
  `hw/arm/tegra2/ahb/gpu/core` is a candidate for reusing host backend code
  once the required Ampere command subset is known.

### Running the userland image

After building the debug modules, pack them in PowerShell.

    # From the QEMU checkout, with the sibling Ozone build in place
    ./ounce/pack-image.ps1

From this repo's ounce directory, configure ounce-hostfs.cfg using the example.
Use tools/mknand/mknand.exe only on a new image path. Rebuilding a disk erases its saves.
Run tools/build-data-romfs.ps1 for the system data titles in the dump.
Rebuild the QEMU executable before running the updated launcher.
Run run-mesosphere-virt.ps1 with the default max CPU and mesosphere-kips.bin.
Use `-ShowDisplay` to open the SDL3 display while keeping the serial log.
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
- [Switch 2 SVC table](https://switchbrew.org/wiki/SVC) lists GPU attributes
  (0x80), GPU lock/unlock (0x81/0x82) and remote mapping (0x84/0x85).
  Remote memory and 0x87/0x88 still need investigation.

## Session 2026-12-19 (audio up, vi2 modeset blocked)

- Audio now finishes start-up and registers audctl. What it took:
  - System counter: Switch 2 runs CNTFRQ at 31.25 MHz (audio's code divides
    by 0x01dcd650). QEMU now runs `-cpu max,cntfrq=31250000` and the virt
    board's TicksPerSecond is 31'250'000; before this, audio's 5 s ADSP
    handshake timeout lasted about 150 ms.
  - ADSP interrupt controllers split in two: the AGIC (GIC-400, 5 CPU
    interfaces; interface 0 is the host, SPI 145) and the Cortex-A9 MPCore's
    own GIC (cbar+0x1000/+0x100), fed by AGIC interfaces 1-4 on PPI 31/28.
    The DSP's SGIR target lists use A9 numbering, which confirms the split.
  - APE HSP shared mailboxes (0x0a7b0000; SM n at +0x10000 + n*0x8000, full
    IRQ AGIC 64+n, empty 72+n). The host/DSP exchange runs on all pairs.
  - PL310 MMIO is lockless (`MemoryRegion.lockless_mmio`, honoured in
    cputlb) to speed the DSP's line-by-line L2 clean.
  - Tegra SPI: INTR_MASK (0x18c) bit 29 clear enables the RDY interrupt.
    Bus uses interrupt-driven PIO; audio's SPI requests no longer hang.
  - Realtek ALC5658 codec model (`hw/arm/tegra2/rt5658.c`, I2C 0x031c0000
    address 0x1a, 16-bit big-endian registers, VENDOR_ID 0x10ec,
    DEVICE_ID 0x6311). Audio panicked with 0x40099 without it.
  - HDA controller (`hw/arm/tegra2/t239_hda.c`, 0x03510000: IPFS, PCI config
    with a 16 KiB BAR0, HD Audio controller at +0x8000). The ADSP firmware
    brings it up and polls GCTL.CRST; the ADSP bus aliases it. No codecs
    are reported. Without it audio stopped with 0xc0e99.
- New blocker: vi2.autogen panics with 0x272 (vi, OperationFailed) when omm
  turns the backlight on. Root cause found with GDB: NVKMS SET_MODE (command 9)
  fails first. vi2's log during the modeset:
  "SetMode for dsi", "nvConstructHwModeTimingsEvo ... ModeName[1080x1920_120_Dsc]
  ... SIGNAL_DSI", then "nvDsiSetRasterSizeY:749 Fail to set entended VFP".
  The VFP control (RM ctrl 0x7302a8, Nintendo-specific) returns
  NV_ERR_INVALID_ARGUMENT because the RM's per-head OR mask (object +0x1a9c,
  head 0) is zero. vi2+0x28c800 fills that mask from the RM head state
  (head stride 0x154, display IDs at +280/+284) and is called from the worker
  at vi2+0x2a1fc0; it never runs before the modeset in our boot. Next: find
  what populates the head state on hardware (likely state read from the
  display at RM init, or a supervisor/event path the display model lacks).
- Debugging aids: vi2 is in `no_aslr` (loads at 0x8000000, as nvservices
  does, so breakpoints can hit either; gate them on arguments). The gdbstub
  keeps unattached CPU clusters running, so attach to process 3 (the main
  CPUs) with `target extended-remote`, `detach`, `attach 3`; process 2 is
  the ADSP. vi2's formatted log strings are returned by its formatter at
  vi2+0x2de080 (callers at +0x322580, +0x335e94, +0x335f5c).
  Env tracers: T239_APE_TRACE_HSP, T239_APE_TRACE_AGIC, T239_TRACE_A9TIMER,
  T239_APE_SAMPLE, T239_TRACE_CODEC, T239_TRACE_HDA,
  QEMU_ARM_TRACE_SVC_CLUSTER. `-d unimp` lines now name the accessing CPU.

## HOME startup (2026-12-20)

- Commit 98c9f5a6cd adds display supervisor interrupts, armed display
  state and the bootloader's panel mode. It also fixes BRAA and BRAB on
  BTI-guarded pages. The display regression now services all three
  supervisor stages before checking DMA and composition.
- The normal boot opens /dev/nvhost-ctrl-gpu and /dev/nvhost-as-gpu.
  HOME requests /dev/nvhost-prof-gpu and gets 0x30003. GDB verified the
  request. The nvservices open checks include the caller's device
  permissions and the debug-mode flag read from set:sys.
- An isolated boot enabled the guest's documented
  settings_debug.is_debug_mode_enabled setting. set:sys returned 1 to
  nvservices. This run reaches an earlier wait in AM command 2402.
  Continue with the live AM handler trace before making a permanent
  configuration change.
- Loader's 64 pinned-process slots returned 0xe09 during concurrent
  Overlay and crash-reporter launches. Ounce now uses 96 slots to match
  PM. PM divides the processes across two wait sets and removes each
  process from its set on exit. In the follow-up run, creport launched
  and exited and PM continued handling process events.

- omm's touchscreen check: hid:sys 1362 reads panel state through the
  NT36683 touch controller's mailbox (SPI 0x03230000 CS0). hid writes
  0x26c28 = 0, host command 0x73 at 0x25150, the reply length at 0x26c2a
  and parameters from 0x26c2b, then 0x26c28 = 1. It polls 0x26c29 for 2,
  reads the reply at 0x26c3f and sets 0x26c28 = 2. Parameters
  `00 0a 00 de b0 3f` (reply length 3) are the panel-state request; omm
  needs bits 0x98 in byte 0. `hw/arm/tegra2/t239_spi/nt36683.c` answers
  it. Without this omm panicked with 0xffaca.
- FS: fsp-srv 200 OpenDataStorageByCurrentProcess, 210
  OpenDataStorageByCurrentProcessForBatchRead and 211
  OpenDataStorageByProgramIdForBatchRead ([23.0.0+]) are implemented, as
  is IStorageForBatchRead 10 BatchRead (up to seven output buffers, one
  input buffer of s64 offsets). The program's RomFS is served from its
  data content. HOME panicked with 0x25a0b (session closed on an unknown
  command) before this. 212 and 213 are still missing.
- Kernel: HOME marks a heap buffer GpuSharable with svc 0x80
  (SetGpuMemoryAttribute), the GPU mapping adds GpuShared, then HOME calls
  SetMemoryAttribute(mask Uncached). Both GPU attribute bits (0x20, 0x40)
  are now ignored by SetMemoryAttribute's state check; it returned 0xd401
  before. A debug build logs each block when that check fails.
- Pools (qemu-virt): application 768 MiB, applet 1536 MiB. HOME needs a
  328 MiB allocation (it retried os OutOfMemory 0x1003 for 30 s) and
  Overlay's SetHeapSize(0x9a00000) failed with 0x10801 on a 512 MiB
  applet pool. The console's real split is unknown.
- HOME and Overlay now both run until NVN device init fails; each then
  takes a data abort reading +0xe0 from a null global (HOME text+0x941c24,
  global at bss 0x1250438, stored at 0x26f804 only on success).
  NVN init path in HOME: 0x26f400 resolves nvnDeviceInitialize through
  the bootstrap at 0x2d33c0, then opens the GPU device set at 0x350ac0.
  That function opens ctrl, as, dbg, prof, prof-ctx, prof-dev and tsg
  only when its flag argument bit 0 is set; HOME's caller (0x344e90)
  passes 1. HOME gets its nvdrv session from gsv3 command 0x589, not from
  sm; nvservices registers only nvdrvdbg, nvdrv:v, nvdrv:s and nvdrv:t.
  The debug kernel's IPC trace now prints the first bytes of a request's
  send buffer, which showed the opens:
  `/dev/nvhost-ctrl-gpu` fd ok, `/dev/nvhost-as-gpu` fd ok,
  `/dev/nvhost-prof-gpu` fd -1 with NvError 0x30003, decided inside
  nvservices with no IPC. nvservices' device table is at data 0x22e6f8
  (0x78 bytes per device, name pointer first); its device lookup is
  text 0x47440 and its generic open 0x107500.

### NVN device init (2026-12-20, later)

- The `/dev/nvhost-prof-gpu` failure was a symptom. NVN's device init
  core (HOME 0x2d2120) failed first, and its cleanup path (0x2bfab0 ->
  destructor 0x2ed140) opens the profiler. The real failure was
  0x30db30, which looks up NVN's built-in microcode by GPU architecture
  (0x2f2260 accepts only 0x808, SM 8.8). The architecture comes from
  nvgpu's GPU characteristics, which nvservices reads from
  `gr_gpc0_tpc0_sm_arch` (0x504330: warp count 7:0, SPA version 19:8,
  SM version 31:20; decode at nvservices 0x9e870). The model returned 0.
  `t239-gpu` now resets it to SM/SPA 0x808 with 48 warps (warp count
  provisional). GDB confirmed arch 0x808 and a successful init, with no
  prof-gpu open.
- nvservices' open check, for reference (text 0x487b8): after the name
  match, the device's class mask (table entry +0x70: 1 normal, 2
  dbg/prof/prof-ctx/prof-dev, 4 nvs, 0 ctrl) must be a subset of the
  client's mask, and class 2 also needs the set:sys debug-mode flag
  (bss 0x966000, read once at 0x46a00 and made read-only). Its errno
  table maps -EBADF and -ENFILE to 0x30003. The device table is at data
  0x22e6f8. Retail consoles do not need debug mode for HOME.
- HOME's 0x350ac0 only builds device path strings; HOME's open() is
  0x1f3370, dispatching by path at 0x1f3cb0.
- NVN queue init (HOME 0x2e1d80 -> 0x2edcc0 -> channel create 0x330100)
  then failed with NvError 0x3000F: the channel ioctl ALLOC_OBJ_CTX
  (0xC0104809) returned ETIMEDOUT while nvgpu built the golden context.
  nvgpu writes `gr_fe_pwr_mode` (0x404170) = 0x12 (force on, REQ=SEND)
  and polls for REQ (bit 4) to read DONE. The model now completes the
  request at once. FECS then gets bind_pointer and wfi_golden_save,
  channel creation returns 0, and HOME and Overlay no longer panic.
- Tracing nvgpu ioctl errors: nvservices calls each device's ioctl
  handler at 0x48f30/0x493f8/0x498b8 (command in w1) and maps the
  returned errno at 0x48f34/0x493fc/0x498bc. Gate GDB breakpoints there
  on the instruction word, since HOME also runs at 0x8000000.
- GDB: HOME (0400000000001000) can be put in `no_aslr`. vi2 also loads
  at 0x8000000 and its code is executed at the same addresses, so take
  vi2 out of `no_aslr` while tracing HOME. QEMU's `-s` (launcher
  `-Extra '-s'`) opens the gdbstub at boot; detach from process 2, then
  `attach 3`.

### GPU channel execution (2026-12-20, evening)

- Runlists: nvgpu hands runlists to the GSP scheduler, not to the runlist
  submit registers. GSP command unit 0x11 (size 72) is a runlist update:
  +0x08 domain id, +0x0c runlist id, +0x10 entry count, +0x18/+0x1c base
  (guest physical; the GPU has no SMMU stream here). Units 0x05/0x07 are
  domain add/update (nvgpu gsp_cmd.h numbering differs past 0x0f).
- Runlist entries are 16 bytes: TSG header (word0 bit 0 = 1), then channel
  entries: USERD = word0 & ~0xff | word1 << 32, chid = word2 & 0xfff,
  instance block = word2 & ~0xfff | word3 << 32. RAMFC word 18/19 hold the
  GPFIFO base and log2 entries; word 128/129 the PDB (bit 10 = ver2 page
  tables). USERD word 34/35 are GP_GET/GP_PUT.
- The usermode doorbell (BAR0 0xbb0090) carries the chid. t239-gpu now finds
  the channel in the recorded runlists, runs [GP_GET, GP_PUT) through the
  Switch 1 GPU core on a worker thread and writes GP_GET back to USERD.
  The core gained the GA10B ver2 5-level GMMU walk, the C76F host methods
  (SEM_ADDR/PAYLOAD/EXECUTE, WFI, MEM_OP no-ops), Ampere class ids
  (C797 3D, C7C0 compute, C7B5 copy) and a Turing+ (TU104, 96-bit) MME
  interpreter with MME DMA (mme_tu104.cc, ported from Seriyounce/Mesa).
  GR channels without a SET_OBJECT on subchannel 4 get the copy class there.
- GPU semaphore releases to guest physical 0x60000000 + n * 0x10000 are the
  host1x syncpoint shim (syncpoint n): t239-host1x maps that window; a write
  increments the syncpoint, a read returns it. HOME's queue fences use
  syncpoints 165-168.
- Env switches: T239_GPU_TRACE=1 (method trace), T239_TRACE_GSP=1 (GSP
  command payloads), T239_GPU_GL=1 (initialise the GL renderer),
  T239_GPU_SHADER_DUMP=<dir>.
- Thread dumps: `-Boot dump150` (stratosphere/boot_ounce built with
  -DAMS_OUNCE_BOOT_FATAL_LOG -DAMS_OUNCE_BOOT_THREAD_DUMP_ONLY
  -DAMS_OUNCE_BOOT_THREAD_DUMP_DELAY=150, ATMOSPHERE_BUILD_DIR=build/dump150,
  ATMOSPHERE_OUT_DIR=out/dump150, APP_JSON=build/fatal_log_desc/boot_ounce.json)
  dumps every thread, call stack and handle 150 s after boot. Calling the
  kernel's dump functions from GDB hangs; use this instead.
- chat:sa: chat (040000000000004a) dispatches CUDA kernels on compute
  channels 144-147 as inline QMD v3 launches (C7C0 0x318-0x41c). compute.cc
  now handles the QMD v3 schedule/dependence/release protocol and report
  semaphores (ported from Seriyounce); kernels are logged and their code is
  dumped with T239_GPU_SHADER_DUMP but not executed. chat then registers
  chat:sa/chat:a and HOME continues.
- Kernel KEvent slab: 900 (a Switch 1 value) ran out once chat started; chat
  and Bus aborted with 0x1a03 (svcCreateEvent LimitReached) and audio, pcv,
  ptm and vi2 followed. SlabCountKEvent is now 2700.
- Display: head RG release semaphores (C67D 0x21ac/0x21cc/0x21ec, eight per
  head) are released every vblank; vi2's (ctxdma 0x34, continuous) targets
  the syncpoint shim and is the vblank syncpoint (4). vi2 also drives
  mipi-cal (0x03990000) open-loop, polls DP AUX (no sink) and an SPI device
  at 0x03210000 CS0 ("Not supported." in its log), and resets 0x40000448.
- Current blocker: HOME's main thread waits for a frame job on its job
  system (event array at obj+776, dispatch 0x67a400, consumer thread at
  0x66cf80) whose worker waits for syncpoint 197 (threshold armed by gsv3);
  ch150 also acquires syncpoints 197 and 198 (GPU VA 0xc000c50000/c60000 =
  shim). vi2 sets 198 itself; 197 is never released. vi2 never flips a
  window: it composes with the VIC (it registers vic:u and syncpt:s; the
  VIC at 0x15340000 is only a Falcon stub) and arms syncpoint 176 >= 19
  right after setting 193 = 19 (vi2+0xc1400 sets a syncpoint through a
  descriptor table; the threshold call chain is vi2+0xde4c8 -> 0x48754 ->
  0x1789e0 -> 0x16a94c -> 0x16b5f8 -> 0xb7ae4 -> 0x1c430).
  The GSP scheduler now produces 176 as described below. That separate
  fence does not complete HOME's wait on 197.
- Host1x trace: T239_TRACE_HOST1X=1 logs threshold, enable, CPU increment
  and syncpoint writes with the caller's LR.

## Snapshot and display handoff

- The saved stream and a fresh QEMU instance had the same six RAM blocks
  and sizes. The Windows file channel opened snapshots in text mode.
  Writing expanded LF to CRLF and reading stopped at a Ctrl-Z byte.
  Open file channels in binary mode. Take a fresh checkpoint with the
  updated build because the original also lacked semihosting and GPU
  migration lengths.
- Guest file descriptors now include their count. The GPU state describes
  the sizes of its sparse registers, Falcon memory and core state. The
  Cortex-A9 PMU restores its exact saved raw event counter. The migration
  completion callback relies on the generic bottom half to release its
  reference to the migration object.
- A separate QEMU process restored the late-boot state, with syncpoint 176
  still at zero and threshold 19. After resume, syncpoint 4 advanced with
  display vblank. A later checkpoint also restored the GSP scheduler
  binding and resumed with syncpoints 176 and 193 both at 115.
  The launcher now waits for the actual migration result,
  or for a guest log marker on a cold boot. See PROJECT.md for the default
  checkpoint location and cold boot command.
- In a diagnostic restore, incrementing 176 to its threshold woke vi2
  and led to more window pushbuffer submissions. It left 197/198 at zero
  and produced no HOME image. This confirms the 176 interrupt path;
  the scheduler trace below identifies the actual source of 176.
- vi2 opens /dev/nvhost-nvs-gpu and sends ioctl 0xc008060e with
  syncpoints 193 (request) and 176 (completion). nvservices forwards it
  as a 36-byte GSP command, unit 0x10. The 64-bit addresses at +0x0c and
  +0x1c resolve through the GPU BAR2 instance's GA10B page tables to
  the host1x shim (0x60c10000 and 0x60b00000 in this boot).
  The GSP model now services that pair on a 1 ms virtual timer after
  queued GPU work drains. It advances the completion through shim
  increments and saves the binding and timer in VMState. The normal
  boot advanced 176 to 115 without a diagnostic write. A synthetic
  test exercises two requests using different mapped syncpoints.
- The vi2 and HOME ASLR overrides and the vi2 logging patch were moved
  out of the active SD config. The stock boot test ran with host1x and
  GPU trace switches off.
- The C67E updates from vi2 program semaphore handles 0x16, 0x1f and 0x28.
  Their context DMA resolves to syncpoints 1, 2 and 3 respectively.
  NVDisplay now releases these semaphores after presenting the matching
  window update, including window/immediate interlock. The observed
  commands set skip-acquire. Other acquire modes still need a wait path.
  The synthetic display test covers 64-bit payloads and DMA bounds.

- vi2 also polled PDISP 0x616364 until its raster update request cleared
  bit 31. NVDisplay now clears the request at head 0 vblank. In a
  restored run, the register changed from 0xc7980000 to 0x47980000 and
  the scheduler completed more requests, bringing 176 and 193 to 483.
  The synthetic display test checks that the pending bit clears at the
  frame boundary. Changes to the raster timing itself are still unmodeled.
- In that restored run, HOME submitted work on ch150 and chat registered
  chat:a and chat:sa. Syncpoints 197 and 198 stayed at zero, and the
  screen capture still showed QEMU's default display. The active
  default checkpoint is the tested GSP-enabled boot checkpoint, taken
  before the raster request completed.

### Display power cycling and the 197 fence (2026-12-20, late)

- MIPI pad calibration (0x03990000, vi2): `hw/arm/tegra2/t239_mipical.c`.
  vi2 starts a calibration with 0x20 bit 0, polls 0x28 while bit 0
  (active) is set, then requires bit 16 (done) and writes the status
  back (vi2+0x2ad25c..0x2ad3f4); otherwise the modeset returns 0xffff.
  The model completes at once with status 0x10000 (W1C).
  T239_TRACE_MIPICAL=1 logs accesses with the caller's LR.
- The display is still powered on and off about every 1.4 s. omm (kernel
  IPC trace `{ "omm", nullptr }`) drives it: hid:sys 1320
  (WakeTouchScreenUp), vi2 0x20f/0x211/0x214 (attach screens and
  planes), then hid:sys 1362 (the NT36683 panel-state request), 1351 and
  1352 (returns 1), then vi2 101 and 0x210 (detach), and display clocks
  off. 1350-1352 are undocumented [S2] commands. vi2 prints "Not
  supported." (vi2+0x2ffb3c, after 0x32fe00 returns true) on each pass.
- Windows: every vi2 window update in the boot carries no surface handle
  (null image), so the compositor shows nothing. vi2 never submits a
  VIC or host1x channel job.
- Syncpoint 197 (HOME's buffer release fence; ch150 acquires 197 >= n
  for frame n; gsv3 arms the CPU wait): vi2 sets it through vi2+0xb72c0
  only rarely (seen only while the slow thread dump stalled the system),
  so HOME renders a frame every few minutes at best. 198 is set by
  vi2+0xc1400. A host1x `debug-incr` QOM property increments a syncpoint
  from QMP (`qom-set /machine/host1x-sync debug-incr 197`).
- NVDisplay logs each window semaphore release and compositor decision.
  vi2's window semaphores 0x16/0x1f/0x28 resolve to syncpoints 1-3 with
  payload equal to the count, consistent with dedicated syncpoints.
- vi2 releases 197/198 from a work queue (vi2+0xe2420 pops items from
  [obj+0x28], stops at an item whose byte +0x78 is 1, and e24c0 signals
  the item's syncpoint through the c1400 setter). An item names its
  syncpoint as ~id at item-0xd0+0xc and carries a 1920x1080 size. In a
  normal cold boot only 198 = 1 is ever released; 197 stays 0 and HOME
  (ch150, acquires 197 >= n and 198 >= n per frame) never renders.
  In a run with GDB breakpoints on vi2's c1400/c15d0 (stalling vi2 at
  every 193/195 syncpoint write) 197 and 198 advanced together and HOME
  rendered ~139 frames, still without any window surface reaching the
  display. Periodic whole-VM stalls (QMP stop/cont, 30 ms) did not
  reproduce it, so it is an ordering race inside vi2, not guest time.
- omm cycle in full: hid:sys 1321 (PutTouchScreenToSleep), vi2 0x334/
  0x335 "opmode" key reads (values 5, 6, 7 increase per cycle), sm
  GetService "ins:r", psc, hid:sys 1320 (wake), vi2 CMIF 100, hid:sys
  1362, 1351, 1352 (returns true), vi2 CMIF 101, then detach (0x210,
  0x212) and attach (0x20f, 0x211, 0x214) of screen0-2, rtc0-2,
  player0-3 to disp@0-2. Forcing 1352 to false makes omm poll it
  forever (81k calls), so true is the expected answer; the cycle's
  trigger is elsewhere (the "opmode" event or ins:r).
- Queue items (no_aslr vi2 heap, stable addresses): A = 0x8462088,
  B = 0x8462348. Both are enqueued from vi2+0xe1d4c (via 0xf984c,
  0xf9f3c, 0xf1450, 0xeb664) with byte +0x78 = 1. A is completed from
  vi2's main loop (0xdcb0c -> 0xe36a0 -> 0xe43b0 -> 0xe5308 -> 0xe27ec
  clears it) and releases 198 = 1; B never completes, so 197 stays 0.
  vi2's own host1x waits (VM5 thresholds) are only on 176 and 4.
- Pumping 197 from QMP (`/tmp`-style qom-set loop, 4 per second) in a
  cold boot lets HOME run: gsv3 arms 198 thresholds up to 28 and the GPU
  increments 167 per frame (HOME's render-done fence; gsv3 waits on it).
  The GPU model does not block on unsatisfied acquires; it logs them.
  vi2 never waits on 167 and the windows stay empty, so vi2 is not
  consuming HOME's layer at all.
- Kernel IPC trace now also logs every client of the psc process
  (TracedPairs `{ nullptr, "psc" }`; psc hosts ovln, srepo, ins:r/s,
  psc:c/m/l). In 4.5 minutes ptm.prod (pid 102) sent psc 9,843
  requests, by far the most: 267 identical groups of cmds 0-6 with
  float/int values (100.0, 99.67, 2, 1, 0, 0x99: battery state) and
  2,647 pairs of cmd 1/cmd 0. omm reopens ins:r about once per display
  cycle (485 times). Next: decode ptm's session (ins:s signalling?) and
  check whether ptm's charger/battery state flaps, which would explain
  omm's wake/sleep-style display cycle.
- `logs/home-stuck.snap` (not committed) holds the stuck state.
  (Superseded: restores were frozen, not missing GPU state; see below.)
- GDB: use `set remotetimeout 60` before `target extended-remote`, or a
  late attach fails with "Remote replied unexpectedly to
  'vMustReplyEmpty'". gdb threads are vCPUs, not guest processes; memory
  reads use the current vCPU's page tables, so stop inside vi2 code
  first.
- The VM-state default checkpoint predates these changes' benefit:
  restored runs did not reproduce the late 197/198 activity.

### Display cycle root cause and working snapshots (2026-12-20, night)

- **omm's display cycle is the panel error line.** omm's display thread
  (multiwait dispatcher at omm+0x34140, handler omm+0x3d5b0) turns the
  panel on via vi2 CMIF 100 (omm+0x3ce04, stub 0x22e20) and off via 101
  (omm+0x3cc9c, stub 0x22e30). Right before every off, a GPIO on pad 88
  of the main controller (port 11 pin 0, device code 0x34000402, a display
  device) is armed as a level-high interrupt (config 0x55). Our GPIO pins
  default high, so it fired at once and omm cycled the panel. With pad 88
  held low (now the board default: t239-gpio "low-pins" property, set to
  [88] for the main controller in virt.c) the panel is
  turned on once and stays on; the 0x55 interrupt stays armed. Pad 29
  (0x34000033, both edges) is armed while the panel is on and is fine
  high.
- `T239_TRACE_GPIO=1` logs pad config changes; `T239_TRACE_NT36683=1`
  logs every touch controller transfer. Touch init (hid) succeeds.
- **Snapshot restores were frozen.** After `-Incoming`, every CPU slept in
  WFI forever: CNTP_CTL showed the timer fired (ISTATUS=1, unmasked) but
  the GIC's PPI 30 level was 0, because nothing re-drives the generic
  timer outputs after a load. virt.c now recomputes all generic timers of
  every ARM CPU when the VM starts running (`arm_gt_*_cb`). Restores now
  run: restored `logs/home-pad88.snap`, pumping 197 advances HOME's 167
  exactly as in the live VM (4 -> 35). Restore takes seconds; use
  snapshots for experiments. A snapshot holds the kernel in guest RAM,
  so kernel changes still need a cold boot and a new snapshot; keep the
  same `T239_GPIO_LOW` env when restoring.
- Tools: `tools/waitfor.py` replaces fixed sleeps: `log REGEX` (e.g.
  `log 'name=Overlay'`: HOME is up; resumes a paused VM), `sync IDS
  --stable S | --min V`, `file PATH REGEX` (gdb output); each with a cap.
- Tools: `tools/quicktest.py` runs a restored VM through cont / syncpoint
  readout / 197 pumping / screenshot (PPM->PNG, non-black count) / log
  grep in one command. host1x QOM `debug-dump` logs every armed wait.
  Debug traces are env-gated: T239_TRACE_WINSEM, T239_TRACE_WINMETH,
  T239_TRACE_WINDOWS (nvdisplay), T239_TRACE_NT36683, T239_TRACE_GPIO,
  T239_TRACE_HOST1X. Migration audit of nvdisplay, mipical, gpio,
  nt36683/spi, falcon, dpaux: no gaps; load-time validation added.
- GDB: Switch 2 .text is execute-only, so `*(unsigned*)pc` conditions
  fail ("Cannot access memory") and gdb stops on every such error. Gate
  breakpoints on `$TTBR0_EL1` instead (vi2 was 0x86035000 in
  `home-vi2trace.snap`). Data reads work.
- A cold boot with `-Extra '-s'` once stopped in "paused" state mid-boot
  (cause unknown); `python tools/qmp.py c` resumed it.
- With the panel stable, HOME still waits on 197/198 (both 0) and vi2's
  release queue (vi2+0xe2440) is never processed. vi2 IPC trace
  (`TracedPairs` vi2 both directions, `logs/home-vi2trace.snap`): HOME's
  frames do not go through IPC; gsv3/gsv4 make only a few setup calls to
  vi2 (new-style SF headers), so frames are handed over in shared memory
  and events.
- **What HOME waits for.** gsv3 (HOME's graphics proxy, 0400000000000083)
  CPU-waits on 197 every few frames and on 198 (host1x thresholds armed
  from vm3). One manual 197 increment lets HOME render ~5 frames (167);
  with 197 pumped HOME stops again at ~35 frames, waiting on 198. Once
  frames flow, vi2 commits them (vi2+0xe15c0, called from 0xf9848 with
  a frame number) and queues a release item; vi2 is the only expected
  releaser of 197/198, via its release queue (vi2+0xe2420/0xe24c0).
- **Why releases never happen.** A queue item (e.g. disp+0x1a8 in the
  display object 0x845a8a8) has a waiter at item+0x30 whose callback
  vi2+0xe27c0 clears the item flag (+0x78). The waiter is fired by
  vi2+0x111bd0 when a countdown (slot {enabled, event id, count}, e.g.
  disp+0x2a0/0x2a4/0x2a8) reaches 0 for a matching event id. 111bd0 is
  only called from vi2+0x10af00 (head <= 7, nonzero event id, head
  object state +0x33f8 == 2), which is message type 0xda (tag
  0x2000000da, two words: head, event) of the handler vi2+0x106d80,
  reached from the IPC command handler vi2+0xfa7e0 (new-style message
  header in TLS, cmd 0x10..0x93 or 0xf7). Neither 0xfa7e0 nor 0x106d80
  is ever called, while frames flow or not, so the per-head display
  event messages that count down releases never arrive. No real host1x
  waits are armed (all thresholds 0x40000000).
- Per frame vi2 programs HOME's windows 1 and 2 with ISO ctxdma 0 (no
  surface) and releases their semaphores (ctl 0x800, payload
  incrementing); window 0 holds one all-zero 1080x1920 buffer (handle
  0x42). No VIC jobs and no host1x channel work are submitted, so vi2
  is not compositing HOME's frames either.
- RTTI (vi2 data 0x411000, rodata 0x365000; typeinfo name at +8):
  vi2+0xfa7e0 is `IVirtualDisplayUserQuickSession` (vi2:v; gsv1/3/4 open
  vi2:v and send cmds 0x10, 0x11, 0x75, 0x7f at setup), vi2+0x106d60 is
  `IGrvisorSession` ("Grvisor" = the gsv graphics supervisor), whose
  message 0xda (head, event) drives the release countdown. So the per-
  head events are expected from a gsv process over IGrvisorSession
  (gsv3 sent cmd 0x13d once at setup, likely the session open); they
  never come. gsvm (pid 98) registers gsv:m/sv/t but opens nothing via
  sm; am opens gsv:m, pid 118 gsv:s3, pids 124/140 gsv:s4.
- Correction: 106bb0 (-> 106d80) is reached only from the vi2:v quick-
  session handler fa7e0 for message 0xf7 (not 0x10..0x93), and nobody
  sends 0xf7. gsv3 builds the 2-word 0xda (head, event) message only in
  gsv3+0x46a90, called from its UserSession handler (gsv3+0x428a0, RTTI
  `gsv3 ... UserSessionDispatcher`, cmds 0x13d..0x197) for cmds 0x141,
  0x148 and 0x14a. HOME (System) sends 0x141 once at setup (args 0x40000,
  3; reply copies a handle, probably an event HOME then waits on) and
  never 0x148/0x14a (HOME stubs at home+0x216320 / 0x216520, wrappers
  0x216270 / 0x216470). gsv3's 0x428a0 is never entered while frames
  flow (gdb, gsv3 no_aslr at 0x8000000).
- Syncpoint roles (T239_TRACE_HOST1X on `home-gsv3fixed.snap`): gsv3
  (vm3, lr gsv3+0x1c2e0) arms 167 = N+1 per frame (HOME render done) and
  198 = 1, 2, 3, ... with a timeout (re-parked to 0x40000000 right away),
  so 198 looks like a vblank counter it paces on; nothing increments it.
  Every VM's ISR parks a threshold at 0x40000000 after it fires (global
  thresholds; fine while one waiter at a time). Pumping 197 and 198
  together still leaves HOME at 35 frames: the stall is not a syncpoint.
- RG release semaphore 0 (ctl 0x400 continuous, ctxdma 0x34 ->
  0xe2c90000) is written every vblank; it lands in memory, not on the
  syncpoint shim.
- In `home-gsv3fixed.snap`, frames flowing (197 pumped) produce no window
  method writes at all (T239_TRACE_WINMETH): vi2 does not flip HOME's
  layers in this boot; only window 0 (all-zero) is composed.
- gsv3 no_aslr added (SD `no_aslr/0400000000000083`); snapshot
  `logs/home-gsv3fixed.snap` (gsv3 IPC-trace kernel, gsv3/vi2/omm at
  0x8000000; vi2 svc SignalEvent stub 0x8000368 never hit, gsv3's
  0x8000160 hit from gsv3+0xe1c90 / 0xe3880).
- **Head interrupts (fixed in the model).** vi2 enables FE_INTR_EN_HEAD0 =
  0x003f0078 (EVT_STAT_HEAD_TIMING bits 3-6: VACTIVE_SPACE_VBLANK, RG_STALL,
  RG_LINE_A/B), not VBLANK (bit 2), so it never took a display interrupt.
  vblank_tick now raises bits 2, 3, 5 and 6 (HEAD_FRAME_EVENTS) and
  update_irq routes all of them; vi2 now acks them every frame and signals
  an event per frame (vi2+0x2a3c3c). HOME still stops at 35 frames.
- **What HOME waits for.** Kernel `[evt]` logs (debug-only additions in
  kern_svc_event.cpp / kern_svc_synchronization.cpp) and gdb with HOME at
  0x8000000 (no_aslr 0400000000001000): HOME's main thread blocks on a
  condvar that its poller thread (home+0x66cee0 / 0x667a30) signals after
  popping 0xe8-byte messages from adraw (pid 118, 0400000000000072, cmd 2
  returns the event; pop = CMIF request with a 0xe8 out buffer). adraw
  signals that event (adraw+0x2c2b8, handle 0x1f006f) until HOME's 16th
  present, then stops; adraw keeps signalling two other events.
- HOME's GPU channel (ch150) blocks on semaphore acquires at GPU VA
  0xc000c50000 / 0xc000c60000 = host1x syncpoint shim 197 / 198 (`gpu:
  ch150: ... semaphore acquire ... not satisfied`): 197/198 are buffer
  release fences that the display path should increment. In
  `home-evt.snap` vi2 programs no window methods at all while HOME
  renders, so nothing is shown and nothing is released.
- gdb tips: several no_aslr processes share 0x8000000, so use `hbreak`
  (software breakpoints get written into whichever process is current).
  Attach with `add-inferior` / `inferior 2` / `attach 3` (a bare
  `detach` then `attach 3` silently ends the batch). A gdb killed by
  `timeout` leaves the stub unusable: restart QEMU.
- Snapshots: `home-evt.snap` (gsv3, vi2, omm, HOME, adraw at 0x8000000;
  kernel with [evt] logs and System/adraw IPC trace incl. translated reply
  handles `<=`). Older: home-gsv3fixed, home-homefixed, home-systrace,
  home-adraw.
- **SM 8.x shaders now translate and HOME draws (first pixels).** The
  vendored recompiler has an SM 8.x frontend (`frontend/sm80`: decoder
  table, CFG builder into the Maxwell `Flow::CFG`, translator to yuzu IR;
  uniform registers UR0-UR62 / UP0-UP6 are extra IR regs/preds, see
  `sm80/instruction.h`). shader.cc picks it when pipeline words 5/6 are set
  (`read_program_sm80` finds the end marker, BRA to itself, from 0x80);
  compute.cc translates QMD programs (`ShaderCache::get_compute`) and runs
  them as GL compute shaders (UBOs from the QMD cbufs, SSBOs tracked as in
  3D, written ones copied back). Results:
  - Snapshot `home-evt.snap`: all 3 HOME pipelines translate; 318180
    non-black pixels (the console-with-Joy-Cons image, grey, with some
    striping). Cold boot: 318077, 56 compute programs translate, 77 of 85
    launched (channel, program) pairs run.
  - The draws produced nothing until `gather_vertex_streams` learned the
    Ampere vertex stream size (SET_VERTEX_STREAM_SIZE at word 0x180, 2 words
    per stream; the 0x7c0 limit registers stay zero).
  - Still failing: LDGSTS (0xfae, async global-to-shared copy, encoding
    unknown) and HMMA (0x23c, tensor cores) in 17 compute programs; compute
    textures/images are not gathered (none seen yet); many compute SSBO
    descriptors track to cbuf words that are not addresses ("cannot read
    storage buffer at 0x1"), so those buffers read as zero.
  - Debug knobs: `T239_GPU_DRAW_LOG=<dir>` (see the top), `T239_GPU_DRAW_DUMP=<dir>` (first 8 draws' inputs).
    The shader dump dir now also gets raw SM 8.x code (`<key>.p<N>.sm80`,
    p6 = compute) and compute GLSL (`<key>.comp`).
- **Earlier: no pixels could be produced: shaders are SM8x (Ampere), the GPU
  model only translated Maxwell.** Findings, in order:
  - The GL renderer is opt-in: run with `T239_GPU_GL=1` (log line
    `gpu: renderer NVIDIA ... (WGL)`). Without it draws are dropped.
  - Ampere 3D programs are at an absolute address, pipeline words 5/6
    (SET_PIPELINE_PROGRAM_ADDRESS_A/B, `(A & 0xff) << 32 | B`), not program
    region + offset (word 1). shader.cc `program_location()` now handles
    both (seriyounce ThreedClassState.ShaderState.PackProgramAddress).
  - Even so `read_program` fails: it looks for the Maxwell self-branch and
    the code is SM80 (128-bit instructions, 0x80-byte header). The vendored
    yuzu recompiler is Maxwell-only, so neither HOME's draws (ch150) nor
    the compute passes (ch144-146, `QMD launch ... (not ...)`) can run.
    seriyounce has an SM80 frontend in C#
    (`src/Ryujinx.Graphics.Shader/Decoders/Sm80`, `Instructions/Sm80`,
    ~3.5k lines; `TranslationFlags.Sm80`, header 0x80). Porting it to the
    vendored yuzu IR is the path to visible pixels.
  - Display: the model copied a window's pixels only on UPDATE; it now
    re-reads the shown surface every 6 frames (`refresh_windows`), as
    scanout does. Window 0 scans ctxdma 0x3e/0x42 (block-linear 1080x1920
    format 0xd5 at 0xe2df4000+) which stays all zero: whatever renders the
    composited frame (likely the compute passes) never ran.
  - `T239_GPU_RT_LOG=1` logs each distinct render target (VA, PA, size).
- **HOME renders (SM80 frontend landed, commit 981d9d9fa8).** Cold boot
  with `T239_GPU_GL=1` shows HOME's intro scene (console + Joy-Cons,
  ~318k non-black pixels), then freezes after 35 frames (167=0x23).
  Snapshot: `logs/home-gpu.snap`. Desktop `Sw2SS.bat` (user's) takes a
  landscape screenshot of the running session through QMP.
- **Stall state (home-gpu.snap / kernel [mw]/[sig] logs).** The whole system
  is idle: HOME waits on adraw's event, adraw's main multiwait (adraw+0x398c,
  12 handles: 3 KReadableEvents nobody ever signals, 2 KServerPorts, 7
  KServerSessions) gets no requests, and the only traffic is adraw polling
  vi2 with message 0xe4 every ~0.5 s (vi2 handler 0xebae0 -> 0xf0c60 returns
  display state word [disp+208] = 0x80000000 when state ([+0x7620]) is 2).
  adraw's broadcaster (adraw+0x2c1e0: subscriber list stride 0x50, entry
  +16 armed, +17 disabled, +64 kind 2 = event handle +48) is not called at
  all after the stall. With heavy kernel logging one boot stalled at frame 4.
- **Next steps, in order:**
  1. Find what makes adraw broadcast (callers 0x2a060, 0x2baa0, 0x2c3e0) and
     which input stops: break on those in a pre-stall snapshot (save one
     ~10 frames into HOME) and compare with the stalled state.
  2. Check whether the 17 untranslated compute programs (LDGSTS 0xfae,
     HMMA 0x23c) or zeroed compute storage buffers (`cannot read storage
     buffer at 0x1`, NVN compute cbuf layout) feed the stall: e.g. a
     compositor waiting for a compute result written to memory.
  3. Image quality: grey colours and stripes at surface edges (block-linear
     detile of the scanout or render-target writeback; format 0xd5/0xd6).
  4. Show the display landscape (panel is portrait 1080x1920).
- Next: identify which service/session fa7e0 serves (find its vtable
  owner; the service is one vi2 registers, or an internal session) and
  which client should send the per-head event messages (likely a
  display-event producer such as an nvdisplay interrupt thread, the GSP,
  or another sysmodule). The kernel IPC trace (vi2 both directions) is
  in `home-vi2trace.snap`'s kernel.

### HOME release queue and GSP interrupt routing

- A cold run reaches Overlay in 17 to 18 seconds with OpenGL enabled and a
  targeted trace reaches the first real wait on syncpoint 197 at about 25
  seconds. HOME's render counter is allocated dynamically (167 or 168 in
  these runs) and stops at 4. Syncpoints 197 and 198 remain zero.
- The stalled snapshot gives the same result. Advancing 198 alone leaves the
  render counter at 4. Advancing 197 once delivers an adraw layer notification
  and lets HOME reach 5. adraw is active before both injections and vi2 still
  receives frame events. That single release reproduces the queue stall on the
  following frame.
- vi2 accepts four HOME display commits in the cold trace. Both display
  objects have queued release items whose +0x78 byte stays set, and the
  callback at vi2+0xe27c0 which clears the byte is never reached. The
  IGrvisorSession countdown at vi2+0x111bd0 is also never called in that run.
  The active display job or callback still holding the release reference
  needs to be identified.
- vi2 programs VM5 register 0x6654 to 1, then arms syncpoint 4. This is
  the per-syncpoint interrupt destination at 0x6644 + 4 * 4. Each VM now
  routes its pending syncpoints to the programmed GIC lines. The display
  raster-generator semaphore at IOVA 0xe2c90000 produces syncpoint 4.
  The separate GSP scheduling pair is 193 -> 176.
  [Linux host1x interrupt routing](https://raw.githubusercontent.com/torvalds/linux/master/drivers/gpu/host1x/hw/intr_hw.c)
- Routing exposed a second problem. The four other firmware clients wrote
  0x40000000 to the globally modelled threshold for syncpoint 4 after vi2
  armed threshold 1. The first raster-generator release then missed vi2's
  interrupt. Thresholds now belong to each VM, with counters shared.
  The synthetic test writes both thresholds, routes syncpoint 4 to IRQ 393,
  reroutes to IRQ 392, and acknowledges it. An older snapshot still loads,
  using its saved global threshold as the initial threshold in each VM.
- With both fixes, vi2's active display job drops the pending release
  reference at vi2+0xe5688, calls the completion at vi2+0xe27c0 and
  releases 197/198. A cold run reached HOME render 439, then restored at
  440 and reached 542 without manual fence increments. The intro kept
  animating and looped on the controller attachment prompt.
- HOME's scanout consumes the 1920x1080 Ampere render target with window
  scan direction 5 (column order, reverse X) and a 1080x1920 panel viewport.
  NVDisplay now applies the window scan direction and presents the portrait
  panel in its physical landscape orientation. The updated cold boot
  reached render 256, restored a pixel-identical 1920x1080 frame and then
  resumed to 355. The same striped edges are visible in the raw detiled
  1920x1080 input before the window transform. Its alpha was fully opaque
  and all three color channels were equal in the captured intro frame.
- `tools/waitfor.py` closes each QMP connection between polls so a fence wait
  can run alongside screenshots, counter reads and other monitor commands.

- The stripes were a wrong GOB layout. Turing and later color surfaces keep
  four rows of 16 bytes together (x bits 0x14f, y bits 0xb0) where Maxwell
  keeps two (0x12f, 0xd0). `Surface::turing_color` selects it for GA10B
  channels (render targets, textures, copies, inline uploads, the GL
  detiler) and NVDisplay's scanout always uses it. The attachment
  animation is now pixel clean, and its gray is the artwork: the blue
  attachment marks have the right color.
- ui/sdl3.c: a device can replace the console surface on a vCPU thread.
  Texture uploads, texture rebuilds and window resizes now happen in the
  SDL main-thread frame function. The window hung before this when the guest
  switched to its first landscape surface.
- Two virtual Joy-Con 2 controllers attached through `hid:dbg` (HDLS work
  buffer, firmware 23.0.1 structures) take the setup screen past the
  attachment animation to the startup logo.

## Input and first-time setup

- First-time setup is interactive: language, region and the license
  agreement page work with buttons and touch.
- hw/arm/tegra2/t239_virtual_input is an emulator-only device at 0x1fff0000.
  It reports the host keyboard as Joy-Con buttons and the pointer as one
  touch. Each button queues up to 16 pending presses. The first poll starts
  a 120 ms press, followed by a release of at least 32 ms. Alternate keys for
  a held button share its state. `tools/test_virtual_input.py` covers delayed
  polls, rapid taps, aliases and held keys. In a cold boot, three 20 ms A taps
  produced six successful right-controller state updates through hid:dbg.
- boot_ounce built with AMS_OUNCE_BOOT_VIRTUAL_INPUT polls it and forwards
  the state through hid:dbg. Build with the usual Ounce debug settings plus
  `ATMOSPHERE_BUILD_SETTINGS=-DAMS_BUILD_FOR_DEBUGGING -DAMS_OUNCE_BOOT_VIRTUAL_INPUT`,
  `ATMOSPHERE_BUILD_DIR=build/virtual_input` and
  `ATMOSPHERE_OUT_DIR=out/virtual_input`. The first build with a new build
  directory recompiles libstratosphere (10 minutes); later ones take seconds.
  Pack with `pack-image.ps1 -Boot virtual_input`.
- `tools/pad.py` presses buttons and taps through QMP. In the window
  (`-ShowDisplay`) the left mouse button touches. Keys: arrows D-pad, Z or
  Enter A, X or Backspace B, C X, V Y, Q/E L/R, 1/3 ZL/ZR, WASD and IJKL
  sticks, =/- plus/minus, F1 or Home HOME, F2 capture.
- A Joy-Con is taken off or put back with the window's Joy-Cons menu, F5
  (left), F6 (right), or `pad.py detach-right`. A detached one is attached
  to hid again as a Bluetooth controller. Setup's "Change Play Mode" needs
  this and now completes.
- The guest's writes go straight to nand/nand.img, so keep a copy of that
  file with any snapshot that should be restorable later.
- The missing selection cursor was SM80 BRX. The jump table's bound may be in
  an earlier block than the branch.
- Opening an applet over HOME makes adraw ask vi2 (message 0x84) to capture
  HOME's last frame. vi2 does this with a VIC blit on host1x channel 19 of
  its VM aperture (registers at 0x1300, Linux host1x08 layout). The model
  ignored channels, so adraw never finished the layer transition and the
  Account applet aborted: adraw command 0x51 starts a transition and 0x53
  polls its state, 1 pending and 2 done.
- t239_host1x_channel.c now runs channel commands (gathers, syncpoint waits
  and increments) and t239_vic.c does the blit. Each VM n owns SMMU streams
  27+n, 35+n, 43+n and 51+n. `tools/test_host1x.py` checks both in a second.
  The Add User pages now render and take input.
- The VIC model covers slot 0 with RGBA8, BGRA8 and RGBX8. Blending, YUV and
  more slots are missing and log when used.

### HOME menu reached (2026-12-21)

First-time setup runs to the end and the stock HOME menu draws in full, with
D-pad navigation between tiles. Two blockers were fixed on the way:

- **Software keyboard abort (0x1a03, svcCreateTransferMemory).** The applet
  resource-limit group allowed 32 transfer memories; 23 were in use before the
  keyboard opened. `pm_spec.cpp` now allows 128 on Ounce and the kernel slab
  holds 400.
- **HOME button ignored.** hid and omm both see the press, but omm queues it
  while its first full-awake request to psc is outstanding, and that request
  never finished. psc waits for every module that others depend on, and five
  never registered: 0x07 (PcvClock, our clkrst), 0x6a (owner unknown, taken to
  be bpmpmr), 0x1b (our FS), 0x47 (sdcard) and 0x48 (gc). sdcard and gc stop
  waiting for `fs:stcfg`, which our FS does not serve. `bpmpmr_power_modules.cpp`
  registers all five and acknowledges each request. If `fs:stcfg` is ever
  served, drop 0x47 and 0x48 there, since the real owners will register them.

### HOME from a clean boot (2026-12-21, later)

After a cold boot and unlock the screen stayed grey although HOME presented
frames. HOME draws to two vi2 display objects (fences 197 and 198). vi2 keeps
the LCD's current frame until window 0's completion semaphore (syncpoint 1)
reaches the update's payload, and ours was 62 behind. NVDisplay returned early
for a surface it could not show (the 960x544 R5G6B5 boot image) and never
released the semaphore. Hardware latches every update, so ours now releases
every one, shown or not, and R5G6B5 is supported. `test_nvdisplay.py` covers it.

Checked from a cold boot without GDB: lock screen (A, then the same button three
times), HOME, and every local applet named under "Current priority".
Snapshots from before 2026-12-21 evening hold the old GPU fuses and crash when
the console sleeps; do not reuse them.

GPU speed: render targets are written back when something reads them instead of
at each fence, draws are queued to the GL thread and draw inputs go through a
persistent ring. HOME went from 3.5 to 6.8 fps on a host that was busy with
builds; the picture is the same. `T239_GPU_EAGER_WB=1`, `T239_GPU_SYNC_GL=1` and
`T239_GPU_NO_RING=1` turn each part off and `T239_GPU_STATS=1` prints counters.
A guest CPU read of a block-linear target sees old data until a scanout, VIC
blit, pause or snapshot. lichii translates to Maxwell and is not usable with our
renderer; its opcode notes can help with LDGSTS, HMMA, SURED and SUATOM.

Tools: `tools/nand_install.py` grows a NAND image and installs NSPs (NCAs to
USER:/Contents/registered, meta and tickets to USER:/Contents/pending for the
guest). `console-dumper/` is read-only homebrew that records what the real
console answers, to replace our guesses. Its output is private.

### HOME at 60 fps (2026-12-21, night)

HOME runs at 60 fps in a real window and shows each frame for one 60 Hz refresh
(353 of 358 frames in a 6 second run). Earlier numbers here counted window
updates, not pictures, and the picture was visibly uneven.

- The panel has one DSC timing, 1080x1920 at 120 Hz with 1944 lines. vi2 gets
  lower rates by lengthening the vertical front porch through PDISP 0x616364:
  bit 31 pending, bit 30 enable, bits 29:16 extra lines. HOME uses 1944 more, so
  60 Hz. The model ignored that and ran at 120 Hz. vi2 then takes a refresh event
  only 8.33 ms or more after the last one, so frames lasted 1, 2 or 3 refreshes
  at random. vi2's mode is at +0x30 of its display object, with the rate in mHz.
- Window updates now take effect at the vertical blank, as on hardware, unless
  SET_PRESENT_CONTROL allows tearing.
- Windows ran timers about 1 ms late. `main-loop.c` uses a high-resolution timer
  and polls for the last half millisecond.
- The scheduler's sync request (syncpoint 193 to 176) is answered at once and not
  from a 1 ms timer.
- The SDL window uploads and draws without the big QEMU lock. SDL's OpenGL driver
  uploads fastest and is the default; `SDL_RENDER_DRIVER` overrides it.
- TCG: `asid-tlb-slots` is on in the launcher (`-AsidSlots`, default 32). It
  stopped about 5,000 full TLB flushes a second. The jump cache is larger, and
  single-precision vector operations use host SIMD when the result is exact in
  value and flags (6 million random cases matched softfloat).
- `T239_PERF_EVENTS=<file>` logs when each measured step began and ended.

Before that, HOME presented 7 to 8 frames a second. No host thread was busy before: every window update read,
converted and blended the surfaces while holding the big QEMU lock, so all guest
CPUs waited, and this was repeated ten times a second without an update.

- NVDisplay now only latches on an update. A picture is made when a display or
  screendump asks for one, on a thread without the lock (`render_*` in
  `t239_nvdisplay.c`), with the pixel loops split over four threads. The window
  semaphore is therefore released at the latch and not after the read.
- Render targets are read back through a mapped buffer in system memory. The CPU
  read video memory before: 22 ms for a 1080p target, now under 5 ms.
- `T239_PERF=<file>` writes once a second how long submissions, readbacks, the GL
  thread, compute, VIC, scanout reads and blending take, and how many window
  updates there were.
- For a measurement with a display but no window, use `-ShowDisplay` with
  `SDL_VIDEO_DRIVER=dummy`.
- VIC blits still run under the lock. HOME does not use VIC; check it when an
  applet or game does.

### Power button and PMIC power-off (2026-12-21)

Model: `hw/arm/tegra2/max77851/max77851.c`. Read from the code, not yet booted.

- pcv (bpc) creates a level interrupt event on GIC interrupt 241 (SPI 209). Its
  handler reads TOP_INT0 (0x03); on bit 1 (EN) it reads EN_INT (0x1b), and on
  bit 0 or 1 of that (EN0 falling, rising) signals the power button event. Bit 7
  (RTC) makes it read the RTC's interrupt register; the RTC model has none yet.
- bpc command 14 returns the inverse of EN_STAT (0x1d) bit 0, hid copies it to
  bit 0 of its power button state and omm takes 1 as pressed. So EN0 is low while
  pressed. The zero the register bank used to return was a button held since boot.
- omm times the press: 30 ms to 3 s is a short one, 3 s and 7 s are the next two
  thresholds.
- bpc command 4 (AC present) is the inverse of EN_STAT bit 4. It stays 0, present.
- Power-off and restart both set FPS_SHDN_CFG1 (0x67) bit 5 and write bit 5
  (SW_OFF) to FPS_SW (0x63). FPS_RSTRT_CFG1 (0x6b) bit 5 is cleared for power-off
  and set for restart. pcv aborts if it still runs 5 seconds later.

### Sleep and wake (2026-12-21, evening)

The console sleeps about 30 seconds after the lock screen goes idle, wakes with
the HOME button and unlocks to a working HOME. About 40 cycles ran without a
crash. The picture is back about 10 seconds after the button press. While asleep
it briefly wakes and sleeps again every few seconds; the wake source is unknown.

- PSC states: 0 FullAwake, 1 MinimumAwake, 2 SleepReady, 3 and 4 essential
  services. nvservices powers the GPU off on 2 and on again on 1.
- nvgpu waits for the PMU. `t239_gpu.c` answers the PMU RTOS protocol: init
  message, two command queues, replies, and the DISALLOW_ACK event for power
  gating. `T239_TRACE_PMU=1` logs the commands.
- With the priv security fuse off, nvgpu takes a path that never frees nvkernel's
  one "pmucode" region, so the second power-on fails with 0x300f3. The model now
  reports retail fuses, a WPR range and the GSP's RISC-V fuses. nvgpu then runs
  the ACR on the GSP. The ACR start is told apart from the scheduler's by its
  descriptor address in mailbox 0; it reports success and halts.
- Still open: a rare audio abort 0xc0899 (ADSP heartbeat) in long idle runs.
- HOME needs the audio device. A pause that stops the ADSP but not audio, such as
  a GDB attach without `set schedule-multiple on`, ends in the same abort.

Debugging: `qom-set <t239-gpu path> trace-regs true` logs every GPU register
access at run time. The debug kernel's KDumpObject functions can be called from
GDB at a breakpoint in svcSignalEvent (save and restore x0-x18, x30 and pc, and
return to an address that nothing else runs). DumpThread lists all threads and
DumpThreadCallStack takes a thread ID. Dumping everything stalls the guest long
enough to kill audio.

### Host gamepad

The virtual controllers follow the first pad SDL3 finds, with or without a
window; the keyboard and pad.py still work. Face buttons map by position (east is
A). `-global t239-virtual-input.gamepad-layout=label` follows the letters and
`gamepad=off` disables it. View and Menu together give HOME, as hosts often
swallow Guide. The trigger threshold is 25% and the stick dead zone 15%.
Tried with an Xbox Series X pad over Bluetooth: it works. Presses were lost while
HOME ran at 8 fps; with pad.py none are lost at 60 fps.

### Virtual Joy-Con buttons

The virtual input device has 64-bit button registers and the properties
`left-held` and `right-held`. hid's bits: HOME 18, capture 19, left SL 33 and SR
34, right SL 35 and SR 36, C (GameChat) 41. C needs the Joy-Con 2 device types,
33 for right and 34 for left. The Joy-Con menu in the window has every button of
both controllers. C at HOME opens GameChat's user selection.

### Titles

HOME shows a title installed by the `titles` branch, and starting it no longer
hangs (ns 1508 waits for fs 502's event). es rejects a dump whose ticket does not
verify (0x291), so such a title has no licence and does not start. We do not work
around that: use a dump with a valid ticket, or a game card dump. ns deletes
orphaned contents at boot, hence the staging in Contents/pending.

## Settings at 60 fps, and what the button test found (2026-12-21)

- Settings ran at 12-25 fps and missed presses shorter than about 150 ms. The
  shader cache kept one translation per texture *handle* found in the constant
  buffers (32 at most), so every draw with a new handle was translated again.
  Only the texture's type or pixel format reaches the code. A translation now
  notes where the handle is and what the answer was (`TextureQuery` in
  `core/shader.h`): Settings runs at 53-60 fps and takes 100 ms presses.
- All 20 buttons of the firmware's controller test, HOME, C (GameChat) and the
  stick work through the Joy-Con menu's path.
- Capture works from the button to the full picture in Album. It took three fixes:
  `spl:mig` commands 8000-8012 (Ozone `stock-fidelity`; capsrv crashed with
  2011-0301 without them), planar YUV output in the VIC (format 0x47, three
  pitch-linear planes, half the chroma rows, colour matrix at config 0x60;
  saved pictures were solid green), and IPC buffers in GPU-shared memory
  (attributes 0x20/0x40): Album has pictures loaded straight into image memory
  and the kernel refused the request with 0xd401 before capsrv saw it.
- Settings' System page aborts with 2002-3001 on `titles`, because
  `IsExFatSupported` is not implemented there. `stock-fidelity` has it (stock
  always answers yes).
- GameChat opens from C up to its Nintendo Account sign-in, with no rejected
  programs on the way.
- Runs without a display are silent (`-Sound` turns sound on).
- Game card support (a stub card) is on hold at the user's request.

### Memory write tracking for the GPU (2026-12-21)

- `tegra_write_tracker_init()` was only called for the Tegra X1 board, so on
  T239 every texture and clean render target was uploaded again at each use.
  virt.c calls it now (`T239_GPU_NO_TRACK=1` turns it off). GL thread time per
  second: HOME 272 -> 131 ms, Settings 333 -> 148 ms.
- That exposed two stale-copy bugs. A sequence number does not notice that an
  address was mapped to another buffer, so textures and targets are now also
  known by their physical runs. Programs share screen buffers through their own
  address spaces, so a read through one writes back what the others changed
  (`on_read_runs`), and scanout looks at changed targets first.
- Small reads (constants, vertices) of a target that another address space
  changed are still not covered.
- Text on HOME could be garbled or old in every second state (the clock went back
  from 4:03 to 4:02): clearing QEMU's dirty log takes whole bitmap words, so the
  tracker lost the marks of neighbouring pages, and later writes to those went
  unseen. It now records every page it clears. `notdirty_write()` had a race with
  the same effect. `T239_GPU_TRACK_CHECK=1` compares cached textures and targets
  with memory and logs "stale" ones (slow).
- Draws no longer hash the shader code, format log lines or check GL errors
  each time (`T239_GPU_GL_CHECK=1` checks every draw).

### Switch 1 games (2026-12-21)

Goal: start a Switch 1 game from the user's own card image. How a console does it
([SwitchBrew](https://switchbrew.org/wiki/Switch_2:_Compatibility_Mode)):

- The loader puts three modules between main and the sdk modules: `compat0`
  (patches for single games), `compat1` (sdk hooks) and `compat2` (a new NVN,
  OpenGL and Vulkan driver with its shader compiler). They are in system program
  0x0400000000000837 (0x0400000000000843 for 32-bit games).
- A parameter block follows the program arguments: the sdk names of each module
  and four control words from ApplicationCompatibilityInfo.json (system data 0848,
  about 1000 games).
- The process also gets cores 0-5 and svcs 0x54 and 0x80.
- `cmptldr` (0x0400000000000052) patches the code of some games through `ldr:cmpt`.

Ozone branch `nx-compat` does this in our loader, except the control words (zero)
and `ldr:cmpt`. It tells Switch 1 games by program id (0x01...), because our pm
does not know the platform. Not run with a game yet.

Its kernel uses 8 GiB (4864 MiB for games); start it with `-Memory 8G`. HOME
boots with it. Expect Switch 1 surfaces in the older GOB layout: ounce-emu found
bit 24 of texture header word 2 marks it for textures.

Game card commands of Switch 2 (stock ns and FS 23.0.1):

- IDeviceOperator has only 300-304, 501 and 800. 800 OpenStorageDeviceManager(3)
  is the game card. An unknown command closes the session.
- IStorageDeviceManager: 0 IsInserted, 1 IsHandleValid, 10 OpenOperator,
  20 OpenDevice. IStorageDeviceOperator: 0 Operate, 10 OperateOut. The handle is
  Operate(4), IsInserted, then OperateOut(2).
- fsp-srv 30 and 31 are as on Switch 1. Opening the normal or secure area switches
  the card's mode and changes the handle; an old handle gives 2002-2960 or 2961.

What the firmware checks when a game is opened, in the order met:

- The game's required system version against ncm's record of the installed system
  update (0400000000000816). Our ncm adds that record itself [NOT STOCK].
- The launch blacklist, `blacklist.json` in system data 0400000000000828. It names
  games that need an update on Switch 2. ns reads it only at boot. The fs override
  `romfs-override/<title id>.romfs` replaces it [NOT STOCK]; Machine > "Launch
  blacklist..." edits that file, and a cold boot applies it. The version list of
  the `avm` service is a different list, normally filled from Nintendo's servers.
- fsp-srv 80 OpenSaveDataMetaFile: 2002-1002 when the user has no save yet.
- fsp-srv 83 OpenSaveDataTransferProhibiter: an object without commands.
- fsp-srv 660 GetProcessEnvironmentSource: 0 for Switch 1 programs, 1 for Switch 2.
- IDeviceOperator 302 SetApplicationStorageSpeed: accepted and ignored [NOT STOCK].
- fsp-srv 40 FixSaveDataCertificate, only when the user has a save already: accepted,
  our saves have no certificate [NOT STOCK].
- ldr: a Switch 1 program's ACID has a 0x100-byte signature and modulus, a Switch 2
  one 0x180. ldr widens the former in its buffer. The wrong layout gives 2009-0004.
- The card device's OperateIn 0x85 with one byte (1), after the process is created. A
  failure ends the process ("Couldn't start the software"). Accepted [NOT STOCK].
- fsp-srv 84 ListAccessibleSaveDataOwnerId, asked by am: the save data owners in the
  program's file access header. am panics when it fails.

The power button (Hardware > "Power button", F7, or QMP `qom-set /machine/pmic
power-click 100`) puts the console to sleep; a second tap wakes it after about 9 s.
The lock screen sleeps again by itself after a few seconds without input.

A caller whose fsp-srv session was closed for an unknown command aborts with
2011-0301 at its next request, so look further up in the log for the command.

Account, device, cache and temporary saves are directories with ids counted up
from 1, found by the attribute in their extra data.

The save manager (`ui/save-manager.cc`, branch `save-manager`) reads this layout
from the host. Seen in a real image:
- Profiles: SYSTEM save 8000000000000010, `su/avators/profiles.dat` (0x10
  header, eight 0xC8 entries: id, id, time, nickname[0x20], data[0x80]). The
  user id in save attributes is that id with the UUID's fields byte-swapped,
  the last six bytes as one field.
- Title names without keys: ns's control cache, SYSTEM save 8000000000000041,
  `cache0/<title id, little endian, 16 hex><8 zeros><language>.val`: name
  (0x200), publisher (0x100), icon.
- Account saves carry no timestamp (extra data 0, FAT time fixed).
- A guest that is killed leaves SYSTEM's FSInfo free count stale (and some
  lost clusters).

Snapshots reopen the NAND image by the path saved in them. Save a checkpoint while
it runs on `nand/nand.img`, and keep a copy to restore from.

## Next steps, in order

### Remaining work by importance (2026-12-22)

Branches: Ozone `master` has `nx-compat` merged without its two extra features
(boot_ounce's `install_titles` variant and fs's `romfs-override`). It reaches HOME;
a game on the firmware's update list asks for its update there, as on a console.
Merging `master` back into `nx-compat` must keep the two features. `kaihen` is the
LayeredFS/HEN branch, tested with Switch 1 titles. After switching a tree to other
sources, build it from scratch: stale objects gave a kernel that did not start.

1. Stability: test the NVDEC fix (video cutscene crash), then rare heap corruption
   (0xc0000374), the black-screen boot, and freezes on Joy-Con detach, HOME and sleep.
2. Rendering: terrain that disappears for moments in cutscenes; GPU gaps
   (cannot-use-target, GL error 0x502, global-memory compute, depth bounds, alpha
   test, quads, several viewports).
3. Performance: 20 to 30 fps in heavy scenes, stalls when shaders first link,
   dips when the camera turns.
4. Video: decode with NVDEC; VIC output format 0x44 (NV12).
5. kaihen branch (setup: SETUP.md). Untested: homebrew through a Switch 2 game, the
   attach module.
6. Firmware accuracy. Done from the console dump: clock flags, rates and errors,
   application threads (300), zeroed reply padding, FS error numbers through ectx:w,
   the SD card accepted by ns, boot partitions, no old device operator commands.
   Left: the system content list (ours 1, a console 150), clock limits of three
   devices, about 60 fs commands, `fs:stcfg`, device operator command 500, SD manager
   operations 1, 8, 9, 14, 16, 20 and 21 (not supported here), boost mode clocks.
   FS error numbers run behind a console's: FS there also numbers errors it handles.
7. HOME details: slow user page, Edit Icon preview, Quick Settings sleep, power
   off, restart, empty recorded clips.

Dropped: TOTK's Switch 2 Edition through LayeredFS. LayeredFS keeps the game's
Switch 1 identity, and the edition's SDK aborts in ExtractSdkVersionForCompat.
The firmware is 23.0.1 although homebrew shows 20.0.0.

### Earlier list

0. Start a Switch 1 game from a card image: finish the card support (Ozone branch
   `game-card`), merge it with `nx-compat`, then follow the game's start.
1. Boot-check the compute programs that the pointer tracking accepts now, and
   give the 7 that load pointers from memory a mechanism (SM80 compute coverage).
   GameChat itself is untested.
2. Performance of games. HOME runs at 60 fps. Needed: a title that may
   start (valid licence) or homebrew with a real 3D load, then `T239_PERF`.
   Ideas from reading lichii (GPL-3.0, so ideas only), best first: bind resident
   render targets as textures instead of writing them back and uploading them;
   find shaders by address instead of hashing the code on every draw; skip
   unchanged GL state and per-draw debug checks; pass constant buffer data in
   runs; written storage buffers without a stall.
   A shader cache on disk exists (branch `shader-cache`, not yet boot-tested):
   translations and GL program binaries in `g_get_user_cache_dir()`
   `/switch2slopemu/shaders`; `T239_GPU_SHADER_CACHE=<dir>` or `=0`. `T239_PERF`
   counts `shader-hit`/`shader-miss`/`program-binary`/`program-link`/
   `program-reject`. Test: `tools/test_shader_cache.cpp`. A new container member
   of `Shader::Info` must be added to `gpu/core/shader_store.cc` (a static
   assert on its size says so).
3. The Ozone `stock-fidelity` branch is merged into `nx-compat`. Still to do:
   replace guesses with the console dump's values: GetConfig failures
   (2026-0002), GetFsVariant 2, BIS partition sizes, FS stack usage and the clkrst
   state tables. Still different from stock:
   - spl: fs uses private commands from 100000 instead of key slots.
   - fs: about 60 commands missing, `fs:stcfg` missing; 820, 830 and 831 are new.
   - bpmpmr: some per-device clock ranges are guesses.
   - pm: unsafe reserve, applet transfer memories, start-up boost and thread
     targets are guesses.
   - kernel: GetInfo 31 and 32 return 0.
4. Recheck HOME, audio, Album, Settings, Controllers and repeated sleep and wake
   on the merged build. Find the cause of the audio heartbeat abort.
5. A fork branch that serves kaihen's FS and RO behaviour as if it were the
   system firmware: LayeredFS paths under sdmc:/kaihen natively in our FS, its
   `ro` module, and its HEN program 0x3a.
6. Other SM80 instructions as workloads need them (MOVM, SUATOM, SURED, SULD.D,
   SUST.D), and a numeric check of the compute results.
7. Verify the channel waits at semaphore acquires with overlapping submissions.
   Check that a delayed producer can signal before the two-second timeout,
   including across a snapshot.
8. Remove fixed process load addresses and verbose traces from the normal boot
   profile.
9. Later: emulate the Joy-Con 2 rail (I2C exchange, then USB). The virtual_input
   boot module covers input.
   [Nintendo first-time setup](https://en-americas-support.nintendo.com/app/answers/detail/a_id/68482/~/nintendo-switch%C2%A02-first-time-setup)
   [Connector patent summary](https://ninpatentswatch.com/2026/07/20/switch-2-magnetic-connector-communications-and-terminals-detailed/)

### Audio output path (2026-12-21)

`hw/arm/tegra2/t239_ape/t239_ape_audio.c` models the AHUB crossbar, I2S,
ADMAIF and ADMA; `t239_ape.c` models AMISC. `test_ape_audio.py` verifies PCM
contents, transfer timing, capture, continuous mode, AGIC interrupts, ADSP
idle status and a transfer resumed from a snapshot.

- Blocks (Tegra186+ register layouts, one 64 KiB page each): AXBAR
  0x0a000000, I2S1-6 0x0a020000-0x0a07ffff, ADMAIF 0x0a5c0000 (20 channels,
  to memory +0x000, from memory +0x500, global +0xd00), ADMA 0x0a600000
  (global) and 0x0a610000 (32 channels of 0x100). AdmaEot n is AGIC
  interrupt 32 + n (audio's own interrupt table).
- The ADSP firmware (AudioAdsp) owns the streams. Audio only probes the
  blocks before it starts the ADSP. The driver submits one 960-byte buffer
  (5 ms, 48 kHz 16-bit stereo) in "once" mode, and its end of transfer
  handler clears INT_STATUS and calls back for the next. Without that
  interrupt all audio stopped after one buffer.
- Seen in a boot: ADMA 0 memory -> ADMAIF1 -> I2S3, ADMA 3 memory -> ADMAIF4
  -> I2S4, ADMA 1 I2S3 -> ADMAIF2 -> memory (10 ms buffers). Both I2S clocks
  are set to 1.536 MHz. I2S3 is taken to be the ALC5658 codec and I2S4 the
  "front-end input" (FEI) processor: inferred from the driver names and the
  capture directions, not proven. `-global t239-ape-audio.output-i2s=4`
  selects the other route for host capture.
- A quiet cold boot from a private copy of the HOME NAND reached Overlay
  in 25 seconds. Both I2S3 and I2S4 produced WAV frames, with zero samples
  on both captures. The live SMMU mappings for ADMA channels 0 and 3 were
  valid and their PCM source buffers also contained zeros. This points to
  the software mixer or the absence of a playing client during that test.
- A boot-time `audout:u` client tried to open a PCM stream but the stock
  audio service aborted with 0x000c8699. The codec acknowledged its setup
  writes. The abort came from a host-side ADSP cleanup request that expected
  lifecycle state 2. With the first open delayed by 25 guest seconds,
  twelve 4,800-frame stereo tone buffers completed. The driver reported
  57,600 played samples, and the 48 kHz stereo WAV captured the test tone.
  ADMA channel 0 also recorded a nonzero peak on the I2S3 route.
- The audio trace now retains peak measurements across late buffer starts.
  A regression plays packets separated by 50 ms and checks the interval
  peak. Failed DMA reads produce silence on the host output.
- A quiet run blanked scanout at PSC MinimumAwake (state 1). A later run
  progressed to SleepReady (state 2), and the ADSP entered reset. During that
  transition, stock `nvservices` hit a data abort at main+0xa6fd0 when
  reading a field at +0x7de9 through a null pointer. The call came from its
  device shutdown path. The guest stayed running and accepted HOME through
  HID, but the ADSP did not restart and scanout stayed inactive. Diagnose
  the driver failure before interpreting this as a wake-event routing bug.
- AMISC 0x4c/0x50 is the 31.25 MHz system counter, the ADSP's clock.
- Sleep: audio sends the ADSP suspend messages 3 and 4, then polls AMISC
  every 10 ms until ADSP_STATUS (0x14) has bits 31 and 30 set (L2 idle, L2
  clock stopped), 0x60-0x74 read zero and no StandbyWfi interrupt arrived,
  four times in a row; after 99 tries it calls Break(0). The ADSP kernel ends
  its suspend by flushing L1 and L2, turning the data cache off and looping
  on WFI on every core, so the model reports idle in that state.
- HDMI audio (HDA, 0x03510000) still has no codec and no streams. Capture is
  silent. The StandbyWfi interrupts are not raised.
- Host output: the default QEMU audio backend, or `-audio dsound`, or
  `-audiodev 'wav,id=a,path=x.wav,out.frequency=48000' -global
  t239-ape-audio.audiodev=a`. `T239_TRACE_AUDIO=1` logs stream starts and
  peaks. Snapshots from builds without this device need a cold boot.

### SM80 compute coverage

The driver submitted shaders that used unimplemented SM80 instructions.
The translator now handles FP16 HMMA for 16x8x8 and 16x8x16 tiles with warp
shuffles, packed FP16 HSET2 and HMNMX2, and basic and transposed LDSM shared
matrix loads. The matrix path accumulates in FP32 and rounds to FP16 after
each eight products.
[NVIDIA PTX matrix fragment layout](https://docs.nvidia.com/cuda/parallel-thread-execution/#warp-level-matrix-instructions-mma)

The observed 128-bit LDGSTS form copies synchronously into shared memory.
Its disabled source stores zeros via a separate branch, without reading the
global address. LDGDEPBAR has no pending copy groups to commit on this path.
CCTL.IVALL emits a host memory barrier.
[NVIDIA asynchronous copy guide](https://docs.nvidia.com/cuda/cuda-programming-guide/04-special-topics/async-copies.html)

LD (0x980) is the generic load. Its encoding equals LDG's, and the programs
never read the shared or local window registers, so it is lowered as a global
load; S2R of a window register is rejected. In LD, LDG, ST and STG, bit 76 makes
the uniform register a memory descriptor and not an address offset. RED's is
always a descriptor. We used to add it to the address.

ST (0x985) is lowered like STG. That first made `chat` abort with 0xcee2
(2226-0103) and take HOME with it: the storage buffer pass took the nearest
constant as the buffer address, often an index or a stride, and the program
then wrote elsewhere. For compute, the pass now follows both words of the
address through additions, selects and phis to one 64-bit constant buffer
pointer. The buffer size is unknown, so a dispatch takes what is mapped behind
the pointer, up to 16 MiB, and writes back only what changed.

That first rejected 22 of the 73 dumped programs; 15 of them had one pointer
after all, and now translate:
- The address computation and the access are predicated alike, so phis merge
  the register's earlier value (another pointer). Incoming values that can not
  reach the access while it executes are not followed.
- A loop adds a 64-bit stride from the constant buffer to its pointer. When
  there are several candidates, what is added to a value that the sum feeds
  back into is not a base.
- One program loads through `cond ? a : b`: both buffers are read (the other at
  offset 0) and the result selected. Writes like that are still rejected.

7 remain (14a35381, 7754f4f7, 86fbd45f, def08ea0, e197583d, e5e10236,
ef8b32ac): flags in c0[0x3c0..0x3e0] choose between a pointer in the constant
buffer and one loaded from a table in memory (LD.64 through c0[0x160], [0x168],
[0x170], [0x190], indexed by the workgroup). They need loaded pointers: either
the pass turns such accesses into accesses to the table's targets (the
renderer reads the table before the dispatch, binds the mapped ranges and the
shader picks one by address range), or, for the case that the flags disable the
table paths, translation specialised on the flag words. Check the flags at run
time before choosing.

`tools/test_sm80_ir.cpp` checks the copy and zero-fill branches, matrix
load and multiply operations, cache barrier, global addresses and pointer tracking without
firmware. Build
the emulator first, then compile this fixture against its shader library.

```sh
c++ -std=c++20 -I hw/arm/tegra2/ahb/gpu/third_party/yuzu/src \
    ounce/tools/test_sm80_ir.cpp build/hw/arm/tegra2/libtegra2_shader_recompiler.a \
    -o build/test_sm80_ir
```

`tools/translate_compute.cpp` translates dumped compute programs (`*.p6.sm80`)
without the emulator, and lists their storage buffers; link it the same way.

### Historical audio notes

Historical audio diagnostics for panic 0xc9c99. The current board
   runs audio successfully with the split AGIC and private GIC. `t239-ape` runs the ADSP
   firmware that audio carries in its rodata (ARMv7 "AudioAdsp.nss"; a
   ADSP DRAM dump matches its code) on emulated Cortex-A9 cores:
   - Start-up: audio writes the EVP vectors (0x0a740700, reset -> 0xd06cb000),
     programs the AGIC (dist 0x0abb1000, CPU interface 0x0abb2000; interface 0
     is the host, output -> SPI 145 = IRQ 177), attaches SMMU device 1 and
     releases reset 0x40001402 through clkrst. bpmpmr reports every clkrst
     operation to a paravirtual port at 0x12010000, which starts and stops
     the cores.
   - DRAM: QEMU's TCG path through an IOMMU region crashed (a JIT load from
     the guest address with addend 0). The ADSP's bus now mirrors SMMU
     stream 1 as RAM aliases (`t239_smmu_walk`), rebuilt on the kernel's
     INVALIDATE write (0x008, now a 64-bit device mask). Unmapped addresses
     read zero and are logged.
   - Four cores: core 0 waits for each core's boot flag, and the firmware
     names per-core interrupts for cores 1-3. All four leave reset together.
   - Local RAM: the firmware copies its boot stub to 0x70000000
     (0x18000 bytes of ADSP-private RAM). The supplied DRAM dump matches
     the boot stub and later L2 initialization code. GDB stopped on the
     first data abort reading the L2 controller. The live firmware maps
     private peripherals at 0x2000-0x4fff. CBAR now uses 0x2000 and all
     four cores get past the abort.
   - AGIC: with the GICv2 Security Extensions enabled, the ADSP can use
     the Secure and Non-secure register views. All four cores reach the
     idle loop. Core 0 enters Non-secure state and the three secondary
     cores remain Secure in the observed boot.
     Timer PPIs are wired directly to the AGIC's local banks without
     applying the MMIO CPU remap again. Run
     `python ounce/tools/test_adsp_timer.py` for the firmware-free check.
     All four cores read CBAR and acknowledge private timer PPI 29.
     The host-facing AGIC control port uses the Secure register layout,
     matching the driver's writes to IGROUPR and both group-enable bits.
     The DSP-local registers retain the Cortex-A9 transaction attributes.
   - Still to do: audio polls two state words per status page (+0x0 and
     +0x40) and waits for both DSP words to reach 2 and the IRQ-ready
     flag to be set. GDB found the pages at device addresses 0x80000000
     (host words 1/0) and 0x80001000 (DSP words 0/1) at timeout. The
     SMMU maps both pages, but the ADSP kernel's live map still spans
     them with an unmapped entry. A memory-access probe found no ADSP
     accesses to the shared pages. Running only the four DSP cores for
     eight extra seconds in GDB left both status values unchanged.
   - The dump labels 0xcfff9000-0xcfffefff as mailbox and IPC descriptors
     and the log page. 0xd00f8000-0xd00fffff is separately named AdspOs0.
     A trial alias between the two apertures did not affect the timeout.
   - The host loads a one-process INI1 archive at ADSP address 0xd06fe000.
     GDB confirms the AudioAdsp KIP is present at reset-to-kernel handoff.
     The live DSP reads both headers on every retry. The local console
     dump contains a relocated INI1 header at address 0xd012e3d0, and the
     original archive address is reused. The emulator trace reaches the
     archive validator past its size, count and layout checks. All four
     cores idle without an observed user-mode instruction. AudioAdsp
     starts on core 3 according to its KIP header. On the AGIC, scheduler
     SGI 2 is pending on secondary banks in Group 0 while GICD_CTLR enables
     only Group 1. Trace the secondary cores' reset-to-kernel handoff,
     SCR.NS and the firmware's group initialization using relocation-
     independent offsets. Verify the startup IRQ is delivered and the
     process runs and maps the shared regions before pursuing mailbox MMIO.
     Remaining unmodelled accesses include: 0x0a760000,
     0x0a770000, 0x0a790000 (+0x20 = 0x201, +0 = 0xc0000000, +0x100..0x1f8
     cleared: probably mailbox or AMC/translation blocks), eight words at
     0x0a7c0000 + n*0x8000, and the A9 SCU Non-secure Access Control register
     at offset 0x54. Audio retries, then panics with result 0xc9c99.
   - Debug: `-Debug "guest_errors,unimp,in_asm" -Extra "-dfilter
     0x0+0x1000,0xc0000000+0x20000000"` logs ADSP code blocks to
     `logs\qemu-debug.log`.
   Bus polls MAX77851 EN_STAT (0x1d) following the audio panic. The bits
   describe the PMIC enable pins (see "Power button and PMIC power-off").
   am and appletAE do not register yet.
   The BH1730FVC model provides fixed lighting in polling mode. Interrupts,
   manual integration and physical calibration remain untested.
   Programs ending d659 and d65f remain absent from the dump.
   The diagnostic KIP occupies fatal:u, so use a normal boot to verify fatal.
### Follow-up device coverage

Test GPU unlock, fragmented mappings, competing locks and process
teardown independently. Verify the hardware behavior before relying
on it for DMA. Implement remote memory when required.

## Bring-up reference

1. **Serve the firmware device tree.** Done for the commands pcv, Bus and USB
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
   boot module. Clocks and resets on T239 go through the BPMP, so bpmpmr is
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
