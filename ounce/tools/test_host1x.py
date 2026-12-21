# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise T239 host1x channels and the VIC blit with synthetic surfaces.

A VM5 channel waits for a syncpoint, runs a VIC blit from a gather and
increments another syncpoint. Checks the pixels, scaling, colour order,
both GOB sector layouts and that the wait holds the job back.
"""

import argparse
import os
import random
import socket
import struct
import subprocess
import time
from pathlib import Path

W, H = 48, 24
STREAM = 32                 # The first of VM5's four SMMU streams
VM5 = 0x13e40000 + 5 * 0x10000
CH = VM5 + 19 * 0x100
PHYS = 0x82000000
PB, GATHER, CONFIG, SRC, DST = 0x10000, 0x11000, 0x12000, 0x20000, 0x30000


def spread(value, mask):
    out = 0
    for bit in range(12):
        if mask >> bit & 1:
            out |= (value & 1) << bit
            value >>= 1
    return out


def block_offset(x, y, gobs, bh, gpu):
    xm, ym = (0x14f, 0xb0) if gpu else (0x12f, 0xd0)
    return ((y >> (3 + bh)) * (gobs << (9 + bh)) + ((x * 4 >> 6) << (9 + bh)) +
            ((y >> 3 & ((1 << bh) - 1)) << 9) + spread(x * 4 & 63, xm) + spread(y & 7, ym))


def tile(pixels, w, h, bh, gpu):
    gobs = (w * 4 + 63) // 64
    rows = -(-h // (8 << bh)) * (8 << bh)
    data = bytearray(gobs * 64 * rows)
    for y in range(h):
        for x in range(w):
            struct.pack_into("<I", data, block_offset(x, y, gobs, bh, gpu), pixels[y][x])
    return bytes(data)


def run(repo, qemu, out):
    env = os.environ.copy()
    flags = 0
    if os.name == "nt":
        env["PATH"] = "C:/msys64/ucrt64/bin" + os.pathsep + env["PATH"]
        flags = subprocess.CREATE_NO_WINDOW
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]
    out.mkdir(parents=True, exist_ok=True)
    with (out / "host1x-qemu.log").open("w") as err, subprocess.Popen([
        str(qemu),
        "-machine", "virt,virtualization=on,gic-version=2,num-spis=672,t239-memmap=on",
        "-accel", "qtest", "-cpu", "max", "-smp", "4", "-m", "4G", "-S", "-nodefaults",
        "-display", "none", "-L", str(repo / "pc-bios"),
        "-qtest", f"tcp:127.0.0.1:{port},server=on,wait=off",
    ], stdin=subprocess.DEVNULL, stdout=err, stderr=err, cwd=out, env=env,
       creationflags=flags) as vm:
        try:
            for _ in range(100):
                try:
                    conn = socket.create_connection(("127.0.0.1", port), timeout=1)
                    break
                except OSError:
                    time.sleep(0.05)
            else:
                raise RuntimeError("Qtest did not accept the connection")
            conn.settimeout(20)
            with conn, conn.makefile("rwb", buffering=0) as io:
                def qt(command):
                    io.write(command.encode() + b"\n")
                    while True:
                        line = io.readline().decode().strip()
                        if line.startswith("IRQ"):
                            continue
                        assert line.startswith("OK"), f"{command[:60]} -> {line}"
                        return line[2:].strip()

                def put(iova, data):
                    qt(f"write {PHYS + iova:#x} {len(data)} 0x{data.hex()}")

                def get(iova, size):
                    return bytes.fromhex(qt(f"read {PHYS + iova:#x} {size}").removeprefix("0x"))

                def syncpt(n):
                    return int(qt(f"readl {VM5 + 0x8080 + 4 * n:#x}"), 16)

                root, mid, leaf = 0x81000000, 0x81001000, 0x81002000
                qt(f"writeq {root:#x} {mid | 1:#x}")
                qt(f"writeq {mid:#x} {leaf | 1:#x}")
                for va in range(0x10000, 0x40000, 0x1000):
                    qt(f"writeq {leaf + (va >> 12) * 8:#x} {(PHYS + va) | 7:#x}")
                qt(f"writeq {0x12000100 + 8 * STREAM:#x} {root | 1:#x}")

                qt(f"writel {CH + 0x18:#x} {PB + 0x1000:#x}")
                qt(f"writel {CH + 0x08:#x} {PB:#x}")
                qt(f"writel {CH + 0x20:#x} 7")
                qt(f"writel {CH + 0x20:#x} 0")
                assert int(qt(f"readl {CH + 0x10:#x}"), 16) == PB
                position = 0

                def job(wait, done, fmt_in, fmt_out, gpu, src_rect, dst_rect):
                    nonlocal position
                    config = [0] * 0x100
                    config[1] = fmt_out
                    config[2:5] = [(W - 1) << 16, (H - 1) << 16, (H - 1) << 16 | (W - 1)]
                    config[0x80] = 1
                    config[0x82] = fmt_in
                    config[0x83:0x87] = [v << 16 for v in src_rect]
                    config[0x87:0x8a] = [dst_rect[1] << 16 | dst_rect[0],
                                         dst_rect[3] << 16 | dst_rect[2],
                                         (H - 1) << 16 | (W - 1)]
                    put(CONFIG, struct.pack("<256I", *config))
                    sector = 1 << 31 if gpu else 0
                    methods = [(0x708, CONFIG >> 8), (0x1200, sector | SRC >> 8),
                               (0x720, sector | DST >> 8), (0x300, 0x100)]
                    gather = [w for m, v in methods for w in (0x10100002, m >> 2, v)]
                    put(GATHER, struct.pack(f"<{len(gather)}I", *gather))
                    words = [0x00000040, 0x304e0001, wait[1], 0x30500001, wait[0],
                             0x00001740, 0x60000000 | len(gather), GATHER,
                             0x20000001, 1 << 10 | done]
                    put(PB + position, struct.pack(f"<{len(words)}I", *words))
                    position += 4 * len(words)
                    qt(f"writel {CH + 0x08:#x} {PB + position:#x}")

                rng = random.Random(1)
                image = [[rng.getrandbits(24) for _ in range(W)] for _ in range(H)]
                full = (0, W - 1, 0, H - 1)
                blank = bytes(len(tile(image, W, H, 1, True)))

                # Held back until syncpoint 7 reaches 1, then RGBX -> RGBA.
                for gpu in (True, False):
                    put(SRC, tile(image, W, H, 1, gpu))
                    put(DST, blank)
                    turn = syncpt(7) + 1
                    job((7, turn), 40, 0x00014023, 0x0001401f, gpu, full, full)
                    assert syncpt(40) == turn - 1 and get(DST, len(blank)) == blank, "wait ignored"
                    qt(f"writel {VM5 + 0x6400:#x} {1 << 7:#x}")
                    assert syncpt(40) == turn, "job did not finish"
                    assert int(qt(f"readl {CH + 0x10:#x}"), 16) == PB + position
                    expected = [[v | 0xff000000 for v in row] for row in image]
                    assert get(DST, len(blank)) == tile(expected, W, H, 1, gpu), f"copy gpu={gpu}"

                # The left half doubled in width into BGRA, bottom half untouched.
                put(DST, blank)
                job((7, 1), 40, 0x0001401f, 0x00014020, False,
                    (0, W // 2 - 1, 0, H // 2 - 1), (0, W - 1, 0, H // 2 - 1))
                expected = [[0] * W for _ in range(H)]
                for y in range(H // 2):
                    for x in range(W):
                        v = image[y][x // 2]
                        expected[y][x] = v & 0xff00 | (v & 0xff) << 16 | v >> 16
                assert syncpt(40) == 3
                assert get(DST, len(blank)) == tile(expected, W, H, 1, False), "scaled BGRA"
        finally:
            vm.kill()
            vm.wait()
    print("host1x channel and VIC blit: passed")


def main():
    repo = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", type=Path, default=repo / "build/qemu-system-aarch64.exe")
    parser.add_argument("--out", type=Path, default=repo / "ounce/logs")
    args = parser.parse_args()
    run(repo, args.qemu.resolve(), args.out.resolve())


if __name__ == "__main__":
    main()
