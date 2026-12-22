# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise T239 window DMA and composition with synthetic RGB buffers."""

import argparse
import json
import os
import socket
import struct
import subprocess
import tempfile
import time
from pathlib import Path


def run_display_test(repo, qemu, out):
    env = os.environ.copy()
    creationflags = 0
    if os.name == "nt":
        env["PATH"] = "C:/msys64/ucrt64/bin" + os.pathsep + env["PATH"]
        creationflags = subprocess.CREATE_NO_WINDOW

    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]

    with (out / "nvdisplay-multi-qemu.log").open("w") as err, subprocess.Popen([
        str(qemu),
        "-machine", "virt,virtualization=on,gic-version=2,num-spis=672,t239-memmap=on",
        "-accel", "qtest", "-cpu", "max", "-smp", "4", "-m", "4G", "-S", "-nodefaults",
        "-display", "none", "-L", str(repo / "pc-bios"),
        "-qtest", f"tcp:127.0.0.1:{port},server=on,wait=off", "-qmp", "stdio",
    ], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=err, text=True,
       cwd=out, env=env, creationflags=creationflags) as vm:
        def qmp(command, **arguments):
            vm.stdin.write(json.dumps({"execute": command, "arguments": arguments}) + "\n")
            vm.stdin.flush()
            while True:
                line = vm.stdout.readline()
                if not line:
                    raise RuntimeError("QEMU closed QMP. See nvdisplay-multi-qemu.log")
                result = json.loads(line)
                if "error" in result:
                    raise RuntimeError(result["error"])
                if "return" in result:
                    return result["return"]

        try:
            if not vm.stdout.readline():
                raise RuntimeError("QEMU did not start. See nvdisplay-multi-qemu.log")
            qmp("qmp_capabilities")
            for attempt in range(25):
                try:
                    conn = socket.create_connection(("127.0.0.1", port), timeout=1)
                    break
                except OSError:
                    time.sleep(0.05)
            else:
                raise RuntimeError("Qtest did not accept the connection")

            with conn, conn.makefile("rwb", buffering=0) as io:
                def qt(command):
                    io.write(command.encode("ascii") + b"\n")
                    while True:
                        line = io.readline().decode("ascii").strip()
                        if line.startswith("IRQ"):
                            continue
                        if not line.startswith("OK"):
                            raise RuntimeError(f"{command[:80]} -> {line}")
                        return line[2:].strip()

                def put(addr, data):
                    qt(f"write {addr:#x} {len(data)} 0x{data.hex()}")

                def get(addr, size):
                    return bytes.fromhex(qt(f"read {addr:#x} {size}").removeprefix("0x"))



                mmio = 0x13800000
                stream = 0x12000100 + 8 * 10
                root, mid, leaf = 0x81000000, 0x81001000, 0x81002000
                phys = 0x82000000
                inst, image = 0x20000, 0x40000
                handle = 0x1234
                overlay_handle = 0x2234
                notify_handle = 0x2235
                core_notify_handle = 0x2236
                notify = image + 0x5000

                def wr(off, value):
                    qt(f"writel {mmio + off:#x} {value:#x}")

                def pte(table, index, entry):
                    put(table + index * 8, struct.pack("<Q", entry))

                pte(root, 0, mid | 1)
                pte(mid, 0, leaf | 1)
                channels = {
                    "core": (0x10000, 0xb24, 0x4e0, 0x70000),
                    "base": (0x11000, 0xb34, 0x4e4, 0x80000),
                    "overlay": (0x12000, 0xb44, 0x4e8, 0x81000),
                    "position": (0x13000, 0xd44, 0x568, 0xa1000),
                }
                pages = [registers[0] for registers in channels.values()]
                for va in pages + [inst, inst + 0x2000] + list(range(image, image + 0x6000, 0x1000)):
                    pte(leaf, va >> 12, (phys + va) | 3)
                pte(leaf, notify >> 12, (phys + notify) | 7)
                qt(f"writeq {stream:#x} {root | 1:#x}")
                put(phys + inst, struct.pack("<II", handle, (1 << 25) | (0x200 << 14)))
                put(phys + inst + 8, struct.pack("<II", overlay_handle, (2 << 25) | (0x204 << 14)))
                put(phys + inst + 16, struct.pack("<II", notify_handle, (2 << 25) | (0x208 << 14)))
                put(phys + inst + 24, struct.pack("<II", core_notify_handle, 0x208 << 14))
                image_ctx = struct.pack("<IIIII", 3, image >> 8, 0, (image + 0x4fff) >> 8, 0)
                put(phys + inst + 0x2000, image_ctx)
                put(phys + inst + 0x2040, image_ctx)
                put(phys + inst + 0x2080, struct.pack("<IIIII", 3, notify >> 8, 0, notify >> 8, 0))
                put(phys + notify + 0x20, struct.pack("<II", 0, 0xfeedface))
                wr(0x10, 8)
                wr(0x14, inst >> 16)
                positions = {}
                for name, (pb, pbbase, control, user) in channels.items():
                    wr(pbbase, (pb >> 12) << 4 | 3)
                    wr(control, 0x13)
                    positions[name] = 0

                def submit(name, *entries):
                    pb, _, _, user = channels[name]
                    words = [word for reg, value in entries for word in (0x40000 | reg, value)]
                    put(phys + pb + positions[name], struct.pack(f"<{len(words)}I", *words))
                    positions[name] += 4 * len(words)
                    wr(user, positions[name])
                    assert int(qt(f"readl {mmio + user + 4:#x}"), 16) == positions[name]

                def check(name, expected):
                    screenshot = out / (name + ".ppm")
                    qmp("screendump", filename=str(screenshot))
                    header, data = screenshot.read_bytes().split(b"\n255\n", 1)
                    assert header.split() == [b"P6", b"32", b"24"], header
                    assert data == expected, f"Pixel mismatch in {name}"

                def frame(left=0, top=0, overlay=False, rgb=(128, 0, 127)):
                    return bytes(v for y in range(24) for x in range(32)
                                 for v in (rgb if overlay and left <= x < left + 12
                                           and top <= y < top + 12 else (0, 0, 255)))

                def position(x, y):
                    return (x & 0xffff) | ((y & 0xffff) << 16)

                # Route the display interrupt through the T239 machine's GIC.
                qt("writel 0x0800011c 4")
                qt("writel 0x08000000 1")

                def read_reg(off):
                    return int(qt(f"readl {mmio + off:#x}"), 16)

                def assert_display_irq(asserted):
                    pending = int(qt("readl 0x0800021c"), 16)
                    assert bool(pending & 4) == asserted, hex(pending)

                def finish_modeset(expect_clock=False):
                    for stage in (1, 2, 4):
                        assert read_reg(0x1860) == stage
                        assert read_reg(0x1c30) == stage
                        heads = read_reg(0x7ac)
                        assert heads & 0x1000, hex(heads)
                        assert bool(heads & 0x10000) == expect_clock, hex(heads)
                        assert_display_irq(True)
                        wr(0x1860, stage)
                        assert_display_irq(False)
                        wr(0x7ac, 0)
                        wr(0x7a8, 1 << 31)
                    assert read_reg(0x1860) == 0

                wr(0x1cf0, 7)
                wr(0x1db0, 7)

                put(phys + image, struct.pack("<I", 0x000000ff) * (32 * 24))
                put(phys + image + 0x1000, struct.pack("<I", 0x80ff0000) * (16 * 12))
                submit("core", (0x208, core_notify_handle), (0x20c, 0x1060),
                       (0x204c, 24 << 16 | 32), (0x200, 0))
                # RM can send another core update while the modeset is pending.
                submit("core", (0x20c, 0x1070), (0x200, 0))
                finished = struct.pack("<I", 2 << 30)
                assert get(phys + notify + 0x60, 4) == bytes(4)
                assert get(phys + notify + 0x70, 4) == finished
                finish_modeset()
                assert get(phys + notify + 0x60, 4) == finished
                submit("core", (0x20c, 0))
                # Let updates tear: they apply at once instead of at the vertical blank.
                submit("base", (0x308, 0x10))
                submit("overlay", (0x308, 0x10))
                submit("base", (0x224, 24 << 16 | 32), (0x22c, 0xe6), (0x230, 2),
                       (0x240, handle), (0x260, 0), (0x2ec, 200 << 4), (0x200, 0))
                check("nvdisplay-multi-base", frame())

                submit("position", (0x208, position(5, 4)), (0x200, 3))
                submit("overlay", (0x224, 12 << 16 | 12), (0x22c, 0xcf), (0x230, 1),
                       (0x240, overlay_handle), (0x260, 0x10), (0x2ec, 100 << 4),
                       (0x21c, notify_handle), (0x220, 0x20),
                       (0x2f0, 255), (0x2f4, 0x7755), (0x200, 0x1000))
                check("nvdisplay-multi-alpha", frame(5, 4, True))
                assert struct.unpack("<II", get(phys + notify + 0x20, 8)) == (0x40000001, 0xfeedface)

                submit("overlay", (0x2ec, 250 << 4), (0x200, 0))
                check("nvdisplay-multi-depth", frame())
                submit("overlay", (0x2ec, 100 << 4), (0x200, 0))

                submit("position", (0x208, position(-4, -2)), (0x200, 3))
                check("nvdisplay-multi-position-pending", frame(5, 4, True))
                submit("overlay", (0x200, 0x1000))
                check("nvdisplay-multi-clip", frame(-4, -2, True))

                put(phys + notify + 0x20, bytes(4))
                submit("overlay", (0x2f0, 128), (0x200, 0x1000), (0x2f0, 255))
                assert get(phys + notify + 0x20, 4) == bytes(4)
                check("nvdisplay-multi-window-pending-first", frame(-4, -2, True))
                submit("position", (0x208, position(8, 5)), (0x200, 3))
                check("nvdisplay-multi-interlocked-submission", frame(8, 5, True, rgb=(64, 0, 191)))
                assert struct.unpack("<I", get(phys + notify + 0x20, 4))[0] >> 30 == 1
                submit("overlay", (0x200, 0))

                submit("position", (0x208, position(27, 21)), (0x200, 1))
                check("nvdisplay-multi-move", frame(27, 21, True))

                submit("core", (0x1080, 1), (0x200, 0))
                check("nvdisplay-multi-owner", frame())
                submit("core", (0x1080, 0), (0x200, 0))
                check("nvdisplay-multi-reassign", frame(27, 21, True))

                # A failing DMA keeps the last frame, but the update still begins.
                pte(leaf, (image + 0x1000) >> 12, 0)
                put(phys + notify + 0x20, bytes(4))
                submit("overlay", (0x200, 0))
                assert struct.unpack("<I", get(phys + notify + 0x20, 4))[0] >> 30 == 1
                check("nvdisplay-multi-dma-fault", frame(27, 21, True))
                submit("overlay", (0x240, 0), (0x200, 0))
                check("nvdisplay-multi-disable", frame())

                # Use an asymmetric gradient so reversed axes and column order
                # cannot pass by moving a solid-color rectangle.
                rgb_pixels = [(x * 7, y * 9, (x + y) * 3)
                              for y in range(24) for x in range(32)]
                put(phys + image, bytes(v for r, g, b in rgb_pixels for v in (b, g, r, 0)))
                submit("base", (0x33C, 3), (0x200, 0))
                check("nvdisplay-scan-reverse", bytes(v for rgb in reversed(rgb_pixels) for v in rgb))
                submit("core", (0x204C, 32 << 16 | 24), (0x200, 0))
                finish_modeset()
                submit("base", (0x33C, 5), (0x2A4, 32 << 16 | 24), (0x200, 0))
                check("nvdisplay-portrait-panel", bytes(v for rgb in rgb_pixels for v in rgb))

                # Store the same gradient as Turing color sectors within 64x8 GOBs.
                tiled = bytearray(32 * 24 * 4)
                sector_order = ((0, 2, 8, 10), (1, 3, 9, 11),
                                (4, 6, 12, 14), (5, 7, 13, 15))
                for i, (r, g, b) in enumerate(rgb_pixels):
                    y, x = divmod(i, 32)
                    gob = (y // 8) * 2 + x // 16
                    sector = sector_order[(y % 8) // 2][(x % 16) // 4]
                    offset = 512 * gob + 32 * sector + (y % 2) * 16 + (x % 4) * 4
                    tiled[offset:offset + 4] = bytes((b, g, r, 0))
                put(phys + inst + 0x2000, struct.pack("<I", 3 | (1 << 20)))
                put(phys + image, tiled)
                submit("base", (0x228, 0), (0x200, 0))
                check("nvdisplay-turing-sectors", bytes(v for rgb in rgb_pixels for v in rgb))

                put(phys + inst + 0x2000, image_ctx)

                put(phys + image, struct.pack("<I", 0x000000ff) * (32 * 24))
                submit("core", (0x204C, 24 << 16 | 32), (0x200, 0))
                finish_modeset()
                submit("base", (0x33C, 0), (0x2A4, 0), (0x200, 0))
                check("nvdisplay-scan-reset", frame())

                submit("core", (0x200c, 76800), (0x2064, 24 << 16 | 32), (0x200, 0))
                finish_modeset(expect_clock=True)
                qmp("cont")
                frame_events = 0x6C
                wr(0x6364, 0xc0180000)      # 24 more lines from the next frame on
                qt("clock_step 9999999")
                assert read_reg(0x1800) == 0
                assert read_reg(0x6364) == 0xc0180000
                qt("clock_step 1")
                assert read_reg(0x1800) == frame_events
                assert read_reg(0x6364) == 0x40180000
                wr(0x1800, frame_events)
                wr(0x6364, 0x80000000)      # and off again after that frame
                qt("clock_step 19999999")
                assert read_reg(0x1800) == 0
                qt("clock_step 1")
                assert read_reg(0x1800) == frame_events
                assert read_reg(0x6364) == 0
                assert read_reg(0x1ec0) == 0
                assert_display_irq(False)

                wr(0x1cc0, 4)
                wr(0x1d80, 4)
                assert read_reg(0x1c00) == 4
                assert read_reg(0x1ec0) == 1
                assert_display_irq(True)
                wr(0x1800, 0)
                assert read_reg(0x1800) == frame_events
                wr(0x1800, 4)
                assert read_reg(0x1ec0) == 0
                assert_display_irq(False)
                non_vblank = frame_events & ~4
                assert read_reg(0x1800) == non_vblank
                wr(0x1cc0, non_vblank)
                wr(0x1d80, non_vblank)
                assert read_reg(0x1c00) == non_vblank
                assert_display_irq(True)
                wr(0x1800, non_vblank)
                assert_display_irq(False)
                qt("clock_step 10000000")
                assert read_reg(0x1ec0) == 1
                assert_display_irq(True)

                # A non-tearing update waits for the vertical blank to release.
                put(phys + notify + 0x80, bytes(8))
                submit("overlay", (0x308, 0), (0x218, notify_handle), (0x20c, 0x8808),
                       (0x214, 7), (0x23c, 0), (0x200, 1))
                assert get(phys + notify + 0x80, 8) == bytes(8)
                qt("clock_step 9999999")
                assert get(phys + notify + 0x80, 8) == bytes(8)
                qt("clock_step 1")
                assert get(phys + notify + 0x80, 8) == struct.pack("<Q", 7)
                submit("overlay", (0x308, 0x10), (0x218, 0))
                wr(0x1858, 2)

                wr(0x1800, frame_events)
                submit("core", (0x200c, 0), (0x200, 0))
                finish_modeset(expect_clock=True)
                qt("clock_step 100000000")
                assert read_reg(0x1800) == 0
                assert_display_irq(False)

                wr(0x1cf0, 0x100)
                wr(0x1db0, 0x100)
                pte(leaf, (image + 0x1000) >> 12, (phys + image + 0x1000) | 3)
                submit("overlay", (0x240, overlay_handle), (0x220, 0x21), (0x200, 0))
                assert read_reg(0x1858) == 2
                assert read_reg(0x1c30) == 0x100
                assert read_reg(0x1ec0) == 0x1000
                assert_display_irq(True)
                wr(0x1858, 1)
                assert read_reg(0x1858) == 2
                wr(0x1858, 2)
                assert read_reg(0x1ec0) == 0
                assert_display_irq(False)
                # The matched immediate update publishes the window's DMA release.
                put(phys + notify + 0x80, bytes(8))
                submit("overlay", (0x218, notify_handle), (0x20c, 0x8808),
                       (0x214, 0x89abcdef), (0x23c, 0x01234567), (0x200, 0x1001))
                assert get(phys + notify + 0x80, 8) == bytes(8)
                submit("position", (0x200, 3))
                assert get(phys + notify + 0x80, 8) == struct.pack("<Q", 0x0123456789abcdef)

                # An update that cannot be displayed (format 0x35, then an unknown
                # surface) still latches and releases: the driver counts releases.
                submit("overlay", (0x22c, 0x35), (0x214, 1), (0x23c, 0), (0x200, 1))
                assert get(phys + notify + 0x80, 8) == struct.pack("<Q", 1)
                submit("overlay", (0x22c, 0xcf), (0x240, 0x7777), (0x214, 2), (0x200, 1))
                assert get(phys + notify + 0x80, 8) == struct.pack("<Q", 2)
                submit("overlay", (0x240, overlay_handle))

                # This context DMA is 256 bytes long. Slot 16 must leave it untouched.
                put(phys + notify + 0x100, bytes(8))
                submit("overlay", (0x20c, 0x8810), (0x200, 1))
                assert get(phys + notify + 0x100, 8) == bytes(8)

                print("Display modeset, vblank, and window awaken events reached GIC IRQ 226 and acknowledged cleanly.")
                print("T239 NVDisplay passed two-window composition, channel interlock,")
                print("ownership, clipping, and DMA notification checks.")
                # GSP display scheduling consumes a request timeline through
                # a read-only BAR2 alias and releases the corresponding fence.
                gpu = 0x17000000
                gpu_inst, l3, l2, l1, l0, pt = range(0x81003000, 0x81009000, 0x1000)
                req, done = 51, 71
                request = 0x60000000 + req * 0x10000
                completion = 0x60000000 + done * 0x10000
                req_va, done_va = 0x7FE1000, 0x7FC1000
                put(gpu_inst + 0x200, struct.pack("<Q", l3 | 0x407))
                for table, next_table in ((l3, l2), (l2, l1), (l1, l0)):
                    pte(table, 0, (next_table >> 4) | 0xE)
                pte(l0, ((req_va >> 21) & 0xFF) * 2 + 1, (pt >> 4) | 0xE)
                pte(pt, (req_va >> 12) & 0x1FF, (request >> 4) | 0x4F)
                pte(pt, (done_va >> 12) & 0x1FF, (completion >> 4) | 0xF)
                qt(f"writel {gpu + 0x1714:#x} {0xB0000000 | (gpu_inst >> 12):#x}")
                qt(f"writel {gpu + 0x110100:#x} 2")
                qt(f"writel {gpu + 0x110ac0:#x} 0x01010000")
                for value in (0x2410, 1000000, 1, req_va, 0, 2, 1, done_va, 0):
                    qt(f"writel {gpu + 0x110ac4:#x} {value:#x}")
                qt(f"writel {gpu + 0x110c00:#x} 0x10024")
                for value in (19, 35):
                    qt(f"writel {0x13e48080 + req * 4:#x} {value:#x}")
                    qt("clock_step 1000000")
                    assert int(qt(f"readl {completion:#x}"), 16) == value
                qt("clock_step 1000000")
                assert int(qt(f"readl {completion:#x}"), 16) == 35
                print("GSP scheduler completed both guest-mapped BAR2 syncpoint requests.")

                # vi2 routes the GSP completion (syncpoint 4) to VM5 line 1.
                vm3 = 0x13E70000
                vm5 = 0x13E90000
                gicd = 0x08000000
                irq0 = 392
                irq_word, irq_bit = divmod(irq0, 32)
                pending = gicd + 0x200 + 4 * irq_word
                qt(f"writel {gicd + 0x100 + 4 * irq_word:#x} {3 << irq_bit:#x}")
                qt(f"writel {vm5 + 0x9098:#x} 1")
                qt(f"writel {vm5 + 0x6E8C:#x} 0x10")
                # Another VM can initialize the same syncpoint's threshold.
                qt(f"writel {vm3 + 0x9098:#x} 99")
                qt(f"writel {vm3 + 0x6E8C:#x} 0x10")
                assert int(qt(f"readl {vm5 + 0x9098:#x}"), 16) == 1
                assert not (int(qt(f"readl {pending:#x}"), 16) & (3 << irq_bit))
                qt(f"writel {vm5 + 0x6654:#x} 1")
                qt("writel 0x60040000 1")
                assert int(qt(f"readl {vm5 + 0x6600:#x}"), 16) == 0x10
                assert int(qt(f"readl {vm3 + 0x6600:#x}"), 16) == 0
                assert (int(qt(f"readl {pending:#x}"), 16) >> irq_bit) & 3 == 2
                qt(f"writel {vm5 + 0x6654:#x} 0")
                assert (int(qt(f"readl {pending:#x}"), 16) >> irq_bit) & 3 == 1
                qt(f"writel {vm5 + 0x9098:#x} 2")
                qt(f"writel {vm5 + 0x6600:#x} 0x10")
                assert int(qt(f"readl {vm5 + 0x6600:#x}"), 16) == 0
                assert not (int(qt(f"readl {pending:#x}"), 16) & (3 << irq_bit))
                print("Host1x routed and acknowledged the GSP completion interrupt.")

                qmp("quit")
                vm.wait(timeout=5)
        finally:
            if vm.poll() is None:
                vm.terminate()



def main():
    repo = Path(__file__).resolve().parents[2]
    binary = "qemu-system-aarch64.exe" if os.name == "nt" else "qemu-system-aarch64"
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", type=Path, default=repo / "build" / binary)
    parser.add_argument("--output-dir", type=Path, help="Keep the screenshots and QEMU log here")
    args = parser.parse_args()

    if args.output_dir:
        out = args.output_dir.resolve()
        out.mkdir(parents=True, exist_ok=True)
        run_display_test(repo, args.qemu.resolve(), out)
    else:
        with tempfile.TemporaryDirectory(prefix="t239-nvdisplay-") as temp:
            run_display_test(repo, args.qemu.resolve(), Path(temp))


if __name__ == "__main__":
    main()
