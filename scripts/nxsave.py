#
# Build Nintendo Switch system save data images (DISF v5, journal-integrity
# save) for provisioner.py.
#
# This work is licensed under the terms of the GNU GPL, version 2 or
# later.  See the COPYING file in the top-level directory.
#
# Format references: https://switchbrew.org/wiki/Savegames and LibHac's
# Tools/FsSystem/Save.  Images are created in their final, committed
# state rather than formatted and then written to: the geometry is fixed
# (that of the system saves EmmcHaccGen ships as stubs, 27 blocks of
# 0x4000), the journal map is the identity, and every A/B pair (header,
# extra data, duplex copies and bitmaps, integrity master hashes) holds
# identical contents, so the save reads the same whichever copy FS picks.

import hashlib
import hmac
import os
import struct
import time

from cryptography.hazmat.primitives.ciphers import algorithms
from cryptography.hazmat.primitives.cmac import CMAC

BLOCK = 0x4000
BLOCKS = 27                       # save FS blocks (= journal virtual blocks)
JOURNAL_PHYS_BLOCKS = 2 * BLOCKS  # journal data area, half kept free
IMAGE_SIZE = 0x128000
ENTRY = 0x60                      # dir/file table entry size
TABLE_CAPACITY = BLOCK // ENTRY
DIR_TABLE_BLOCK, FILE_TABLE_BLOCK = 0, 1
FLAGS_SYSTEM = 3                  # KeepAfterResettingSystemSaveData | KeepAfterRefurbishment

# File layout.
HEADER_A, HEADER_B = 0x0, 0x4000
MAIN_MAP_ENTRIES, META_MAP_ENTRIES = 0x8000, 0xC000
MAP_DATA, MAP_DATA_SIZE = 0x10000, 0x118000

# Data remap segments (size, offset in the map data, alignment).
SEG = 60
MAIN_MAP = [(0x4000, 0x0000, 0x200), (0x4000, 0x4000, 0x200), (0x1C000, 0x8000, 0x200),
            (0x1C000, 0x24000, 0x200), (JOURNAL_PHYS_BLOCKS * BLOCK, 0x40000, BLOCK)]
DUPLEX_L1_A, DUPLEX_L1_B, DUPLEX_A, DUPLEX_B, JOURNAL = (i << SEG for i in range(5))

# Meta remap segments, inside the duplexed area (5 bit segments).
META_SEG = 59
META_MAP = [(size, phys, 0x200) for size, phys in (
    (0x200, 0x0), (0x200, 0x200), (0x200, 0x400), (0x200, 0x600), (BLOCK, 0x800),
    (BLOCK, 0x4800), (BLOCK, 0x8800), (BLOCK, 0xC800), (BLOCK, 0x10800), (BLOCK, 0x14800))]
(J_MAP, J_PHYS_BITMAP, J_VIRT_BITMAP, J_FREE_BITMAP, IVFC_L1, IVFC_L2, IVFC_L3, FAT,
 FAT_IVFC_L1, FAT_IVFC_L2) = (i << META_SEG for i in range(10))

# Header field offsets.
DUPLEX_MASTER_A, DUPLEX_MASTER_B = 0xBA0, 0xBE0
IVFC_MASTER_A, IVFC_MASTER_B = 0xC20, 0xC40
FAT_IVFC_MASTER_A, FAT_IVFC_MASTER_B = 0xC60, 0xC80
EXTRA_DATA_A, EXTRA_DATA_B = 0x6D8, 0x8D8
IVFC_SALT_SEED, FAT_IVFC_SALT_SEED = 0x3E4, 0xB78

SALT_KEYS = [b"HierarchicalIntegrityVerificationStorage::" + s
             for s in (b"Master", b"L1", b"L2", b"L3")]


def build_header(salt_seed, fat_salt_seed, ivfc_master, fat_ivfc_master, extra_data,
                 duplex_index=0, duplex_master=bytes(0x40)):
    """Header bytes 0x100..0x4000 (everything but the CMAC)."""
    h = bytearray(BLOCK)
    layout = [
        MAIN_MAP_ENTRIES, 0x4000, META_MAP_ENTRIES, 0x4000, MAP_DATA, MAP_DATA_SIZE,
        DUPLEX_L1_A, DUPLEX_L1_B, 0x4000, DUPLEX_A, DUPLEX_B, 0x1C000,
        JOURNAL, BLOCKS * BLOCK, BLOCKS * BLOCK, BLOCKS * BLOCK,
        DUPLEX_MASTER_A, DUPLEX_MASTER_B, 0x40, IVFC_MASTER_A, IVFC_MASTER_B, 0x20,
        J_MAP, 0x200, J_PHYS_BITMAP, 0x200, J_VIRT_BITMAP, 0x200, J_FREE_BITMAP, 0x200,
        IVFC_L1, BLOCK, IVFC_L2, BLOCK, IVFC_L3, BLOCK, FAT, BLOCK, duplex_index,
        FAT_IVFC_MASTER_A, FAT_IVFC_MASTER_B, FAT_IVFC_L1, BLOCK, FAT_IVFC_L2, BLOCK,
    ]
    struct.pack_into("<4sI32x45Q", h, 0x100, b"DISF", 0x50000, *layout)
    # Duplex: master bitmap, L1 bitmap, data (offset, size, log2 block size).
    struct.pack_into("<4sI" + "QQI" * 3, h, 0x300, b"DPFS", 0x10000,
                     0x0, 0x40, 0, 0x80, 0x4000, 14, 0xC000, 0x1C000, 14)
    ivfc = [(IVFC_L1, BLOCK), (IVFC_L2, BLOCK), (IVFC_L3, BLOCK), (0, BLOCKS * BLOCK)]
    fat_ivfc = [(FAT_IVFC_L1, BLOCK), (FAT_IVFC_L2, BLOCK), (FAT, BLOCK)]
    for off, levels, seed in ((0x344, ivfc, salt_seed), (0xAD8, fat_ivfc, fat_salt_seed)):
        struct.pack_into("<4sII", h, off, b"IVFC", 0x20000, 0x20)
        for i, (lo, ls) in enumerate(levels):
            struct.pack_into("<QQI", h, off + 0x10 + i * 0x18, lo, ls, 14)
        h[off + 0xA0:off + 0xC0] = seed
    struct.pack_into("<4sIQQQIIII", h, 0x408, b"JNGL", 0x10000, JOURNAL_PHYS_BLOCKS * BLOCK,
                     BLOCKS * BLOCK, BLOCK, 1, BLOCKS, BLOCKS, 0)
    struct.pack_into("<4sIQQ", h, 0x608, b"SAVE", 0x60000, BLOCKS, BLOCK)
    struct.pack_into("<QQI4xQI4xII", h, 0x620, BLOCK, 0, BLOCKS, 0, BLOCKS,
                     DIR_TABLE_BLOCK, FILE_TABLE_BLOCK)
    struct.pack_into("<4sIIII", h, 0x650, b"RMAP", 0x10000, len(MAIN_MAP), len(MAIN_MAP), 64 - SEG)
    struct.pack_into("<4sIIII", h, 0x690, b"RMAP", 0x10000, len(META_MAP), len(META_MAP),
                     64 - META_SEG)
    for off in (EXTRA_DATA_A, EXTRA_DATA_B):
        h[off:off + 0x200] = extra_data
    h[DUPLEX_MASTER_A:DUPLEX_MASTER_A + 0x40] = duplex_master if duplex_index == 0 else bytes(0x40)
    h[DUPLEX_MASTER_B:DUPLEX_MASTER_B + 0x40] = duplex_master
    for a, b, v in ((IVFC_MASTER_A, IVFC_MASTER_B, ivfc_master),
                    (FAT_IVFC_MASTER_A, FAT_IVFC_MASTER_B, fat_ivfc_master)):
        h[a:a + 0x20] = v
        h[b:b + 0x20] = v
    h[0x108:0x128] = hashlib.sha256(h[0x300:]).digest()
    return h[0x100:]


def extra_data(save_id, timestamp, commit_id, flags, owner_id):
    """SaveDataExtraData of a system save."""
    attr = struct.pack("<Q16sQBBH28x", 0, bytes(16), save_id, 0, 0, 0)  # SaveDataAttribute
    return struct.pack("<64sQQIIQQQ", attr, owner_id, timestamp, flags, 0,
                       BLOCKS * BLOCK, BLOCKS * BLOCK, commit_id).ljust(0x200, b"\0")


def remap_entries(segments, seg_shift):
    return b"".join(struct.pack("<QQQII", i << seg_shift, phys, size, align, 0)
                    for i, (size, phys, align) in enumerate(segments))


def ivfc_hash(salt, block):
    if not any(block):
        return bytes(0x20)  # all-zero blocks have an all-zero hash
    h = bytearray(hashlib.sha256(salt + block).digest())
    h[0x1F] |= 0x80
    return bytes(h)


def ivfc_levels(data, seed, nlevels):
    """Hash @data into @nlevels-1 hash levels; return ([levels top..bottom], master)."""
    salts = [hmac.new(k, seed, hashlib.sha256).digest() for k in SALT_KEYS[:nlevels]]
    levels = []
    cur = data
    for lvl in range(nlevels - 1, 0, -1):
        hashes = b"".join(ivfc_hash(salts[lvl], cur[o:o + BLOCK]) for o in range(0, len(cur), BLOCK))
        cur = hashes.ljust(BLOCK, b"\0")
        levels.insert(0, cur)
    return levels, ivfc_hash(salts[0], levels[0])


class _Tables:
    """The save FS core contents: dir/file tables, allocation table, data."""

    def __init__(self):
        self.dirs = [("", 0)]   # (name, parent dir index); root is dir 2
        self.files = []         # (name, parent dir index, data, start block)
        self.next_block = 2

    def dir_index(self, path_parts):
        parent = 2
        for name in path_parts:
            for i, (n, p) in enumerate(self.dirs):
                if n == name and p == parent and i:
                    parent = i + 2
                    break
            else:
                self.dirs.append((name, parent))
                parent = len(self.dirs) + 1
        return parent

    def add_file(self, path, data):
        parts = path.strip("/").split("/")
        for name in parts:
            if not 0 < len(name.encode()) <= 0x40:
                raise ValueError(f"bad save file name in {path!r}")
        parent = self.dir_index(parts[:-1])
        nblocks = -(-len(data) // BLOCK)
        if self.next_block + nblocks > BLOCKS:
            raise ValueError("files do not fit in the save")
        start = self.next_block if nblocks else -0x80000000
        self.files.append((parts[-1], parent, data, start))
        self.next_block += nblocks

    @staticmethod
    def _table(entries):
        """Entries are (parent, name, sibling, value20); index 2.. in order."""
        n = len(entries) + 2
        t = bytearray(BLOCK)
        struct.pack_into("<II", t, 0, n, TABLE_CAPACITY)
        # Used list, most recently added first (entry 1 is its head).
        struct.pack_into("<i", t, ENTRY + 0x5C, n - 1 if entries else 0)
        for i, (parent, name, sibling, value) in enumerate(entries):
            o = (i + 2) * ENTRY
            struct.pack_into("<i64si20si", t, o, parent, name.encode(), sibling, value,
                             i + 1 if i else 0)
        return t

    def dir_table(self):
        entries = []
        for i, (name, parent) in enumerate(self.dirs):
            idx = i + 2
            # Children are linked newest first through the sibling field.
            child_dirs = [j + 2 for j, (_, p) in enumerate(self.dirs) if p == idx and j]
            child_files = [j + 2 for j, f in enumerate(self.files) if f[1] == idx]
            sibling = 0
            if i:
                same = [j + 2 for j, (_, p) in enumerate(self.dirs) if p == parent and j]
                pos = same.index(idx)
                sibling = same[pos - 1] if pos else 0
            value = struct.pack("<ii12x", child_dirs[-1] if child_dirs else 0,
                                child_files[-1] if child_files else 0)
            entries.append((parent if i else 0, name, sibling, value))
        return self._table(entries)

    def file_table(self):
        entries = []
        for i, (name, parent, data, start) in enumerate(self.files):
            same = [j + 2 for j, f in enumerate(self.files) if f[1] == parent]
            pos = same.index(i + 2)
            sibling = same[pos - 1] if pos else 0
            entries.append((parent, name, sibling, struct.pack("<iqq", start, len(data), 0)))
        return self._table(entries)

    def allocation_table(self):
        fat = bytearray(BLOCK)

        def entry(i, prev, nxt):
            struct.pack_into("<II", fat, i * 8, prev & 0xFFFFFFFF, nxt & 0xFFFFFFFF)

        def segment(first_block, nblocks):
            e = first_block + 1  # entry index = block + 1
            if nblocks == 1:
                entry(e, 0x80000000, 0)
            else:
                entry(e, 0x80000000, 0x80000000)
                entry(e + 1, 0x80000000 | e, e + nblocks - 1)
                entry(e + nblocks - 1, 0x80000000 | e, e + nblocks - 1)

        segment(DIR_TABLE_BLOCK, 1)
        segment(FILE_TABLE_BLOCK, 1)
        for _, _, data, start in self.files:
            if start >= 0:
                segment(start, -(-len(data) // BLOCK))
        free = BLOCKS - self.next_block
        entry(0, 0, self.next_block + 1 if free else 0)  # free list head
        if free:
            segment(self.next_block, free)
        return fat

    def data(self):
        d = bytearray(BLOCKS * BLOCK)
        d[DIR_TABLE_BLOCK * BLOCK:(DIR_TABLE_BLOCK + 1) * BLOCK] = self.dir_table()
        d[FILE_TABLE_BLOCK * BLOCK:(FILE_TABLE_BLOCK + 1) * BLOCK] = self.file_table()
        for _, _, data, start in self.files:
            if start >= 0:
                d[start * BLOCK:start * BLOCK + len(data)] = data
        return bytes(d)


def system_save(save_id, files, mac_key, seeds=None, timestamp=None, commit_id=None,
                flags=FLAGS_SYSTEM, owner_id=0):
    """Return the image of system save @save_id containing @files {path: bytes}.

    FS only lets programs other than @owner_id at the save with extra
    permissions, so a save a program creates for itself needs its ID here.
    """
    t = _Tables()
    for path, data in files.items():
        t.add_file(path, data)
    seed, fat_seed = seeds or (os.urandom(0x20), os.urandom(0x20))
    if timestamp is None:
        timestamp = int(time.time())
    if commit_id is None:
        commit_id = struct.unpack("<Q", os.urandom(8))[0]

    data = t.data()
    fat = bytes(t.allocation_table())
    (l1, l2, l3), master = ivfc_levels(data, seed, 4)
    (fat_l1, fat_l2), fat_master = ivfc_levels(fat, fat_seed, 3)

    # Journal bitmaps: identity map, the second half of the area free.
    jmap = b"".join(struct.pack("<II", 0x80000000 | i, 0) for i in range(BLOCKS)).ljust(0x200, b"\0")
    free = bytearray(0x200)
    for blk in range(BLOCKS, JOURNAL_PHYS_BLOCKS):
        w = blk // 32
        v = struct.unpack_from("<I", free, w * 4)[0] | (0x80000000 >> (blk % 32))
        struct.pack_into("<I", free, w * 4, v)

    meta = bytearray(0x1C000)
    for virt, contents in ((J_MAP, jmap), (J_FREE_BITMAP, bytes(free)), (IVFC_L1, l1),
                           (IVFC_L2, l2), (IVFC_L3, l3), (FAT, fat), (FAT_IVFC_L1, fat_l1),
                           (FAT_IVFC_L2, fat_l2)):
        phys = META_MAP[virt >> META_SEG][1]
        meta[phys:phys + len(contents)] = contents

    img = bytearray(IMAGE_SIZE)
    hdr = build_header(seed, fat_seed, master, fat_master,
                       extra_data(save_id, timestamp, commit_id, flags, owner_id))
    cmac = CMAC(algorithms.AES(mac_key))
    cmac.update(bytes(hdr[:0x200]))
    mac = cmac.finalize()
    for base in (HEADER_A, HEADER_B):
        img[base:base + 0x10] = mac
        img[base + 0x100:base + BLOCK] = hdr
    img[MAIN_MAP_ENTRIES:MAIN_MAP_ENTRIES + 0x4000] = remap_entries(MAIN_MAP, SEG).ljust(0x4000, b"\0")
    img[META_MAP_ENTRIES:META_MAP_ENTRIES + 0x4000] = \
        remap_entries(META_MAP, META_SEG).ljust(0x4000, b"\0")
    # Duplex bitmaps are zero (copy A everywhere); both copies hold the data anyway.
    for seg in (DUPLEX_A, DUPLEX_B):
        off = MAP_DATA + MAIN_MAP[seg >> SEG][1]
        img[off:off + len(meta)] = meta
    joff = MAP_DATA + MAIN_MAP[JOURNAL >> SEG][1]
    img[joff:joff + len(data)] = data
    return bytes(img)
