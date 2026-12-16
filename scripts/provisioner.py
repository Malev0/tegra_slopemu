#!/usr/bin/env python3
#
# Create a fresh Nintendo Switch eMMC image and install a firmware dump.
#
# This work is licensed under the terms of the GNU GPL, version 2 or
# later.  See the COPYING file in the top-level directory.
#
# From a firmware dump it builds BOOT0/BOOT1 (BCTs, package1), BCPKG2
# (BootConfig, package2), the SYSTEM contents and the ncm content meta
# database save, like EmmcHaccGen does (see nxfw.py, nxsave.py).  Around
# that it lays out the GPT, the console's PRODINFO/PRODINFOF and FAT
# volumes formatted the way Nintendo's factory images are, filled with
# mtools.  The result uses the layout of the tegrax1 eMMC model
# (BOOT0 || BOOT1 || USER area) and is plaintext unless --encrypt is
# given, i.e. meant to be used through the nxbis block driver.

import argparse
import hashlib
import os
import struct
import subprocess
import sys
import tempfile
import uuid
import zlib
from typing import NamedTuple, Optional

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from flashtool import (BOOT_SIZE, DEFAULT_QEMU_IMG, SECTOR, USER_OFFSET,  # noqa: E402
                       Tool, blk, die, out_format)
import nxfw  # noqa: E402
import nxsave  # noqa: E402


class Partition(NamedTuple):
    name: str
    first: int  # LBA within the USER area
    count: Optional[int]  # sectors; None = rest of the eMMC
    type_guid: str


# GPT of a retail 32 GB console; only the size of USER differs between eMMC
# sizes.
NX_PARTITIONS = [
    Partition("PRODINFO",               0x22,     0x1FDE,   "98109e25-64e2-4c95-8a77-414916f5bceb"),
    Partition("PRODINFOF",              0x2000,   0x2000,   "f3056aec-5449-494c-9f2c-5fdcb75b6e6e"),
    Partition("BCPKG2-1-Normal-Main",   0x4000,   0x4000,   "5365de36-911b-4bb4-8ff9-aa1ebcd73990"),
    Partition("BCPKG2-2-Normal-Sub",    0x8000,   0x4000,   "8455717b-bd2b-4162-8454-91695218fc38"),
    Partition("BCPKG2-3-SafeMode-Main", 0xC000,   0x4000,   "8ed6c9a6-9c48-490b-bbeb-001d17a4c0f7"),
    Partition("BCPKG2-4-SafeMode-Sub",  0x10000,  0x4000,   "5e99751c-56c9-47cc-aa30-b65039888917"),
    Partition("BCPKG2-5-Repair-Main",   0x14000,  0x4000,   "c447d9a2-24b7-468a-98c8-595cd077165a"),
    Partition("BCPKG2-6-Repair-Sub",    0x18000,  0x4000,   "9586e1a1-3aa2-4c90-91b3-2f4a5195b4d2"),
    Partition("SAFE",                   0x1C000,  0x20000,  "a44f9f6b-4ed3-441f-a34a-56aaa136bc6a"),
    Partition("SYSTEM",                 0x3C000,  0x500000, "acb0cdf0-4f72-432d-aa0d-5388c733b224"),
    Partition("USER",                   0x53C000, None,     "2b777f63-e842-47af-94c4-25a7f18b2280"),
]
USER_ALIGN = 0x8000  # sectors (16 MiB)
# FAT32 sectors per cluster, as in Nintendo's factory images.
FAT32_SPC = {"SAFE": 1, "SYSTEM": 32, "USER": 32}
BOOT0_FW_SIZE = 0x180000  # BCTs and package1; the keyblob area follows
KEYBLOB_AREA_SIZE = 0x4000


# -- GPT --------------------------------------------------------------------

def gpt_entry(p):
    return (uuid.UUID(p.type_guid).bytes_le + uuid.uuid4().bytes_le +
            struct.pack("<QQQ", p.first, p.first + p.count - 1, 1) +
            p.name.encode("utf-16-le").ljust(72, b"\0"))


def gpt_header(cur, backup, last_usable, disk_guid, entries_lba, num_entries, entries_crc):
    hdr = bytearray(struct.pack("<8sIIIIQQQQ16sQIII", b"EFI PART", 0x10000, 92, 0, 0,
                                cur, backup, 34, last_usable, disk_guid,
                                entries_lba, num_entries, 128, entries_crc))
    struct.pack_into("<I", hdr, 16, zlib.crc32(hdr))
    return bytes(hdr).ljust(SECTOR, b"\0")


def build_gpt(disk_sectors, parts):
    """Return (LBA 0-33, LBA n-33..n-1) of a GPT for a disk of @disk_sectors."""
    # Like retail consoles, only list the real partitions: the PK11 bootloader
    # panics (0xF0A00034) on any entry with first_lba >= last_lba.
    entries = b"".join(gpt_entry(p) for p in parts)
    crc = zlib.crc32(entries)
    entries = entries.ljust(128 * 128, b"\0")
    n = len(parts)
    guid = uuid.uuid4().bytes_le
    last = disk_sectors - 34
    mbr = bytearray(SECTOR)
    mbr[446:462] = struct.pack("<B3sB3sII", 0, b"\x00\x02\x00", 0xEE, b"\xff\xff\xff",
                               1, min(disk_sectors - 1, 0xFFFFFFFF))
    mbr[510:512] = b"\x55\xaa"
    primary = bytes(mbr) + gpt_header(1, disk_sectors - 1, last, guid, 2, n, crc) + entries
    backup = entries + gpt_header(disk_sectors - 1, 1, last, guid, disk_sectors - 33, n, crc)
    return primary, backup


# -- FAT --------------------------------------------------------------------

def fat_boot_sector(spc, reserved, root_entries, total16, fatsz16, total32):
    bs = bytearray(SECTOR)
    bs[0:3] = b"\xeb\xe9\x90"
    struct.pack_into("<HBHBHHBHHHII", bs, 0x0B, SECTOR, spc, reserved, 2, root_entries,
                     total16, 0xF8, fatsz16, 63, 16, 0, total32)
    bs[510:512] = b"\x55\xaa"
    return bs


def write_fat32(f, off, sectors, spc):
    """Format an empty FAT32 volume laid out like Nintendo's factory images."""
    reserved = 32
    fatsz = -(-sectors // (spc * 128))
    clusters = (sectors - reserved - 2 * fatsz) // spc
    if clusters < 65525:
        die(f"{sectors} sectors is too small for FAT32 with {spc} sectors per cluster")
    bs = fat_boot_sector(spc, reserved, 0, 0, 0, sectors)
    struct.pack_into("<IHHIHH", bs, 0x24, fatsz, 0, 0, 2, 1, 6)
    struct.pack_into("<BBBI11s8s", bs, 0x40, 0x80, 0, 0x29, 0, b"NO NAME    ", b"FAT32   ")
    fsinfo = bytearray(SECTOR)
    fsinfo[0:4] = b"RRaA"
    fsinfo[0x1E4:0x1E8] = b"rrAa"
    struct.pack_into("<II", fsinfo, 0x1E8, 0xFFFFFFFF, 0xFFFFFFFF)
    fsinfo[510:512] = b"\x55\xaa"
    meta = bytearray(reserved * SECTOR)
    for s, data in ((0, bs), (1, fsinfo), (6, bs), (7, fsinfo)):
        meta[s * SECTOR:(s + 1) * SECTOR] = data
    fat = struct.pack("<III", 0x0FFFFFF8, 0x0FFFFFFF, 0x0FFFFFFF).ljust(fatsz * SECTOR, b"\0")
    f.seek(off)
    f.write(meta + fat + fat + bytes(spc * SECTOR))  # + empty root directory cluster


def write_fat12(f, off, sectors):
    """Format an empty FAT12 volume like a factory PRODINFOF."""
    spc, root_entries = 32, 512
    root_sectors = root_entries * 32 // SECTOR
    fatsz = 1
    while True:
        clusters = (sectors - 1 - 2 * fatsz - root_sectors) // spc
        need = -(-((clusters + 2) * 3 // 2) // SECTOR)
        if need <= fatsz:
            break
        fatsz = need
    bs = fat_boot_sector(spc, 1, root_entries, sectors, fatsz, 0)
    struct.pack_into("<BBBI11s8s", bs, 0x24, 0x80, 0, 0x29, 0, b"NO NAME    ", b"FAT12   ")
    fat = b"\xf8\xff\xff".ljust(fatsz * SECTOR, b"\0")
    f.seek(off)
    f.write(bs + fat + fat + bytes(root_sectors * SECTOR))


def fat_populate(image, off, src_dir):
    """Copy the contents of @src_dir into the FAT volume at byte @off of @image."""
    entries = sorted(os.listdir(src_dir))
    if not entries:
        return
    env = dict(os.environ, MTOOLS_SKIP_CHECK="1",
               SOURCE_DATE_EPOCH="315532800")  # 1980-01-01, as in factory images
    r = subprocess.run(["mcopy", "-s", "-Q", "-i", f"{image}@@{off}",
                        *[os.path.join(src_dir, e) for e in entries], "::/"],
                       env=env, capture_output=True, text=True)
    if r.returncode:
        die(f"mcopy into {src_dir} failed: {r.stderr.strip()}")


# -- inputs -----------------------------------------------------------------

def parse_size(s):
    units = {"K": 1 << 10, "M": 1 << 20, "G": 1 << 30, "T": 1 << 40}
    s = s.strip().upper().removesuffix("B").removesuffix("I")
    if s and s[-1] in units:
        return int(float(s[:-1]) * units[s[-1]])
    return int(s, 0)


def read_file(path, max_size, what):
    with open(path, "rb") as f:
        data = f.read(max_size + 1)
    if len(data) > max_size:
        die(f"{what} {path} is larger than 0x{max_size:x} bytes")
    return data


# Directories of a freshly initialized console (as EmmcHaccGen creates them).
FAT_SKELETON = {
    "SAFE": ["Contents/placehld", "Contents/registered", "save"],
    "SYSTEM": ["Contents/placehld", "Contents/registered", "save"],
    "USER": ["Album", "Contents/placehld", "Contents/registered", "save", "saveMeta", "temp"],
}
NCM_SAVE_ID = 0x8000000000000120
SAVE_INDEXER_SAVE_ID = 0x8000000000000000
IDGEN_SAVE_ID = 0x8000000000000011
ACCOUNT_PROGRAM_ID = 0x010000000000001E
CAL0_WLAN_MAC, CAL0_SERIAL = 0x210, 0x250


def idgen_context(prodinfo):
    """account's UUID generator state (idgen:/context.bin), as on first boot.

    account derives it from the Wi-Fi MAC that nifm reports.  Under TCG it
    can ask nifm before nifm has picked up wlan's interface, find none and
    abort, so the context is written here the way account would.  The time
    point is left zero: account then restarts the clock sequence on the
    console's own steady clock and keeps the node.
    """
    serial = prodinfo[CAL0_SERIAL:CAL0_SERIAL + 0x18].split(b"\0")[0]
    mac = prodinfo[CAL0_WLAN_MAC:CAL0_WLAN_MAC + 6]
    d = hashlib.sha1(os.urandom(16) + serial + mac).digest()
    le = lambda b: int.from_bytes(b, "little")
    clock_seq = (le(d[6:8]) ^ le(d[14:16])) & 0x3FFF
    node = (le(d[0:6]) ^ le(d[8:14]) ^ le(d[16:20])) & 0xFFFFFFFFFFFE | 1
    return struct.pack("<24sqIHHQ", bytes(24), 0, 0, clock_seq, 0, node)


def stage_partitions(root, fw, keys, exfat, prodinfo):
    """Create the SAFE/SYSTEM/USER trees under @root; NCAs are symlinked."""
    for name, dirs in FAT_SKELETON.items():
        for d in dirs:
            os.makedirs(os.path.join(root, name, d))
    registered = os.path.join(root, "SYSTEM", "Contents", "registered")
    for name, src in fw.system_files():
        os.symlink(os.path.abspath(src), os.path.join(registered, name))

    save_dir = os.path.join(root, "SYSTEM", "save")
    mac_key = keys["save_mac_key"]
    ncm = nxsave.system_save(NCM_SAVE_ID, {"/meta/imkvdb.arc": fw.imkvdb(exfat)}, mac_key)
    # Owner and flags as when account creates the save itself.
    idgen = nxsave.system_save(IDGEN_SAVE_ID, {"/context.bin": idgen_context(prodinfo)},
                               mac_key, flags=1, owner_id=ACCOUNT_PROGRAM_ID)
    # The fs save indexer lists the saves with their sizes, in key order.
    index = nxfw.imkv([nxfw.imen(struct.pack("<24xQ32x", sid), struct.pack("<QQ48x", sid, len(data)))
                       for sid, data in sorted(((NCM_SAVE_ID, ncm), (IDGEN_SAVE_ID, idgen)))])
    indexer = nxsave.system_save(SAVE_INDEXER_SAVE_ID, {
        "/imkvdb.arc": index,
        "/lastPublishedId": bytes(8),
    }, mac_key)
    for sid, data in ((NCM_SAVE_ID, ncm), (IDGEN_SAVE_ID, idgen),
                      (SAVE_INDEXER_SAVE_ID, indexer)):
        with open(os.path.join(save_dir, f"{sid:016x}"), "wb") as f:
            f.write(data)


# -- main -------------------------------------------------------------------

def layout(a):
    disk_sectors = parse_size(a.size) // SECTOR
    user = NX_PARTITIONS[-1]
    if a.user_size:
        user_sectors = parse_size(a.user_size) // SECTOR
    else:
        user_sectors = (disk_sectors - 34 - user.first) // USER_ALIGN * USER_ALIGN
    if user_sectors <= 0 or user.first + user_sectors > disk_sectors - 33:
        die(f"USER does not fit in a {a.size} eMMC")
    return disk_sectors, NX_PARTITIONS[:-1] + [user._replace(count=user_sectors)]


def build_image(path, a, boot, staged, disk_sectors, parts, prodinfo):
    offset = {p.name: USER_OFFSET + p.first * SECTOR for p in parts}

    prodinfof = None
    if a.prodinfof:
        prodinfof = read_file(a.prodinfof, 0x2000 * SECTOR, "PRODINFOF")
        if prodinfof[510:512] != b"\x55\xaa":
            die(f"{a.prodinfof} is not a FAT volume; is it still encrypted?")

    with open(path, "xb") as f:
        f.truncate(USER_OFFSET + disk_sectors * SECTOR)

        boot0, boot1, bcpkg2_normal, bcpkg2_safe = boot
        f.write(boot0)
        if a.keyblobs_from:
            with open(a.keyblobs_from, "rb") as src:
                src.seek(BOOT0_FW_SIZE)
                f.write(src.read(KEYBLOB_AREA_SIZE))
        f.seek(BOOT_SIZE)
        f.write(boot1)

        primary, backup = build_gpt(disk_sectors, parts)
        f.seek(USER_OFFSET)
        f.write(primary)
        f.seek(USER_OFFSET + (disk_sectors - 33) * SECTOR)
        f.write(backup)

        f.seek(offset["PRODINFO"])
        f.write(prodinfo)
        if prodinfof:
            f.seek(offset["PRODINFOF"])
            f.write(prodinfof)
        else:
            write_fat12(f, offset["PRODINFOF"], 0x2000)

        # Main and sub copies of the normal and safe mode packages; the
        # repair ones (BCPKG2-5/6) are left empty, as EmmcHaccGen does.
        for p, data in zip(parts[2:6], (bcpkg2_normal, bcpkg2_normal, bcpkg2_safe, bcpkg2_safe)):
            f.seek(offset[p.name])
            f.write(data)

        for p in parts:
            if p.name in FAT32_SPC:
                write_fat32(f, offset[p.name], p.count, FAT32_SPC[p.name])

    for name in FAT32_SPC:
        fat_populate(path, offset[name], os.path.join(staged, name))


def main():
    ap = argparse.ArgumentParser(
        description="Create a fresh Switch eMMC image and install a firmware dump.")
    ap.add_argument("-o", "--output", required=True)
    ap.add_argument("-O", "--format", help="output format (default: from extension)")
    ap.add_argument("--size", default="8G", help="eMMC user area size (default: 8G)")
    ap.add_argument("--user-size", help="USER partition size (default: fill the eMMC)")
    ap.add_argument("--prodinfo", required=True, help="decrypted PRODINFO of a console")
    ap.add_argument("--prodinfof", help="decrypted PRODINFOF (default: empty FAT12)")
    ap.add_argument("--keyblobs-from", metavar="BOOT0",
                    help="copy the keyblob area (0x180000) from this console BOOT0 dump")
    ap.add_argument("--firmware", required=True, help="firmware dump directory (.nca files)")
    ap.add_argument("--mariko", action="store_true", help="Mariko BCT/package1")
    ap.add_argument("--no-exfat", action="store_true",
                    help="use the non-exFAT boot packages even if exFAT ones exist")
    ap.add_argument("--keys", action="append",
                    help="keys file with master keys and the console's device_key "
                         "(bis_key_00..03 for --encrypt); repeatable, later files take "
                         "precedence (default: ~/.switch/prod.keys)")
    ap.add_argument("--encrypt", action="store_true",
                    help="write BIS partitions encrypted (default: plaintext, for nxbis)")
    ap.add_argument("--qemu-img", default=os.environ.get("QEMU_IMG", DEFAULT_QEMU_IMG),
                    help="qemu-img binary (default: build/qemu-img, or $QEMU_IMG)")
    ap.add_argument("-q", "--quiet", action="store_true", help="no progress output")
    a = ap.parse_args()

    key_files = [os.path.expanduser(k) for k in (a.keys or ["~/.switch/prod.keys"])]
    a.keys = key_files[-1]  # flashtool.Tool reads the BIS keys for --encrypt from one file
    t = Tool(a)
    disk_sectors, parts = layout(a)
    prodinfo = read_file(a.prodinfo, 0x1FDE * SECTOR, "PRODINFO")
    if prodinfo[:4] != b"CAL0":
        die(f"{a.prodinfo} does not start with CAL0; is it still encrypted?")
    keys = nxfw.Keys(key_files)
    fw = nxfw.Firmware(a.firmware, keys)
    if fw.version[0] < 5:
        die("firmware before 5.0.0 uses v4 save data, which is not supported")
    bad = fw.verify_names()
    if bad:
        die(f"NCA contents do not match their names (bad dump?): {', '.join(bad[:5])}")
    exfat = fw.has_exfat() and not a.no_exfat
    boot = fw.boot_images(exfat, a.mariko)
    print(f"provisioner: firmware {'.'.join(map(str, fw.version))}, {len(fw.ncas)} NCAs, "
          f"{'exFAT' if exfat else 'FAT32 only'}", file=sys.stderr)
    fmt = out_format(a.output, a.format)
    if os.path.exists(a.output):
        die(f"{a.output} already exists")
    # Work next to the output: images are large and /tmp may be RAM-backed.
    out_dir = os.path.dirname(os.path.abspath(a.output))
    with tempfile.TemporaryDirectory(dir=out_dir, prefix=".provisioner-") as work:
        staged = os.path.join(work, "fs")
        stage_partitions(staged, fw, keys, exfat, prodinfo)
        raw = os.path.join(work, "emmc.raw")
        build_image(raw, a, boot, staged, disk_sectors, parts, prodinfo)
        if fmt == "raw" and not a.encrypt:
            os.replace(raw, a.output)
        else:
            src = blk(raw, "raw")
            t.export(t.nxbis(src) if a.encrypt else src, a.output, fmt, crypto=a.encrypt)
    user = parts[-1].count * SECTOR
    print(f"provisioner: wrote {a.output} ({fmt}, "
          f"{'encrypted' if a.encrypt else 'plaintext'}, USER {user / (1 << 30):.2f} GiB)",
          file=sys.stderr)


if __name__ == "__main__":
    main()
