# Setting up the Switch 2 emulator

This guide goes from an empty folder to the HOME menu on Windows, and then to the `kaihen` branch,
which runs Switch 2 homebrew. How everything works is in [ounce/PROJECT.md](ounce/PROJECT.md).

1. [What you need](#1-what-you-need)
2. [Get the sources](#2-get-the-sources)
3. [Build QEMU](#3-build-qemu)
4. [Build the firmware (Ozone)](#4-build-the-firmware-ozone)
5. [Add your console's files](#5-add-your-consoles-files)
6. [Start it](#6-start-it)
7. [Using it](#7-using-it)
8. [The kaihen branch](#8-the-kaihen-branch)
9. [When something goes wrong](#9-when-something-goes-wrong)

## 1. What you need

**A PC** with Windows 10 or 11, a processor with AVX2 and many fast cores (the guest's 8 cores are
emulated), an OpenGL 4.6 graphics card, 16 GB of memory or more, and about 40 GB of free space. The
console's memory is allocated on the PC: 8 GB is enough for HOME, games want 10 GB.

**Files from your own Switch 2.** Nothing from Nintendo is included here, and none of it can be
shared:

| File | Used for |
|---|---|
| The system firmware, version 23.0.1, decrypted: one folder per program, named by its ID (`0400000000000019`), with `exefs/main`, `exefs/main.npdm` and `romfs/` | Everything the console runs |
| `DeviceTreeBlob.bin` (raw partition) | Hardware description, needed to boot |
| `CalibrationBinary.bin` (raw partition) | The settings of your console, such as its colours |
| `BootPartition1Root.bin`, `BootPartition2Root.bin` (raw partitions) | Optional: without them the two boot partitions read as zeros |

The console's kernel and its boot modules (`sm`, `pm`, `loader`, `spl`, `fs`, `ncm` and others) are
not in such a dump, and are not needed: Ozone replaces them.

**Tools:**

- [MSYS2](https://www.msys2.org/) in `C:\msys64`, for QEMU.
- [devkitPro](https://devkitpro.org/wiki/Getting_Started) in `C:\devkitPro` with the Switch tools
  (`switch-dev`), for the firmware.
- [Git](https://git-scm.com/), and [Python 3](https://www.python.org/) for Windows, as `python` on
  the `PATH`.

## 2. Get the sources

The scripts expect these folders next to each other. Any parent folder works, but avoid spaces in
its path. `core.autocrlf=false` keeps the line endings that the build scripts need. In PowerShell:

```powershell
git clone -c core.autocrlf=false -b slop https://github.com/Malev0/tegra_slopemu.git tegra_slopemu_fork
git clone -c core.autocrlf=false https://github.com/Malev0/Ozone.git Ozone
git clone -c core.autocrlf=false https://github.com/alula/libnx-ounce.git libnx-ounce
```

Ozone has three branches:

| Branch | What it is |
|---|---|
| `master` | The firmware as close to the console's as it gets. Start here. |
| `nx-compat` | `master`, plus two things a console does not do: installing NSPs from the PC (`install_titles`), and replacing a system data image (`ounce/romfs-override`), which the window's launch blacklist editor needs. |
| `kaihen` | `nx-compat`, plus what kaiHEN needs: homebrew, mods and plugins. See [section 8](#8-the-kaihen-branch). |

## 3. Build QEMU

In the **MSYS2 UCRT64** shell:

```sh
pacman -Syu
pacman -S --needed git base-devel mingw-w64-ucrt-x86_64-{gcc,meson,ninja,pkgconf,python,python-pip,python-setuptools,python-distlib,glib2,pixman,sdl3,libepoxy,libgcrypt,libslirp,libpng,gnutls,zstd,dtc}

cd <parent folder>/tegra_slopemu_fork
mkdir -p build && cd build
../configure --target-list=aarch64-softmmu --enable-gcrypt --enable-sdl3 --enable-opengl \
  --enable-slirp --disable-werror --disable-docs --disable-gtk --disable-guest-agent --disable-tools
meson configure . -Dx86_version=3 -Dqom_cast_debug=false
ninja qemu-system-aarch64.exe
```

The `meson configure` line makes the emulator faster, and needs AVX2. Close the emulator before
building again: Windows locks the program while it runs.

## 4. Build the firmware (Ozone)

In the **devkitPro MSYS2** shell (`C:\devkitPro\msys2\msys2_shell.bat`).

First libnx for Ounce. It goes in its own folder, not into devkitPro:

```sh
export DEVKITPRO=/opt/devkitpro
cd <parent folder>/libnx-ounce
make -j8
make install DESTDIR=<parent folder>/libnx-ounce-stage
```

Then the kernel. It ends with `python3: No such file or directory` and `Error 127`: that is the
packing step, which section 6 does instead. What matters is that
`kernel/out/qemu_virt_arm64_armv8a/debug/kernel.bin` exists.

```sh
cd <parent folder>/Ozone/mesosphere
make -j8 qemu_virt_a57_debug
```

Then the modules. The first one also builds the shared library, which takes a few minutes:

```sh
cd <parent folder>/Ozone
for m in fs sm pm loader spl ncm dt_ounce bpmpmr_ounce; do
  OUNCE_JOBS=8 bash build-ounce-module.sh $m debug || break
done
OUNCE_JOBS=8 bash build-ounce-module.sh boot_ounce debug virtual_input
```

`virtual_input` connects the emulated Joy-Con 2. Without it the console has no controllers. On
`nx-compat` and `kaihen`, `install_titles` lets the console take over the titles you install from
the window: use `install_titles virtual_input` there, and `-Boot install_titles_virtual_input` in
section 6.

After switching a folder to another branch, remove the old objects before building, or the kernel
may not start. `git worktree add ../Ozone-kaihen kaihen` avoids that by giving each branch its own
folder. To clean:

```sh
make -C mesosphere clean-qemu_virt_a57_debug
rm -rf libraries/lib{mesosphere,vapours,stratosphere}/{build,lib} stratosphere/*/{build,out}
```

## 5. Add your console's files

Everything here goes into `tegra_slopemu_fork/ounce`. Git ignores all of it.

**Settings.** Copy `ounce-hostfs.cfg.example` to `ounce-hostfs.cfg` and fill in the paths, one per
line, with forward slashes:

| Line | Content |
|---|---|
| 1 | The firmware folder |
| 2 | The SD card folder, for example `<...>/ounce/sdcard`. Create it; it may be empty. |
| 3 | The storage (NAND) image, `<...>/ounce/nand/nand.img` |
| 4 | Optional: a key file (`prod.keys`) from your own Switch, for Switch 1 games and game cards |
| 5 | Optional: a game card image (.xci). The window's Game card menu sets it too. |

**Raw partitions.** Copy `DeviceTreeBlob.bin` and `CalibrationBinary.bin` (and the two boot
partitions, if you have them) to `ounce/dtb/`.

**System data.** Pack the `romfs` folders of the firmware. In PowerShell, from `ounce`:

```powershell
$fw = Get-Content ounce-hostfs.cfg -TotalCount 1; & .\tools\build-data-romfs.ps1 -DataId (Get-ChildItem "$fw/*/romfs" -Directory | ForEach-Object { $_.Parent.Name })
```

**Storage image.** In the MSYS2 UCRT64 shell, build the tool and make an empty image. It has the
console's partitions and takes up little space until it is filled:

```sh
cd <parent folder>/tegra_slopemu_fork/ounce/tools/mknand
gcc -O2 -o mknand.exe mknand.c fatfs/ff.c fatfs/ffunicode.c
mkdir -p ../../nand && ./mknand.exe ../../nand/nand.img
```

The user storage is 4 GiB. Installing titles from the window makes it bigger when it has to.

## 6. Start it

Pack the kernel and the modules into one image. It prints the image's path:

```powershell
cd tegra_slopemu_fork\ounce
.\pack-image.ps1 -Boot virtual_input
```

If PowerShell refuses to run scripts, start it with `powershell -ExecutionPolicy Bypass`.

Open the window, and choose **Machine > Cold boot** in it:

```powershell
.\launch.ps1
```

It boots `Ozone\mesosphere\out\qemu_virt_arm64_armv8a\debug\mesosphere-kips.bin`. To boot another
image, set `OUNCE_KIPS` to its path first. A `.bat` file on the desktop can do both:

```bat
@echo off
set "OUNCE_KIPS=<path to mesosphere-kips.bin>"
start "" /min powershell -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File "<parent folder>\tegra_slopemu_fork\ounce\launch.ps1"
```

An empty storage image starts with the console's first-time setup. After that, a cold boot ends at
the lock screen: press A three times.

Without the launcher window, `.\run-mesosphere-virt.ps1 -ColdBoot -ShowDisplay` boots directly.

## 7. Using it

An Xbox controller works as it is. On the keyboard:

| Key | Button | Key | Button |
|---|---|---|---|
| Z or Enter | A | Q / E | L / R |
| X or Backspace | B | 1 / 3 | ZL / ZR |
| C / V | X / Y | - / = | Minus / Plus |
| W A S D | Left stick | F / H | Press left / right stick |
| I J K L | Right stick | Arrows | D-pad |
| Home or F1 | HOME | F2 | Capture |
| F3 | C (GameChat) | F7 | Power |
| F5 / F6 | Attach or detach a Joy-Con | F11 | Full screen |

- **Touch:** click in the picture.
- **Joy-Cons menu:** every button of both controllers.
- **SD card:** the folder of line 2. The console can write to it, and files you add on the PC show
  up while it runs.
- **Game card menu:** put in or take out an .xci while the console runs.
- **Installing an NSP** (`nx-compat` and `kaihen`): choose Install or remove titles in the window
  before a cold boot. The console finishes it while it boots, and removes titles the same way. It
  needs line 4 of `ounce-hostfs.cfg`, and `python -m pip install numpy pycryptodome cryptography`.
  The firmware checks a title's ticket when it starts: with a missing, changed or filler
  signature the title shows on HOME but does not start. Game card dumps do not need a ticket.
- **Hardware > DRAM:** the amount of memory, used from the next cold boot.
- **Machine > Save manager:** export and import the saves of games.
- **Shutting down:** Machine > Shut down console. Settings and saves stay in the storage image.

## 8. The kaihen branch

The `kaihen` branch boots with [kaiHEN](https://github.com/ouncebrew/kaihen) already running, as on
a console where it has just been started. Use it to develop and test homebrew, mods and plugins.
Use `master` when you want the plain console.

You need [ouncebrew's Switch 2 devkit](https://github.com/ouncebrew/ounce-devkit) in devkitPro, with
`libounce` and `libkaihen` up to date (`pacman -Syu` in the devkitPro shell).

**1. Build the firmware** in a folder of its own, in the devkitPro shell:

```sh
cd <parent folder>/Ozone
git worktree add ../Ozone-kaihen kaihen
cd ../Ozone-kaihen/mesosphere && make -j8 qemu_virt_a57_debug
cd ..
for m in fs sm pm loader spl ncm dt_ounce bpmpmr_ounce; do
  OUNCE_JOBS=8 bash build-ounce-module.sh $m debug || break
done
OUNCE_JOBS=8 bash build-ounce-module.sh boot_ounce debug install_titles virtual_input kaihen
```

**2. Build kaiHEN.** Use this commit and not a release zip: the releases so far do not have
LayeredFS hot reload. The patch lets HEN work with this firmware, and changes nothing on a console:

```sh
cd <parent folder>
git clone -c core.autocrlf=false https://github.com/ouncebrew/kaihen.git
cd kaihen
git checkout 94ad64a
git apply --ignore-whitespace ../Ozone-kaihen/stratosphere/boot_ounce/kaihen/hen-emulated-firmware.patch
make sdout
```

`make sdout` downloads kaiHEN's release zip for the parts it does not build itself (hbmenu, the
shared libraries).

**3. Fill the SD card.** Copy the *contents* of `sdout` to the SD card folder, so that it has
`hbmenu.nro` and `kaihen/bootstrap.bin`.

**4. Pack and start it** with an image of its own, so that `master`'s stays:

```powershell
cd tegra_slopemu_fork\ounce
.\pack-image.ps1 -Ozone ..\..\Ozone-kaihen -Boot install_titles_virtual_input_kaihen
```

Set `OUNCE_KIPS` to the path it prints, and run `launch.ps1`.

**5. Open hbmenu:** hold R (E on the keyboard) while a game starts, and keep holding it until
hbmenu shows. There must be a game to start: a game card, or an installed title.

What goes where on the SD card, as on a console:

| Path | Content |
|---|---|
| `switch/` | Homebrew (`.nro`). Files added while the console runs show up in hbmenu. |
| `kaihen/contents/<title id>/` | Mods: `romfs/`, `romfs.bin`, `exefs/`, `exefs.nsp` |
| `kaihen/exefs_patches/`, `kaihen/nro_patches/` | IPS patches |
| `kaihen/plugins/` | Plugins |
| `kaihen/config/kaihen.ini` | kaiHEN's settings, read once at start |
| `kaihen/layeredfs/status.txt` | Whether LayeredFS is on, and the mods it used last |

Known differences from kaiHEN on a console:

- `kaihen/layeredfs/cache/` is not written.
- The 6 MiB limit on a mod's file list is not enforced. A mod above it works here and not on a
  console.
- Launching homebrew through a Switch 2 game, and the attach module, are untested.

## 9. When something goes wrong

- **The log** is `ounce/logs/mesosphere-virt.log`, in UTF-16.
- **"another emulated console is running already":** only one can run. Close the other one, or end
  `qemu-system-aarch64.exe`.
- **Nothing after "Booting the console", and an empty log:** the kernel did not start. Clean and
  build again (end of section 4).
- **`Missing ...romfs` or a black screen before HOME:** check line 1 of `ounce-hostfs.cfg` and that
  `ounce/romfs` has one file for every firmware folder with a `romfs`.
- **No controllers:** the image was packed without a `-Boot` that has `virtual_input`.
- **A title stays at "Installs at next cold boot":** the image was packed without `install_titles`.
- **"You need to update the software" when starting a game:** the firmware's own list of old game
  versions. Use a game version that is not on the list. On `nx-compat` and `kaihen`, Machine >
  Launch blacklist edits that list.
- **It is slow:** close other programs, and check that QEMU was built with the `meson configure`
  line of section 3.
