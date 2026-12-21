# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the T239 APE audio path with synthetic streams and ADSP code.

Plays queued buffers through ADMA, ADMAIF and AXBAR to the codec's I2S and
checks their pace, interrupts, position and the samples in a WAV file, then
capture and ring transfers. A second VM runs a small ADSP program to check
the end of transfer interrupt at the AGIC and the ADSP idle status that
audio waits for before sleep. The last test snapshots a running transfer.
"""

import argparse
import json
import math
import os
import socket
import struct
import subprocess
import tempfile
import time
from contextlib import contextmanager
from pathlib import Path

AXBAR = 0x0a000000
I2S3 = 0x0a040000
ADMAIF = 0x0a5c0000
ADMA = 0x0a600000
CHAN = 0x0a610000
AMISC = 0x0a700000
AGICD = 0x0abb1000
PHYS, IOVA = 0x82000000, 0xd0000000
CIF_S16_STEREO = 0x40113300
MS = 1_000_000


@contextmanager
def machine(repo, qemu, out, name, *extra):
    env = os.environ.copy()
    env["T239_TRACE_AUDIO"] = "1"
    flags = 0
    if os.name == "nt":
        env["PATH"] = "C:/msys64/ucrt64/bin" + os.pathsep + env["PATH"]
        flags = subprocess.CREATE_NO_WINDOW
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]
    log = out / f"{name}-qemu.log"
    with log.open("w") as err, subprocess.Popen([
        str(qemu),
        "-machine", "virt,virtualization=on,gic-version=2,num-spis=672,t239-memmap=on",
        "-cpu", "max", "-smp", "4", "-m", "4G", "-nodefaults",
        "-display", "none", "-L", str(repo / "pc-bios"),
        "-qtest", f"tcp:127.0.0.1:{port},server=on,wait=off", *extra,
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
                raise RuntimeError(f"Qtest did not accept the connection:\n{log.read_text()}")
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

                # SMMU stream 1 (the ADSP's): 256 KiB at IOVA.
                root, mid, leaf = 0x81000000, 0x81001000, 0x81002000
                qt(f"writeq {root + (IOVA >> 30) * 8:#x} {mid | 1:#x}")
                qt(f"writeq {mid + (IOVA >> 21 & 0x1ff) * 8:#x} {leaf | 1:#x}")
                for page in range(64):
                    qt(f"writeq {leaf + page * 8:#x} {(PHYS + page * 0x1000) | 7:#x}")
                qt(f"writeq 0x12000108 {root | 1:#x}")
                yield qt
        finally:
            if vm.poll() is None:
                vm.terminate()
            vm.wait(10)


def accessors(qt):
    def w(addr, value):
        qt(f"writel {addr:#x} {value:#x}")

    def r(addr):
        return int(qt(f"readl {addr:#x}"), 16)

    return w, r


def open_playback(w, r):
    """The firmware's sequence: ADMAIF1 to I2S3."""
    w(ADMA + 4, 1)
    assert r(ADMA + 4) == 0
    w(ADMA, 1)
    w(ADMAIF + 0xd04, 1)
    assert r(ADMAIF + 0xd04) == 0
    w(ADMAIF + 0xd00, 1)
    w(I2S3 + 0x84, 1)
    assert r(I2S3 + 0x84) == 0
    w(AXBAR + 0x48, 1)
    w(I2S3 + 0x20, 0x03113300)
    w(I2S3 + 0x80, 1)
    w(ADMAIF + 0x520, CIF_S16_STEREO)
    w(CHAN + 0x24, 0x08004102)
    w(CHAN + 0x28, 0x00700041)
    w(ADMAIF + 0x500, 1)
    w(I2S3 + 0x00, 1)
    assert r(I2S3 + 0x0c) & 1 and r(ADMAIF + 0x50c) & 1


def submit(w, chan, reg, iova, size):
    w(chan + 0x1c, 1)
    w(chan + reg, iova)
    w(chan + 0x44, size)
    w(chan, 1)


def test_streams(repo, qemu, out):
    wav = out / "out.wav"
    size, buffers = 960, 40         # 5 ms of 48 kHz 16-bit stereo each
    pcm = b"".join(struct.pack("<hh", round(12000 * math.sin(i / 12)), i % 7001 - 3500)
                   for i in range(size * buffers // 4))
    with machine(repo, qemu, out, "audio-streams", "-accel", "qtest",
                 "-audiodev", f"wav,id=wav0,path={wav.name},out.frequency=48000",
                 "-global", "t239-ape-audio.audiodev=wav0") as qt:
        w, r = accessors(qt)
        now = [0]

        def step(ns):
            now[0] += ns
            qt(f"clock_step {ns}")

        open_playback(w, r)
        qt(f"write {PHYS:#x} {len(pcm)} 0x{pcm.hex()}")
        for n in range(buffers):
            submit(w, CHAN, 0x34, IOVA + n * size, size)
            assert r(CHAN + 0x10) == 0 and r(CHAN + 0x0c) == 1
            # Queued 1 ms late: the buffer still ends 5 ms after the last one.
            step(2 * MS)
            left = r(CHAN + 0x30)
            assert abs(left - (576 if n == 0 else 384)) <= 4, (n, left)
            step((5 if n == 0 else 4) * MS - 2 * MS - 1000)
            assert r(CHAN + 0x10) == 0, n
            step(1000)
            assert r(CHAN + 0x10) == 1 and r(CHAN + 0x0c) == 0 and r(CHAN) == 0, n
            step(MS)
        assert r(CHAN + 0x54) == buffers

        # Capture (ADMAIF2, ADMA channel 1): silence, 10 ms.
        chan = CHAN + 0x100
        qt(f"memset {PHYS + 0x30000:#x} 0x1000 0x55")
        w(ADMAIF + 0x60, CIF_S16_STEREO)
        w(chan + 0x24, 0x00802102)
        w(ADMAIF + 0x40, 1)
        submit(w, chan, 0x3c, IOVA + 0x30000, 1920)
        step(9 * MS)
        assert r(chan + 0x10) == 0
        step(MS)
        assert r(chan + 0x10) == 1
        data = bytes.fromhex(qt(f"read {PHYS + 0x30000:#x} 0x1000").removeprefix("0x"))
        assert data == bytes(1920) + b"\x55" * (0x1000 - 1920)

        # Ring (continuous) transfer: an interrupt per lap, and a position.
        w(CHAN + 0x24, 0x08004202)
        submit(w, CHAN, 0x34, IOVA, 1920)
        for lap in range(3):
            step(10 * MS)
            assert abs(r(CHAN + 0x30) - 1920) <= 4 or r(CHAN + 0x30) <= 4
            assert r(CHAN + 0x10) == 1 and r(CHAN + 0x0c) == 1
            w(CHAN + 0x1c, 1)
            assert r(CHAN + 0x10) == 0
        step(5 * MS)
        assert abs(r(CHAN + 0x30) - 960) <= 4
        w(CHAN, 0)
        assert r(CHAN + 0x0c) == 0

        # Repeated late buffers must still contribute to the peak report.
        w(CHAN + 0x24, 0x08004102)
        for _ in range(24):
            step(50 * MS)
            submit(w, CHAN, 0x34, IOVA, size)
            step(5 * MS)
        w(I2S3, 0)
        assert r(I2S3 + 0x0c) & 1 == 0
        step(400 * MS)
    data = wav.read_bytes()[44:]
    start = data.find(pcm[0x100:0x140])
    assert start >= 0x100, "The played samples are not in the WAV file"
    start -= 0x100
    assert data[start:start + len(pcm)] == pcm, "The WAV file differs from the played samples"
    log = (out / "audio-streams-qemu.log").read_text()
    assert "ch0 start: out ADMAIF1 I2S3, 48000 Hz, 2 channels" in log, log
    assert any("ch0 out ADMAIF1 I2S3:" in line and "peak 0/" not in line
               for line in log.splitlines()), "Late playback erased the peak report"
    print("Playback pace, interrupts, position, samples, capture and ring transfers pass")


def test_adsp(repo, qemu, out):
    """No audio backend: transfers must complete all the same."""
    mailbox = 0x8000
    code = [
        0xee114f10,     # mrc p15, 0, r4, c1, c0, 0
        0xe3844004,     # orr r4, r4, #4                Data cache on
        0xee014f10,     # mcr p15, 0, r4, c1, c0, 0
        0xee102fb0,     # mrc p15, 0, r2, c0, c0, 5
        0xe2122003,     # ands r2, r2, #3
        0x1a000007,     # bne park
        0xe59f0024,     # ldr r0, =AGICD
        0xe59f1024,     # ldr r1, =mailbox
        0xe5902204,     # poll: ldr r2, [r0, #0x204]    ISPENDR for 32-63
        0xe5812000,     # str r2, [r1]
        0xe5913004,     # ldr r3, [r1, #4]
        0xe3530000,     # cmp r3, #0
        0x0afffffa,     # beq poll
        0xe1a00000,     # nop
        0xe10f0000,     # park: mrs r0, cpsr
        0xe320f003,     # wfi
        0xeafffffd,     # b wfi
        AGICD,
        IOVA + mailbox,
    ]
    with machine(repo, qemu, out, "audio-adsp",
                 "-device", "loader,addr=0x84000000,data=0xeafffffe14000000,data-len=8,cpu-num=0",
                 ) as qt:
        w, r = accessors(qt)

        def wait(what, get, value):
            for _ in range(200):
                if get() == value:
                    return
                time.sleep(0.01)
            raise RuntimeError(f"{what}: {get():#x}, expected {value:#x}")

        qt(f"write {PHYS:#x} {4 * len(code)} 0x{struct.pack(f'<{len(code)}I', *code).hex()}")
        qt(f"memset {PHYS + mailbox:#x} 8 0")
        w(0x0a740700, 0xe59ff018)
        w(0x0a740720, IOVA)
        w(0x12010000, 0x40001402)
        w(0x12010004, 2)

        open_playback(w, r)
        submit(w, CHAN, 0x34, IOVA + 0x10000, 960)
        wait("AdmaEot0 at the AGIC", lambda: r(PHYS + mailbox), 1)
        assert r(AMISC + 0x14) == 0
        w(CHAN + 0x1c, 1)
        chan = CHAN + 0x500
        w(chan + 0x24, 0x08004102)
        submit(w, chan, 0x34, IOVA + 0x10000, 960)
        wait("AdmaEot5 at the AGIC", lambda: r(PHYS + mailbox) & 0x20, 0x20)

        first = r(AMISC + 0x50) << 32 | r(AMISC + 0x4c)
        time.sleep(0.1)
        ticks = (r(AMISC + 0x50) << 32 | r(AMISC + 0x4c)) - first
        assert 31_250_000 // 12 < ticks, ticks

        w(PHYS + mailbox + 4, 1)            # all four cores now sit in WFI
        wait("ADSP L2 idle and clock stopped", lambda: r(AMISC + 0x14), 0xc0000000)
    print("ADMA interrupts at the AGIC, system counter and ADSP idle status pass")


def test_snapshot(repo, qemu, out):
    """Save during a transfer; it must finish in the restored VM."""
    def qmp(port, *commands):
        with socket.create_connection(("127.0.0.1", port), timeout=20) as conn:
            with conn.makefile("rw") as io:
                io.readline()
                for command in ({"execute": "qmp_capabilities"}, *commands):
                    io.write(json.dumps(command) + "\n")
                    io.flush()
                    while "return" not in (reply := json.loads(io.readline())):
                        assert "error" not in reply, reply
                    result = reply["return"]
                return result

    def migrated(port):
        for _ in range(200):
            status = qmp(port, {"execute": "query-migrate"}).get("status")
            assert status != "failed"
            if status == "completed":
                return
            time.sleep(0.05)
        raise RuntimeError("The snapshot did not complete")

    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]
    control = ("-qmp", f"tcp:127.0.0.1:{port},server=on,wait=off",
               "-device", "loader,addr=0x84000000,data=0x1400000014000000,data-len=8,cpu-num=0")
    snapshot = {"uri": "file:audio.snap"}
    size = 192000                   # one second
    with machine(repo, qemu, out, "audio-save", *control) as qt:
        w, r = accessors(qt)
        open_playback(w, r)
        submit(w, CHAN, 0x34, IOVA, size)
        qmp(port, {"execute": "stop"}, {"execute": "migrate", "arguments": snapshot})
        migrated(port)
        left = r(CHAN + 0x30)
        assert 0 < left <= size and r(CHAN + 0x0c) == 1
    with machine(repo, qemu, out, "audio-restore", *control, "-incoming", "defer") as qt:
        w, r = accessors(qt)
        qmp(port, {"execute": "migrate-incoming", "arguments": snapshot})
        migrated(port)
        assert r(I2S3) == 1 and r(ADMAIF + 0x520) == CIF_S16_STEREO
        qmp(port, {"execute": "cont"})
        assert r(CHAN + 0x30) <= left
        for _ in range(300):
            if r(CHAN + 0x10):
                break
            time.sleep(0.01)
        assert r(CHAN + 0x10) == 1 and r(CHAN + 0x0c) == 0 and r(CHAN + 0x54) == 1
    print("A transfer survives snapshot save and restore")


def main():
    repo = Path(__file__).resolve().parents[2]
    binary = "qemu-system-aarch64.exe" if os.name == "nt" else "qemu-system-aarch64"
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", type=Path, default=repo / "build" / binary)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="t239-audio-") as temp:
        test_streams(repo, args.qemu.resolve(), Path(temp))
        test_adsp(repo, args.qemu.resolve(), Path(temp))
        test_snapshot(repo, args.qemu.resolve(), Path(temp))


if __name__ == "__main__":
    main()
