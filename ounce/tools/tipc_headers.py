"""List TIPC header constants a client NSO builds (mov/movk into one register).

usage: python -I tipc_headers.py <objdump listing of the NSO .text>
Prints, per command, the request headers (with buffer counts and raw words) and the
reply headers the client checks for (raw words only).
"""
import re, sys
from collections import defaultdict

MOV  = re.compile(r'^\s*([0-9a-f]+):\s+\S+\s+mov\s+(x\d+), #0x([0-9a-f]+)')
MOVK = re.compile(r'^\s*([0-9a-f]+):\s+\S+\s+movk\s+(x\d+), #0x([0-9a-f]+), lsl #(16|32)')

def main():
    lines = open(sys.argv[1]).read().splitlines()
    found = defaultdict(set)
    for i, line in enumerate(lines):
        m = MOV.match(line)
        if not m:
            continue
        reg, value = m.group(2), int(m.group(3), 16)
        if not 0x10 <= value <= 0x40:
            continue
        has32 = False
        for j in range(i + 1, min(i + 40, len(lines))):
            k = MOVK.match(lines[j])
            if k and k.group(2) == reg:
                value |= int(k.group(3), 16) << int(k.group(4))
                has32 |= k.group(4) == '32'
            elif re.search(rf'\b{reg}\b', lines[j].split('\t')[-1].split(',')[0]) and 'mov' in lines[j]:
                break
        if not has32:
            continue
        w0, w1 = value & 0xffffffff, value >> 32
        cmd = (w0 & 0xffff) - 0x10
        send_a, recv_b, exch_w = (w0 >> 20) & 0xf, (w0 >> 24) & 0xf, (w0 >> 28) & 0xf
        raw = w1 & 0x3ff
        found[cmd].add((m.group(1), send_a, recv_b, exch_w, raw))
    for cmd in sorted(found):
        print(f'cmd {cmd:2}: ' + '; '.join(f'@{a} A{sa} B{rb} W{ew} raw{rw}' for a, sa, rb, ew, rw in sorted(found[cmd], key=lambda t: int(t[0], 16))))

if __name__ == '__main__':
    main()
