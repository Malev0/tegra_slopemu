# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the T239 virtual controllers' keyboard taps and gamepad mapping."""

import argparse
import json
import os
import socket
import subprocess
from pathlib import Path

LEFT_BUTTONS = 0x1fff0008
RIGHT_BUTTONS = 0x1fff000c
STICKS = 0x1fff0010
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


# Host pad buttons, numbered as in SDL3.
SOUTH, EAST, WEST, NORTH, BACK, GUIDE, START, LSTICK, RSTICK = range(9)
LB, RB, UP, DOWN, LEFT, RIGHT, SHARE = range(9, 16)


def pad_helpers(qmp, qt):
    def pad(*buttons, lx=0, ly=0, rx=0, ry=0, lt=0, rt=0, connected=True):
        mask = sum(1 << b for b in buttons)
        state = f"{mask:x} {lx} {ly} {rx} {ry} {lt} {rt}" if connected else ""
        qmp("qom-set", path="/machine/virtual-input",
            property="x-gamepad-state", value=state)

    def read(address):
        return int(qt(f"readl {address:#x}"), 16)

    def buttons():
        return read(LEFT_BUTTONS), read(RIGHT_BUTTONS)

    def sticks():
        values = (read(STICKS + 4 * i) & 0xffffffff for i in range(4))
        return tuple(v - (v >> 31 << 32) for v in values)

    def advance(ms):
        qt(f"clock_step {ms * MS}")

    return pad, buttons, sticks, advance


def test_pad(qmp, qt):
    pad, buttons, sticks, advance = pad_helpers(qmp, qt)

    def check(bits, label, *held, **axes):
        advance(40)
        pad(*held, **axes)
        expected = (sum(1 << b for b in bits if b in LEFT_BITS),
                    sum(1 << b for b in bits if b not in LEFT_BITS))
        actual = buttons()
        assert actual == expected, f"{label}: expected {expected}, got {actual}"
        pad(connected=False)
        advance(150)
        assert buttons() == (0, 0), f"{label}: not released"

    LEFT_BITS = {4, 6, 8, 11, 12, 13, 14, 15, 19}
    for host, bit in ((EAST, 0), (SOUTH, 1), (NORTH, 2), (WEST, 3),
                      (LSTICK, 4), (RSTICK, 5), (LB, 6), (RB, 7), (START, 10),
                      (BACK, 11), (LEFT, 12), (UP, 13), (RIGHT, 14), (DOWN, 15),
                      (GUIDE, 18), (SHARE, 19)):
        check([bit], f"host button {host}", host)
    check([], "triggers below the threshold", lt=8000, rt=8000)
    check([8, 9], "triggers", lt=9000, rt=32767)
    check([18], "View and Menu give HOME", BACK, START)

    advance(40)
    pad(BACK, START)
    assert buttons() == (0, 1 << 18)
    pad(START)
    advance(150)
    assert buttons() == (0, 0), "letting go of View first must not give plus"
    pad()
    check([10], "plus after the chord", START)

    # A tap between two guest polls still arrives.
    advance(40)
    pad(EAST)
    pad()
    advance(250)
    assert buttons() == (0, 1), "short pad tap"
    advance(150)
    assert buttons() == (0, 0)

    # A button stays held while either the key or the pad holds it.
    def key(down):
        qmp("input-send-event", events=[
            {"type": "key", "data": {"key": {"type": "qcode", "data": "z"},
                                    "down": down}}])

    advance(40)
    key(True)
    pad(EAST)
    assert buttons() == (0, 1)
    key(False)
    advance(150)
    assert buttons() == (0, 1), "pad still holds A"
    key(True)
    pad(connected=False)
    advance(150)
    assert buttons() == (0, 1), "key still holds A after unplugging"
    key(False)
    assert buttons() == (0, 0)

    pad(lx=32767, ly=-32767, rx=3000, ry=-3000)
    lx, ly, rx, ry = sticks()
    assert lx == ly and 23000 < lx < 23300, f"diagonal up right: {lx}, {ly}"
    assert (rx, ry) == (0, 0), "inside the dead zone"
    pad(lx=-32768, ry=32767)
    assert sticks() == (-32767, 0, 0, -32767), sticks()
    pad(lx=19660)
    assert 17300 < sticks()[0] < 17350, sticks()

    qmp("input-send-event", events=[
        {"type": "key", "data": {"key": {"type": "qcode", "data": "d"},
                                "down": True}}])
    pad(lx=1000)
    assert sticks()[:2] == (32767, 0), "a resting stick leaves the keys alone"
    pad(ly=32767)
    assert sticks()[:2] == (0, -32767), "a deflected stick wins"
    pad(connected=False)
    assert sticks() == (32767, 0, 0, 0), "unplugged"


def test_held(qmp, qt):
    """The display's Joy-Con panel: every button bit and the sticks."""
    _, _, sticks, advance = pad_helpers(qmp, qt)

    def hold(side, bits):
        qmp("qom-set", path="/machine/virtual-input", property=f"{side}-held", value=bits)

    def read(side):
        words = [int(qt(f"readl {base + (side == 'right') * 4:#x}"), 16) & 0xffffffff
                 for base in (LEFT_BUTTONS, LEFT_BUTTONS + 0x24)]
        return words[0] | words[1] << 32

    for side, bits in (("left", (4, 6, 8, 11, 12, 13, 14, 15, 19, 33, 34)),
                       ("right", (0, 1, 2, 3, 5, 7, 9, 10, 18, 35, 36, 41))):
        for bit in bits:
            hold(side, 1 << bit)
            assert read(side) == 1 << bit, f"{side} bit {bit}"
            advance(200)
            assert read(side) == 1 << bit, f"{side} bit {bit} held"
            hold(side, 0)
            assert read(side) == 0, f"{side} bit {bit} released"
            advance(40)
        axis = 2 * (side == "right")
        for bit, index, value in ((60, 0, -0x7fff), (61, 1, 0x7fff),
                                  (62, 0, 0x7fff), (63, 1, -0x7fff)):
            hold(side, 1 << bit)
            expected = [0] * 4
            expected[axis + index] = value
            assert sticks() == tuple(expected), f"{side} stick bit {bit}"
            hold(side, 0)
        assert sticks() == (0, 0, 0, 0)


def test_label_layout(qmp, qt):
    pad, buttons, _, advance = pad_helpers(qmp, qt)

    for host, bit in ((SOUTH, 0), (EAST, 1), (WEST, 2), (NORTH, 3)):
        advance(40)
        pad(host)
        assert buttons() == (0, 1 << bit), f"label of host button {host}"
        pad()
        advance(150)
        assert buttons() == (0, 0)


def run(repo, qemu, test, *properties):
    globals_ = [arg for prop in ("gamepad=off",) + properties
                for arg in ("-global", "t239-virtual-input." + prop)]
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
        "-qtest-log", "none", "-qmp", "stdio", *globals_,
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

                    test(qmp, qt)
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
    qemu = args.qemu.resolve()
    run(repo, qemu, test_presses)
    run(repo, qemu, test_pad)
    run(repo, qemu, test_held)
    run(repo, qemu, test_label_layout, "gamepad-layout=label")
    print("Virtual controller button taps, holds and gamepad mapping passed")
