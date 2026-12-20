# SPDX-License-Identifier: GPL-2.0-or-later
"""Boot four synthetic ADSP cores and check their banked timer PPIs."""

import argparse
import json
import os
import socket
import struct
import subprocess
import tempfile
import time
from pathlib import Path


def run_timer_test(repo, qemu, out):
    env = os.environ.copy()
    creationflags = 0
    if os.name == "nt":
        env["PATH"] = "C:/msys64/ucrt64/bin" + os.pathsep + env["PATH"]
        creationflags = subprocess.CREATE_NO_WINDOW

    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]

    with (out / "adsp-timer-test-qemu.log").open("w") as err, subprocess.Popen([
        str(qemu),
        "-machine", "virt,virtualization=on,gic-version=2,num-spis=672,t239-memmap=on",
        "-cpu", "max", "-smp", "4", "-m", "4G", "-S", "-nodefaults",
        "-display", "none",
        "-device", "loader,addr=0x84000000,data=0xd503207f,data-len=4,cpu-num=0", "-L", str(repo / "pc-bios"),
        "-qtest", f"tcp:127.0.0.1:{port},server=on,wait=off", "-qmp", "stdio",
    ], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=err, text=True,
       cwd=out, env=env, creationflags=creationflags) as vm:
        def qmp(command, **arguments):
            vm.stdin.write(json.dumps({"execute": command, "arguments": arguments}) + "\n")
            vm.stdin.flush()
            while True:
                line = vm.stdout.readline()
                if not line:
                    raise RuntimeError("QEMU closed QMP. See adsp-timer-test-qemu.log")
                result = json.loads(line)
                if "error" in result:
                    raise RuntimeError(result["error"])
                if "return" in result:
                    return result["return"]

        try:
            if not vm.stdout.readline():
                raise RuntimeError("QEMU did not start. See adsp-timer-test-qemu.log")
            qmp("qmp_capabilities")
            for attempt in range(25):
                try:
                    conn = socket.create_connection(("127.0.0.1", port), timeout=1)
                    break
                except OSError:
                    time.sleep(0.05)
            else:
                raise RuntimeError("Qtest did not accept the connection")

            conn.settimeout(5)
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

                iova = 0xd0000000
                phys = 0x82000000
                root, mid, leaf = 0x81000000, 0x81001000, 0x81002000

                def pte(table, index, entry):
                    put(table + index * 8, struct.pack("<Q", entry))

                pte(root, (iova >> 30) & 0x1ff, mid | 1)
                pte(mid, (iova >> 21) & 0x1ff, leaf | 1)
                pte(leaf, (iova >> 12) & 0x1ff, phys | 7)
                pte(leaf, ((iova >> 12) & 0x1ff) + 1, (phys + 0x1000) | 7)
                qt(f"writeq 0x12000108 {root | 1:#x}")

                code = [
                    0xee9f0f10, # mrc p15, 4, r0, c15, c0, 0  Read CBAR
                    0xe2801a01, # add r1, r0, #0x1000     GIC distributor
                    0xe3a02001, # mov r2, #1
                    0xe5812000, # str r2, [r1]             Enable group 0
                    0xe3a03202, # mov r3, #0x20000000
                    0xe5813100, # str r3, [r1, #0x100]     Enable per-core PPI 29
                    0xe3a030ff, # mov r3, #255
                    0xe5803104, # str r3, [r0, #0x104]     GICC priority mask
                    0xe5802100, # str r2, [r0, #0x100]     GICC group 0 enable
                    0xe3a03a01, # mov r3, #0x1000
                    0xe5803600, # str r3, [r0, #0x600]     Private timer load
                    0xe3a03005, # mov r3, #5
                    0xe5803608, # str r3, [r0, #0x608]     Enable timer and IRQ
                    0xe5903118, # ldr r3, [r0, #0x118]     GICC pending IRQ
                    0xe353001d, # cmp r3, #29
                    0x1afffffc, # bne poll
                    0xe590310c, # ldr r3, [r0, #0x10c]     GICC IAR
                    0xee104fb0, # mrc p15, 0, r4, c0, c0, 5
                    0xe2044003, # and r4, r4, #3           MPIDR Aff0
                    0xe3a0520d, # mov r5, #0xd0000000
                    0xe2855a01, # add r5, r5, #0x1000
                    0xe7853104, # str r3, [r5, r4, lsl #2] Report IRQ ID
                    0xe580260c, # str r2, [r0, #0x60c]     Clear timer status
                    0xe5803110, # str r3, [r0, #0x110]     GICC EOI
                    0xe320f003, # wfi
                    0xeafffffe, # b .
                ]
                blob = struct.pack("<" + "I" * len(code), *code)
                put(phys, blob)
                put(phys + 0x1000, bytes(16))
                qt("writel 0x0a740700 0xe59ff018")
                qt(f"writel 0x0a740720 {iova:#x}")
                qt("writel 0x12010000 0x40001402")
                qt("writel 0x12010004 2")
                qmp("cont")
                for attempt in range(100):
                    status = struct.unpack("<4I", get(phys + 0x1000, 16))
                    if status == (29,) * 4:
                        break
                    time.sleep(0.01)
                else:
                    print(qmp("human-monitor-command", **{"command-line": "info registers -a"}))
                    raise RuntimeError(f"Incorrect private timer routing: {status}")
                print("All four ADSP CPU banks acknowledged private timer PPI 29")
                qmp("quit")
        finally:
            if vm.poll() is None:
                vm.terminate()


def main():
    repo = Path(__file__).resolve().parents[2]
    binary = "qemu-system-aarch64.exe" if os.name == "nt" else "qemu-system-aarch64"
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", type=Path, default=repo / "build" / binary)
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix="t239-adsp-") as temp:
        run_timer_test(repo, args.qemu.resolve(), Path(temp))


if __name__ == "__main__":
    main()
