"""Build an IPS patch that makes vi2 print its NVKMS log messages.

usage: python -I vi2_nvkms_log_patch.py <vi2 main NSO> <sdcard folder>

vi2 (0400000000000063) embeds NVIDIA's NVKMS. Its log function formats each
message and hands it to a logger object whose output this emulator never sees.
The patch replaces the hand-off with a call to svcOutputDebugString (0x27),
which the debug Mesosphère kernel prints, then returns (the formatted string is
not freed; this is a diagnostic patch).

The patch is written to <sdcard>/atmosphere/exefs_patches/vi2_nvkms_log/<build id>.ips
and is applied by Atmosphère's loader. The original instructions are checked
first, so a different vi2 build is refused instead of patched blindly.
Firmware-derived output: keep it out of the repository (ounce/sdcard is ignored).
"""
import os
import struct
import sys

import lz4.block

# Offset in vi2's .text of the logger hand-off in NVKMS's log function
# (after the message has been formatted into x20).
SITE = 0x335f90
ORIGINAL = [0xb00165a8, 0xd1002281, 0xf9463108, 0xb4000048,
            0xf9403508, 0xd0016649, 0x91204129, 0xf100011f]
PATCH = [
    0xaa1403e0,  # mov  x0, x20          message
    0xaa1f03e1,  # mov  x1, xzr          length = 0
    0x38616808,  # ldrb w8, [x0, x1]     strlen loop
    0x34000068,  # cbz  w8, +12
    0x91000421,  # add  x1, x1, #1
    0x17fffffd,  # b    -12
    0xd40004e1,  # svc  #0x27            OutputDebugString(x0, x1)
    0x14000009,  # b    +0x24            to the function's epilogue
]
NSO_HEADER_SIZE = 0x100


def load_text(path):
    d = open(path, 'rb').read()
    if d[:4] != b'NSO0':
        sys.exit(f'{path} is not an NSO')
    flags = struct.unpack_from('<I', d, 0xC)[0]
    file_off, mem_off, size = struct.unpack_from('<3I', d, 0x10)
    comp = struct.unpack_from('<I', d, 0x60)[0]
    raw = d[file_off:file_off + comp]
    text = lz4.block.decompress(raw, uncompressed_size=size) if flags & 1 else raw[:size]
    return d[0x40:0x60], mem_off, text


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    build_id, text_mem, text = load_text(sys.argv[1])
    have = list(struct.unpack_from(f'<{len(ORIGINAL)}I', text, SITE))
    if have != ORIGINAL:
        sys.exit('vi2 does not match the build this patch was made for; not patching')

    offset = NSO_HEADER_SIZE + text_mem + SITE
    data = struct.pack(f'<{len(PATCH)}I', *PATCH)
    ips = b'PATCH' + offset.to_bytes(3, 'big') + len(data).to_bytes(2, 'big') + data + b'EOF'

    out_dir = os.path.join(sys.argv[2], 'atmosphere', 'exefs_patches', 'vi2_nvkms_log')
    os.makedirs(out_dir, exist_ok=True)
    out = os.path.join(out_dir, build_id.hex().upper() + '.ips')
    with open(out, 'wb') as fh:
        fh.write(ips)
    print(f'wrote {out}')


if __name__ == '__main__':
    main()
