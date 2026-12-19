#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Inventory of Switch 2 ("Ounce") system modules from their main.npdm files.

For every <title>/exefs/main.npdm under a firmware dump it decodes the ACI0
kernel capabilities (system calls, interrupts, I/O mappings, program type,
kernel version, handle table) and the service access control (services used
and hosted), and writes:

  <out>.json  everything, per module
  <out>.md    a readable report: hardware ranges by address, interrupts,
              system calls and which modules use each

Switch 2 NPDMs keep the Switch 1 META and ACI0 layout; only ACID's signature
block grows from 0x200 to 0x300 bytes, and ACID is not needed here.

Usage: npdm_inventory.py FIRMWARE_DIR OUT_PREFIX
"""

import json
import os
import struct
import sys
from collections import defaultdict


def decode_kac(kac):
    caps = {
        "svcs": set(), "irqs": set(), "io_ranges": [], "io_pages": [], "regions": [],
        "thread_info": None, "program_type": None, "kernel_version": None,
        "handle_table_size": None, "debug_flags": None, "unknown": [],
    }
    words = struct.unpack(f"<{len(kac) // 4}I", kac[: len(kac) // 4 * 4])
    i = 0
    while i < len(words):
        w = words[i]
        ones = (~w & (w + 1)).bit_length() - 1  # number of trailing one bits
        if w == 0xFFFFFFFF:
            i += 1
            continue
        if ones == 3:
            caps["thread_info"] = {
                "lowest_priority": (w >> 4) & 0x3F, "highest_priority": (w >> 10) & 0x3F,
                "min_core": (w >> 16) & 0xFF, "max_core": (w >> 24) & 0xFF,
            }
        elif ones == 4:
            index = (w >> 29) & 7
            mask = (w >> 5) & 0xFFFFFF
            for bit in range(24):
                if mask & (1 << bit):
                    caps["svcs"].add(index * 24 + bit)
        elif ones == 6 and i + 1 < len(words):
            w2 = words[i + 1]
            address = ((w >> 7) & 0xFFFFFF) << 12
            size = ((w2 >> 7) & 0xFFFFF) << 12
            caps["io_ranges"].append({
                "address": address, "size": size,
                "read_only": bool(w >> 31), "normal": bool(w2 >> 31),
            })
            i += 1
        elif ones == 7:
            caps["io_pages"].append(((w >> 8) & 0xFFFFFF) << 12)
        elif ones == 10:
            for shift in (11, 18, 25):
                region = (w >> shift) & 0x3F
                if region:
                    caps["regions"].append({"region": region & 0x3F, "read_only": bool((w >> (shift + 6)) & 1)})
        elif ones == 11:
            for shift in (12, 22):
                irq = (w >> shift) & 0x3FF
                if irq != 0x3FF:
                    caps["irqs"].add(irq)
        elif ones == 13:
            caps["program_type"] = (w >> 14) & 7
        elif ones == 14:
            caps["kernel_version"] = f"{(w >> 19) & 0x1FFF}.{(w >> 15) & 0xF}"
        elif ones == 15:
            caps["handle_table_size"] = (w >> 16) & 0x3FF
        elif ones == 16:
            caps["debug_flags"] = (w >> 17) & 0x7FFF
        else:
            caps["unknown"].append(f"0x{w:08x}")
        i += 1
    caps["svcs"] = sorted(caps["svcs"])
    caps["irqs"] = sorted(caps["irqs"])
    return caps


def decode_sac(sac):
    used, hosted = [], []
    i = 0
    while i < len(sac):
        control = sac[i]
        length = (control & 7) + 1
        name = sac[i + 1:i + 1 + length].decode("ascii", "replace")
        (hosted if control & 0x80 else used).append(name)
        i += 1 + length
    return used, hosted


def parse_npdm(path):
    d = open(path, "rb").read()
    if d[:4] != b"META":
        raise ValueError("not a META file")
    name = d[0x20:0x30].split(b"\0")[0].decode("ascii", "replace")
    flags = d[0xC]
    main_priority = d[0xE]
    main_core = d[0xF]
    main_stack = struct.unpack_from("<I", d, 0x1C)[0]
    aci_off, aci_size = struct.unpack_from("<II", d, 0x70)
    aci = d[aci_off:aci_off + aci_size]
    if aci[:4] != b"ACI0":
        raise ValueError("no ACI0")
    program_id = struct.unpack_from("<Q", aci, 0x10)[0]
    _, _, sac_off, sac_size, kac_off, kac_size = struct.unpack_from("<IIIIII", aci, 0x20)
    used, hosted = decode_sac(aci[sac_off:sac_off + sac_size])
    caps = decode_kac(aci[kac_off:kac_off + kac_size])
    return {
        "name": name, "program_id": f"0x{program_id:016x}", "flags": flags,
        "main_thread": {"priority": main_priority, "core": main_core, "stack": main_stack},
        "services_used": used, "services_hosted": hosted, **caps,
    }


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    root, out = sys.argv[1], sys.argv[2]
    modules = []
    for title in sorted(os.listdir(root)):
        path = os.path.join(root, title, "exefs", "main.npdm")
        if os.path.isfile(path):
            try:
                m = parse_npdm(path)
                m["title"] = title
                modules.append(m)
            except ValueError as e:
                print(f"{path}: {e}", file=sys.stderr)

    with open(out + ".json", "w") as f:
        json.dump(modules, f, indent=1)

    io = defaultdict(list)
    for m in modules:
        for r in m["io_ranges"]:
            io[(r["address"], r["size"], "normal" if r["normal"] else "io")].append(m["name"])
        for p in m["io_pages"]:
            io[(p, 0x1000, "page")].append(m["name"])
    irqs = defaultdict(list)
    svcs = defaultdict(list)
    hosts = defaultdict(list)
    for m in modules:
        for q in m["irqs"]:
            irqs[q].append(m["name"])
        for s in m["svcs"]:
            svcs[s].append(m["name"])
        for s in m["services_hosted"]:
            hosts[s].append(m["name"])
    hw_modules = [m for m in modules if m["io_ranges"] or m["io_pages"] or m["irqs"]]

    with open(out + ".md", "w", encoding="utf-8") as f:
        f.write(f"# Switch 2 system module inventory\n\nSource: `{root}`. {len(modules)} modules with a main.npdm.\n\n")
        f.write(f"- {len(hw_modules)} modules map hardware or take interrupts; "
                f"{len(modules) - len(hw_modules)} are pure software (only system calls and IPC).\n")
        versions = sorted({m['kernel_version'] for m in modules if m['kernel_version']})
        f.write(f"- Kernel versions declared: {', '.join(versions) or 'none'}\n")
        f.write(f"- System calls used by any module: {len(svcs)}; highest 0x{max(svcs):x}\n\n")

        f.write("## Physical ranges mapped (by address)\n\n| Address | Size | Kind | Modules |\n|---|---|---|---|\n")
        for (addr, size, kind), names in sorted(io.items()):
            f.write(f"| 0x{addr:010x} | 0x{size:x} | {kind} | {', '.join(sorted(set(names)))} |\n")

        f.write("\n## Interrupts\n\n| IRQ | Modules |\n|---|---|\n")
        for q, names in sorted(irqs.items()):
            f.write(f"| {q} | {', '.join(sorted(set(names)))} |\n")

        f.write("\n## System calls\n\n| SVC | Modules using it |\n|---|---|\n")
        for s, names in sorted(svcs.items()):
            shown = ", ".join(sorted(set(names))) if len(names) <= 12 else f"{len(names)} modules"
            f.write(f"| 0x{s:02x} | {shown} |\n")

        f.write("\n## Modules\n\n| Title | Name | Type | Hardware | SVCs | Hosts |\n|---|---|---|---|---|---|\n")
        for m in modules:
            hw = len(m["io_ranges"]) + len(m["io_pages"])
            f.write(f"| {m['title']} | {m['name']} | {m['program_type']} | "
                    f"{hw} ranges, {len(m['irqs'])} irqs | {len(m['svcs'])} | "
                    f"{', '.join(m['services_hosted'][:6])}{' ...' if len(m['services_hosted']) > 6 else ''} |\n")

        f.write("\n## Services hosted\n\n| Service | Module |\n|---|---|\n")
        for s, names in sorted(hosts.items()):
            f.write(f"| {s} | {', '.join(names)} |\n")
    print(f"{len(modules)} modules -> {out}.json, {out}.md")


if __name__ == "__main__":
    main()
