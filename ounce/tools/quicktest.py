#!/usr/bin/env python3
"""One-command experiment loop against a running QEMU (QMP on TCP 127.0.0.1).

Order: cont, sync-before, pumps, wait, sync-after, dump-waits, screenshot, log-grep.
Env: QMP_PORT (default 4444).
"""
import argparse
import json
import os
import re
import socket
import struct
import sys
import threading
import time
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
LOG_PATH = os.path.normpath(os.path.join(HERE, "..", "logs", "mesosphere-virt.log"))
SYNC_BASE = 0x60000000


class Qmp:
    def __init__(self, port):
        self.s = socket.create_connection(("127.0.0.1", port), timeout=30)
        self.f = self.s.makefile("rw", encoding="utf-8", newline="\n")
        self.lock = threading.Lock()
        self.f.readline()  # greeting
        self.cmd("qmp_capabilities")

    def cmd(self, name, args=None):
        with self.lock:
            req = {"execute": name}
            if args is not None:
                req["arguments"] = args
            self.f.write(json.dumps(req) + "\n")
            self.f.flush()
            while True:
                line = self.f.readline()
                if not line:
                    raise RuntimeError("QMP connection closed")
                r = json.loads(line)
                if "event" in r:
                    continue
                if "error" in r:
                    raise RuntimeError("QMP %s: %s" % (name, r["error"]))
                return r.get("return")

    def hmp(self, line):
        return self.cmd("human-monitor-command", {"command-line": line})

    def qom_set(self, path, prop, value):
        return self.cmd("qom-set", {"path": path, "property": prop, "value": value})


def read_sync(q, ids):
    out = {}
    for i in ids:
        addr = SYNC_BASE + i * 0x10000
        txt = q.hmp("xp /1wx 0x%x" % addr)
        m = re.search(r":\s*0x([0-9a-fA-F]+)", txt)
        out[i] = int(m.group(1), 16) if m else None
    return out


def parse_pump(s):
    try:
        a, b, c = s.split(":")
        return int(a, 0), float(b), float(c)
    except ValueError:
        raise argparse.ArgumentTypeError("--pump wants ID:SECONDS:INTERVAL, got %r" % s)


def run_pumps(q, pumps):
    # run all pumps concurrently-ish in one loop
    now = time.time()
    state = [[pid, now + secs, interval, now] for pid, secs, interval in pumps]
    counts = {p[0]: 0 for p in state}
    while True:
        active = False
        t = time.time()
        for st in state:
            pid, end, interval, nxt = st
            if t >= end:
                continue
            active = True
            if t >= nxt:
                q.qom_set("/machine/host1x-sync", "debug-incr", pid)
                counts[pid] += 1
                st[3] = nxt + interval
        if not active:
            break
        time.sleep(0.005)
    for pid, n in counts.items():
        print("pump id=%d increments=%d" % (pid, n))


def ppm_to_png(ppm_path, png_path):
    with open(ppm_path, "rb") as fh:
        data = fh.read()
    # parse P6 header
    pos = 0
    toks = []
    while len(toks) < 4:
        while data[pos:pos + 1].isspace():
            pos += 1
        if data[pos:pos + 1] == b"#":
            while data[pos:pos + 1] != b"\n":
                pos += 1
            continue
        st = pos
        while not data[pos:pos + 1].isspace():
            pos += 1
        toks.append(data[st:pos])
    pos += 1  # single whitespace after maxval
    if toks[0] != b"P6":
        raise RuntimeError("not a P6 PPM")
    w, h, mx = int(toks[1]), int(toks[2]), int(toks[3])
    if mx != 255:
        raise RuntimeError("unsupported maxval %d" % mx)
    pix = data[pos:pos + w * h * 3]
    if len(pix) < w * h * 3:
        raise RuntimeError("truncated PPM")
    raw = bytearray()
    stride = w * 3
    for y in range(h):
        raw.append(0)
        raw += pix[y * stride:(y + 1) * stride]

    def chunk(t, d):
        c = struct.pack(">I", len(d)) + t + d
        return c + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 6))
    png += chunk(b"IEND", b"")
    with open(png_path, "wb") as fh:
        fh.write(png)

    r, g, b = pix[0::3], pix[1::3], pix[2::3]
    nonblack = sum(1 for i in range(w * h) if r[i] or g[i] or b[i])
    print("screenshot %s: %dx%d" % (png_path, w, h))
    for name, ch in (("R", r), ("G", g), ("B", b)):
        print("  %s min=%d max=%d" % (name, min(ch) if ch else 0, max(ch) if ch else 0))
    print("  non-black pixels: %d / %d" % (nonblack, w * h))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--cont", action="store_true", help="issue QMP cont first")
    ap.add_argument("--pump", action="append", default=[], type=parse_pump, metavar="ID:SECONDS:INTERVAL",
                    help="repeatedly increment syncpoint ID (repeatable)")
    ap.add_argument("--sync", metavar="IDS", help="comma list of syncpoint ids to read before/after, e.g. 167,197,198")
    ap.add_argument("--wait", type=float, default=0, metavar="SECONDS", help="sleep before final readout")
    ap.add_argument("--dump-waits", action="store_true", help="qom-set host1x-sync debug-dump 0")
    ap.add_argument("--screenshot", metavar="PATH.png", help="screendump and convert to PNG")
    ap.add_argument("--log-grep", metavar="REGEX", help="grep mesosphere-virt.log (UTF-16LE)")
    a = ap.parse_args()

    q = Qmp(int(os.environ.get("QMP_PORT", "4444")))

    if a.cont:
        q.cmd("cont")
        print("cont: ok")

    ids = [int(x, 0) for x in a.sync.split(",") if x.strip()] if a.sync else []
    before = read_sync(q, ids) if ids else {}

    if a.pump:
        run_pumps(q, a.pump)

    if a.wait > 0:
        time.sleep(a.wait)

    if ids:
        after = read_sync(q, ids)
        print("%-6s %-12s %-12s" % ("id", "before", "after"))
        for i in ids:
            f = lambda v: "?" if v is None else "0x%08x" % v
            print("%-6d %-12s %-12s" % (i, f(before[i]), f(after[i])))

    if a.dump_waits:
        q.qom_set("/machine/host1x-sync", "debug-dump", 0)
        print("dump-waits: requested (see QEMU log)")

    if a.screenshot:
        png = os.path.abspath(a.screenshot)
        ppm = os.path.splitext(png)[0] + ".ppm"
        q.cmd("screendump", {"filename": ppm.replace("\\", "/")})
        deadline = time.time() + 5
        while time.time() < deadline and not (os.path.exists(ppm) and os.path.getsize(ppm) > 0):
            time.sleep(0.1)
        time.sleep(0.2)
        ppm_to_png(ppm, png)

    if a.log_grep:
        rx = re.compile(a.log_grep)
        try:
            with open(LOG_PATH, "rb") as fh:
                txt = fh.read().decode("utf-16", errors="replace")
        except OSError as e:
            print("log-grep: cannot read %s: %s" % (LOG_PATH, e))
            return
        hits = [ln for ln in txt.splitlines() if rx.search(ln)]
        print("log-grep %r: %d matching lines" % (a.log_grep, len(hits)))
        for ln in hits[-20:]:
            print("  " + ln[:300])


if __name__ == "__main__":
    try:
        main()
    except Exception as e:  # noqa
        print("error: %s" % e, file=sys.stderr)
        sys.exit(1)
