"""Write the decompressed .text (and .rodata) of an NSO, for disassembly.

usage: python -I nso_text.py <main> <out prefix>
Writes <prefix>.text and <prefix>.rodata, and prints their load offsets.
"""
import struct, sys
import lz4.block

def main():
    src, prefix = sys.argv[1], sys.argv[2]
    d = open(src, 'rb').read()
    assert d[:4] == b'NSO0', 'not an NSO'
    flags = struct.unpack_from('<I', d, 0xC)[0]
    comp_sizes = struct.unpack_from('<3I', d, 0x60)
    for i, name in enumerate(('text', 'rodata', 'data')):
        file_off, mem_off, size = struct.unpack_from('<3I', d, 0x10 + i * 0x10)
        raw = d[file_off:file_off + comp_sizes[i]]
        seg = lz4.block.decompress(raw, uncompressed_size=size) if flags & (1 << i) else raw[:size]
        if name != 'data':
            open(f'{prefix}.{name}', 'wb').write(seg)
        print(f'{name}: mem 0x{mem_off:x} size 0x{size:x}')

if __name__ == '__main__':
    main()
