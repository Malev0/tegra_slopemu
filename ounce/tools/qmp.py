#!/usr/bin/env python3
"""Send human-monitor commands to a QEMU started with -qmp tcp:127.0.0.1:4444,server,wait=off.

Usage: qmp.py "info registers" ["x/8i $pc" ...]
"""
import json
import socket
import sys


def main():
    s = socket.create_connection(("127.0.0.1", int(__import__("os").environ.get("QMP_PORT", "4444"))), timeout=10)
    f = s.makefile("rw")
    f.readline()
    f.write(json.dumps({"execute": "qmp_capabilities"}) + "\n"); f.flush(); f.readline()
    for cmd in sys.argv[1:]:
        f.write(json.dumps({"execute": "human-monitor-command", "arguments": {"command-line": cmd}}) + "\n"); f.flush()
        while True:
            r = json.loads(f.readline())
            if "return" in r or "error" in r:
                break
        print(f"== {cmd}\n{r.get('return', r.get('error'))}")


if __name__ == "__main__":
    main()
