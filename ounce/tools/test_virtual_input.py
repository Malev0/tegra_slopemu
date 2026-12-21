# SPDX-License-Identifier: GPL-2.0-or-later
"""Check that the T239 virtual controllers deliver short keyboard taps."""

import argparse
import json
import os
import socket
import subprocess
from pathlib import Path

RIGHT_BUTTONS = 0x1fff000c
MS = 1_000_000


def test_presses(qmp, qt):
    def keys(*events):
        qmp("input-send-event", events=[
            {"type": "key", "data": {"key": {"type": "qcode", "data": key},
                                    "down": down}}
            for key, down in events
        ])

    def advance(ms):
        qt(f"clock_step {ms * MS}")

    def check(expected, label):
        actual = int(qt(f"readl {RIGHT_BUTTONS:#x}"), 16)
        assert actual == expected, f"{label}: expected {expected:#x}, got {actual:#x}"

    check(0, "initial state")
    keys(("z", True), ("z", False), ("ret", True), ("ret", False))
    advance(250)
    check(1, "first tap after a slow guest poll")
    advance(119)
    check(1, "minimum press duration")
    advance(1)
    check(0, "release between taps mapped to the same button")
    advance(31)
    check(0, "minimum release duration")
    advance(1)
    check(1, "second tap")
    advance(120)
    check(0, "second release")

    advance(32)
    keys(("z", True), ("z", True), ("ret", True), ("z", False))
    check(1, "alternate key holds A")
    advance(150)
    check(1, "held A lasts beyond the minimum")
    keys(("ret", False))
    check(0, "both keys released")
    advance(32)
    check(0, "no tap from auto-repeat or overlapping keys")


def run(repo, qemu):
    env = os.environ.copy()
    flags = 0
    if os.name == "nt":
        env["PATH"] = "C:/msys64/ucrt64/bin" + os.pathsep + env["PATH"]
        flags = subprocess.CREATE_NO_WINDOW
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]

    with subprocess.Popen([
        str(qemu),
        "-machine", "virt,virtualization=on,gic-version=2,num-spis=672,t239-memmap=on",
        "-accel", "qtest", "-cpu", "max", "-smp", "4", "-m", "4G",
        "-nodefaults", "-display", "none", "-L", str(repo / "pc-bios"),
        "-qtest", f"tcp:127.0.0.1:{port},server=on,wait=off",
        "-qtest-log", "none", "-qmp", "stdio",
    ], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, env=env,
       creationflags=flags) as vm:
        def qmp(command, **arguments):
            vm.stdin.write(json.dumps({"execute": command, "arguments": arguments}) + "\n")
            vm.stdin.flush()
            for line in vm.stdout:
                message = json.loads(line)
                if "error" in message:
                    raise RuntimeError(message["error"])
                if "return" in message:
                    return message["return"]
            raise RuntimeError(f"QEMU closed QMP during {command}")

        try:
            if not vm.stdout.readline():
                raise RuntimeError("QEMU did not start")
            qmp("qmp_capabilities")
            with socket.create_connection(("127.0.0.1", port), timeout=10) as conn:
                with conn.makefile("rwb", buffering=0) as io:
                    def qt(command):
                        io.write(command.encode("ascii") + b"\n")
                        line = io.readline().decode("ascii").strip()
                        assert line.startswith("OK"), f"{command} -> {line}"
                        return line[2:].strip()

                    test_presses(qmp, qt)
            qmp("quit")
            vm.wait(timeout=10)
        finally:
            if vm.poll() is None:
                vm.terminate()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    repo = Path(__file__).resolve().parents[2]
    binary = "qemu-system-aarch64.exe" if os.name == "nt" else "qemu-system-aarch64"
    parser.add_argument("--qemu", type=Path, default=repo / "build" / binary)
    args = parser.parse_args()
    run(repo, args.qemu.resolve())
    print("Virtual controller button taps and holds passed")
