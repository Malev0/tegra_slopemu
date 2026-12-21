#!/usr/bin/env python3
"""Summarize a pulled ouncedump run folder (stdlib only).

usage: python summarize.py <run-NNN folder> [> report.txt]
"""
import os
import re
import struct
import sys


def read(path):
    try:
        with open(path, "r", errors="replace") as f:
            return f.read()
    except OSError:
        return None


def section_summary(d):
    s = read(os.path.join(d, "summary.txt"))
    print("== summary.txt ==")
    print(s if s else "(missing)")
    h = read(os.path.join(d, "hang.txt"))
    if h:
        print("== HANG RECORDED ==")
        print(h)


def calls(text):
    """Yield (svc, cmd, label, in_hex, rc, payload_hex) from CALL records."""
    lines = text.splitlines()
    i = 0
    while i < len(lines):
        m = re.match(r"CALL (\S+) cmd=(\d+) (.*)", lines[i])
        if m and i + 1 < len(lines):
            body = lines[i + 1]
            rc = re.search(r" rc=(\S+)", body)
            pl = ""
            if i + 2 < len(lines) and lines[i + 2].strip().startswith("payload="):
                pl = lines[i + 2].strip()[8:]
            yield (m.group(1), int(m.group(2)), m.group(3), body, rc.group(1) if rc else "?", pl)
        i += 1


def call_table(d, fname, title, svc_filter=None):
    t = read(os.path.join(d, fname))
    print("\n== %s (%s) ==" % (title, fname))
    if t is None:
        print("(missing)")
        return
    ok = fail = 0
    for svc, cmd, label, body, rc, pl in calls(t):
        if svc_filter and svc not in svc_filter:
            continue
        if rc.startswith("0x0("):
            ok += 1
            print("  OK   %-18s %-34s payload=%s" % (svc + ":" + str(cmd), label, pl[:64]))
        else:
            fail += 1
    print("  %d ok, %d failed (failed calls are in the file)" % (ok, fail))


def svc_report(d):
    t = read(os.path.join(d, "01_svc.txt"))
    print("\n== svcGetInfo values (01_svc.txt) ==")
    if t is None:
        print("(missing)")
        return
    seen = {}
    for m in re.finditer(r"GetInfo id=(\d+) sub=(-?\d+) h=(\S+) rc=0x0 value=(0x[0-9a-f]+)", t):
        seen.setdefault(int(m.group(1)), []).append("sub%s/%s=%s" % (m.group(2), m.group(3), m.group(4)))
    for k in sorted(seen):
        print("  %2d: %s" % (k, ", ".join(seen[k][:6])))
    print("== svcGetSystemInfo ==")
    for m in re.finditer(r"GetSystemInfo id=(\d+) sub=(\d+) rc=0x0 value=(0x[0-9a-f]+)", t):
        print("  id %s sub %s = %s" % m.groups())
    print("== own memory map: %d regions ==" % len(re.findall(r"^0x[0-9a-f]{16} 0x", t, re.M)))


def fsproc_report(d):
    print("\n== FS process (02_*) ==")
    m = read(os.path.join(d, "02_fs_map.txt"))
    if m:
        regs = [l for l in m.splitlines() if l.startswith("0x")]
        print("FS map: %d regions" % len(regs))
        for l in regs:
            if "Unmapped" not in l:
                print("  " + l)
    man = read(os.path.join(d, "02_fs_manifest.tsv"))
    if man:
        tot = 0
        for l in man.splitlines():
            if l.startswith("#") or not l.strip():
                continue
            f = l.split("\t")
            st = f[4] if len(f) > 4 else "?"
            if st in ("ok", "partial", "capped"):
                tot += int(f[1], 16)
            print("  region %s size %s %s %s %s" % (f[0], f[1], f[2], f[3], st))
        print("  bytes in dumped regions: %d" % tot)
    else:
        print("no manifest")
    a = read(os.path.join(d, "02_app_map.txt"))
    print("application map: %s" % ("%d regions" % len([l for l in a.splitlines() if l.startswith("0x")]) if a else "none"))
    t = read(os.path.join(d, "02_fsproc.txt"))
    if t:
        for l in t.splitlines():
            if l.startswith(("FS pid", "HEN pid", "layeredfs")):
                print("  " + l)


def gpt_report(d):
    t = read(os.path.join(d, "04_fsp.txt"))
    if not t:
        return
    print("\n== fsp-srv GPT / BIS (04_fsp.txt) ==")
    for l in t.splitlines():
        if l.startswith(("GPT", "BIS ")):
            print("  " + l)


def text_lines(d, fname, title, prefixes):
    t = read(os.path.join(d, fname))
    print("\n== %s (%s) ==" % (title, fname))
    if t is None:
        print("(missing)")
        return
    n = 0
    for l in t.splitlines():
        if l.startswith(prefixes):
            print("  " + l)
            n += 1
    if not n:
        print("  (nothing matched)")


def sm_report(d):
    t = read(os.path.join(d, "05_sm.txt"))
    print("\n== sm service probes (05_sm.txt) ==")
    if t is None:
        print("(missing)")
        return
    ex = [l.split()[0] for l in t.splitlines() if " EXISTS " in l]
    timeout = [l for l in t.splitlines() if "TIMEOUT" in l]
    print("  existing (%d): %s" % (len(ex), " ".join(ex)))
    for l in timeout:
        print("  " + l)


def spl_report(d):
    t = read(os.path.join(d, "03_spl.txt"))
    print("\n== spl (03_spl.txt) ==")
    if t is None:
        print("(missing)")
        return
    for l in t.splitlines():
        if l.startswith(("open ", "GetConfig item", "GetConfigWithBuffer item")):
            print("  " + l)


def main():
    if len(sys.argv) != 2 or not os.path.isdir(sys.argv[1]):
        print(__doc__)
        return 2
    d = sys.argv[1]
    section_summary(d)
    svc_report(d)
    fsproc_report(d)
    spl_report(d)
    call_table(d, "04_fsp.txt", "fsp-srv getters", {"fsp-srv", "fsp-srv:IStorage"})
    gpt_report(d)
    sm_report(d)
    text_lines(d, "06_pm.txt", "pm", ("pid ", "program ", "own pid"))
    text_lines(d, "07_clkrst.txt", "clkrst", ("device ", "state table", "possible", "dvfs", "open clkrst"))
    text_lines(d, "08_ncm_lr.txt", "ncm / lr", ("storage", "key ", "  path", "ncm "))
    text_lines(d, "09_misc.txt", "misc", ("hosversion", "platform", "firmware"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
