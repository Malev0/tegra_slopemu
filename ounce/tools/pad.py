# SPDX-License-Identifier: GPL-2.0-or-later
"""Press the virtual controllers' buttons and touch the screen, through QMP.

  pad.py a                 press and release A
  pad.py right right a     press buttons in turn
  pad.py l+r --hold 1.5    press buttons together, for 1.5 seconds
  pad.py ls-down           push the left stick down (ls-/rs- left right up down)
  pad.py c sl-right        C (GameChat); the rail buttons are sl-/sr- left right
  pad.py touch:960,540     tap the 1920x1080 screen
  pad.py detach-right      take a Joy-Con off (attach-/detach- left right)
  pad.py wait:2            pause between actions

Needs the virtual_input boot module. The keys match the QEMU window's; see
hw/arm/tegra2/t239_virtual_input.
"""

import argparse
import json
import socket
import time

KEYS = {
    "a": "z", "b": "x", "x": "c", "y": "v", "lstick": "f", "rstick": "h",
    "l": "q", "r": "e", "zl": "1", "zr": "3", "plus": "equal", "minus": "minus",
    "left": "left", "up": "up", "right": "right", "down": "down",
    "home": "home", "capture": "f2", "c": "f3",
    "ls-left": "a", "ls-right": "d", "ls-down": "s", "ls-up": "w",
    "rs-left": "j", "rs-right": "l", "rs-down": "k", "rs-up": "i",
}


# Buttons without a key: the controller and its bit in the button registers.
HELD = {"sl-left": ("left", 33), "sr-left": ("left", 34),
        "sl-right": ("right", 35), "sr-right": ("right", 36)}


def hold(port, action, down):
    held = {"left": 0, "right": 0}
    for part in action.lower().split("+"):
        if part in HELD:
            side, bit = HELD[part]
            held[side] |= 1 << bit
    for side, bits in held.items():
        if bits:
            execute(port, "qom-set", {"path": "/machine/virtual-input", "property": side + "-held",
                                      "value": bits if down else 0})


def events(action, down):
    result = []
    for part in action.lower().split("+"):
        if part.startswith("touch:"):
            x, y = (int(v) for v in part[6:].split(","))
            if down:
                for axis, value, size in (("x", x, 1920), ("y", y, 1080)):
                    value = max(0, min(0x7FFF, value * 0x8000 // size))
                    result.append({"type": "abs", "data": {"axis": axis, "value": value}})
            result.append({"type": "btn", "data": {"button": "left", "down": down}})
        elif part in HELD:
            pass
        elif part in KEYS:
            result.append({"type": "key", "data": {
                "down": down, "key": {"type": "qcode", "data": KEYS[part]}}})
        else:
            raise SystemExit(f"unknown action {part!r}; buttons: {' '.join([*KEYS, *HELD])}")
    return result


def attach(port, action):
    verb, side = action.split("-")
    execute(port, "qom-set", {"path": "/machine/virtual-input", "property": side + "-attached",
                              "value": verb == "attach"})


def send(port, batch):
    execute(port, "input-send-event", {"events": batch})


def execute(port, name, arguments):
    # Connect per event: QMP serves one client at a time.
    with socket.create_connection(("127.0.0.1", port), timeout=10) as s, s.makefile("rw") as f:
        f.readline()
        for command in ({"execute": "qmp_capabilities"},
                        {"execute": name, "arguments": arguments}):
            f.write(json.dumps(command) + "\n")
            f.flush()
            while True:
                reply = json.loads(f.readline())
                if "error" in reply:
                    raise SystemExit(reply["error"]["desc"])
                if "return" in reply:
                    break


ATTACH = [f"{verb}-{side}" for verb in ("attach", "detach") for side in ("left", "right")]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("actions", nargs="+")
    ap.add_argument("--hold", type=float, default=0.15, help="seconds each action is held")
    ap.add_argument("--gap", type=float, default=0.3, help="seconds between actions")
    ap.add_argument("--port", type=int, default=4444)
    args = ap.parse_args()
    for action in args.actions:
        if not action.startswith("wait:") and action not in ATTACH:
            events(action, True)  # reject typos before pressing anything
    for action in args.actions:
        if action.startswith("wait:"):
            time.sleep(float(action[5:]))
            continue
        if action in ATTACH:
            attach(args.port, action)
            time.sleep(args.gap)
            continue
        send(args.port, events(action, True))
        hold(args.port, action, True)
        try:
            time.sleep(args.hold)
        finally:
            send(args.port, events(action, False))
            hold(args.port, action, False)
        time.sleep(args.gap)


if __name__ == "__main__":
    main()
