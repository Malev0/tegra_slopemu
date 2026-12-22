#!/usr/bin/env python3
"""nand_install: host-side NSP inspector and NAND image installer for the Ounce emulator.

Sub-commands:
  info <nsp...>                 parse PFS0 / cnmt / tickets / NCA headers (no key material is ever printed)
  grow <src.img> <dst.img>      sparse copy of a NAND image with a bigger USER partition
  install <img> <nsp...>        place the NCAs, tickets and a registration manifest into USER:/Contents
  list <img>                    show partitions and the USER:/Contents tree
  titles <img>                  the titles this tool put on the image, one line each (see cmd_titles)
  add <img> --from <list>       install the NSPs named in a text file, growing the image when it is too small
  remove <img> <application id> take a title off: at once if it only waits, else at the next boot
  keep <img> <application id>   take back a removal that has not been done yet

Image layout (see tools/mknand/mknand.c and Ozone/stratosphere/fs/source/fs_nand.cpp): sparse GPT image,
PRODINFOF/SAFE/SYSTEM/USER are FAT volumes mounted by FatFs (512 byte sectors).

Content layout (see Ozone libstratosphere ncm_content_manager_impl.cpp / ncm_make_path.cpp / ncm_content_storage_impl.cpp):
  BuiltInUser uses MakeSha256HierarchicalContentFilePath_ForFat16KCluster with root "<User>:/Contents" and the
  base directory "/registered": USER:/Contents/registered/%08X/<content id hex>.nca where the %08X value is
  the first byte of SHA-256(raw 16 byte content id).
  This tool stages them in USER:/Contents/pending/nca; the guest installer (boot_install_titles.cpp) moves them
  once ncm has their content meta, because ns deletes registered contents without content meta when it starts.
  Contents that do not fit one FAT32 file use the FsLib concatenation layout: a directory with the archive
  attribute holding files 00, 01, ... of SPLIT_SIZE bytes each (the last one is shorter).

Keys are read at run time from files given with --keys / --title-keys and never printed or written.
"""
import argparse
import base64
import ctypes
import hashlib
import json
import os
import re
import struct
import sys
import time
import zlib

import numpy as np
from Crypto.Cipher import AES
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

SECTOR = 512
MiB = 1024 * 1024
GiB = 1024 * MiB
SPLIT_SIZE = 0xFFFF0000          # FsLib concatenation file part size
BUFSZ = 8 * MiB
FAT_EOC = 0x0FFFFFFF
FAT_MASK = 0x0FFFFFFF
ATTR_RO, ATTR_HID, ATTR_SYS, ATTR_VOL, ATTR_DIR, ATTR_ARC = 0x01, 0x02, 0x04, 0x08, 0x10, 0x20
ATTR_LFN = 0x0F
PROGRESS_SECONDS = 20
FAT_TIME = ((2026 - 1980) << 25) | (1 << 21) | (1 << 16)   # same constant as mknand's get_fattime

# Same table as mknand.c (name, size, is FAT, cluster size).
MKNAND_PARTS = [
    ("PRODINFO", 4 * MiB, False, 0), ("PRODINFOF", 8 * MiB, True, 0),
    ("BCPKG2-1-Normal-Main", 8 * MiB, False, 0), ("BCPKG2-2-Normal-Sub", 8 * MiB, False, 0),
    ("BCPKG2-3-SafeMode-Main", 8 * MiB, False, 0), ("BCPKG2-4-SafeMode-Sub", 8 * MiB, False, 0),
    ("BCPKG2-5-Repair-Main", 8 * MiB, False, 0), ("BCPKG2-6-Repair-Sub", 8 * MiB, False, 0),
    ("SAFE", 64 * MiB, True, 0), ("SYSTEM", 2560 * MiB, True, 16384), ("USER", 4096 * MiB, True, 16384),
]

META_TYPES = {0x00: "Invalid", 0x01: "SystemProgram", 0x02: "SystemData", 0x03: "SystemUpdate",
              0x04: "BootImagePackage", 0x05: "BootImagePackageSafe", 0x80: "Application",
              0x81: "Patch", 0x82: "AddOnContent", 0x83: "Delta", 0x84: "DataPatch"}
CONTENT_TYPES = {0: "Meta", 1: "Program", 2: "Data", 3: "Control", 4: "HtmlDocument", 5: "LegalInformation",
                 6: "DeltaFragment"}
NCA_CONTENT_TYPES = {0: "Program", 1: "Meta", 2: "Control", 3: "Manual", 4: "Data", 5: "PublicData"}
FS_TYPES = {0: "RomFS", 1: "PartitionFS"}
HASH_TYPES = {0: "Auto", 1: "None", 2: "HierarchicalSha256", 3: "HierarchicalIntegrity", 4: "AutoSha3",
              5: "HierarchicalSha3256", 6: "HierarchicalIntegritySha3"}
ENC_TYPES = {0: "Auto", 1: "None", 2: "AesXts", 3: "AesCtr", 4: "AesCtrEx", 5: "AesCtrSkip", 6: "AesCtrExSkip"}


class ToolError(Exception):
    pass


class NoSpaceError(ToolError):
    def __init__(self, missing):
        super().__init__("not enough free space in the USER partition")
        self.missing = missing


# --------------------------------------------------------------------------------------------- keys

class Keys:
    """Holds keys in memory only. Nothing here is ever printed."""

    def __init__(self, prod_path=None, title_path=None):
        self.k = {}
        self.t = {}
        if prod_path:
            self._load(prod_path, self.k)
        if title_path:
            self._load(title_path, self.t)

    @staticmethod
    def _load(path, dst):
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as f:
                for line in f:
                    line = line.strip()
                    if not line or line[0] in ";#" or "=" not in line:
                        continue
                    name, val = line.split("=", 1)
                    name = name.strip().lower()
                    val = val.strip()
                    try:
                        dst[name] = bytes.fromhex(val)
                    except ValueError:
                        pass
        except OSError as e:
            raise ToolError("cannot read key file %s: %s" % (path, e.strerror))

    def get(self, name):
        return self.k.get(name)

    def has(self, name):
        return name in self.k


def kak_name(kaek_index, gen):
    return "key_area_key_%s_%02x" % (("application", "ocean", "system")[kaek_index], gen)


# ------------------------------------------------------------------------------------------ crypto

def xts_decrypt_header(raw, header_key):
    """Nintendo AES-128-XTS: 0x200 sectors, tweak is the sector number big endian."""
    out = bytearray()
    for i in range((len(raw) + 0x1FF) // 0x200):
        d = Cipher(algorithms.AES(header_key), modes.XTS(i.to_bytes(16, "big"))).decryptor()
        out += d.update(raw[i * 0x200:(i + 1) * 0x200]) + d.finalize()
    return bytes(out)


def ecb_decrypt(key, data):
    return AES.new(key, AES.MODE_ECB).decrypt(data)


def ctr_xcrypt(key, section_ctr_raw, abs_offset, data):
    """AES-CTR as used by NCA sections: IV = reversed 8 byte section counter || BE64(offset/16)."""
    base = abs_offset & ~0xF
    iv = bytes(reversed(section_ctr_raw[:8])) + (base >> 4).to_bytes(8, "big")
    c = AES.new(key, AES.MODE_CTR, nonce=b"", initial_value=iv)
    skip = abs_offset - base
    if skip:
        c.decrypt(b"\0" * skip)
    return c.decrypt(data)


# --------------------------------------------------------------------------------------------- PFS0

class Pfs0:
    """PFS0 container on a file (or a window into one)."""

    def __init__(self, f, base=0, limit=None):
        self.f = f
        self.base = base
        f.seek(base)
        hdr = f.read(0x10)
        if len(hdr) < 0x10 or hdr[:4] != b"PFS0":
            raise ToolError("not a PFS0 container")
        n, strsz = struct.unpack_from("<II", hdr, 4)
        ents = f.read(n * 0x18)
        strtab = f.read(strsz)
        self.data_off = base + 0x10 + n * 0x18 + strsz
        self.entries = []
        for i in range(n):
            off, size, stroff, _ = struct.unpack_from("<QQII", ents, i * 0x18)
            name = strtab[stroff:strtab.index(b"\0", stroff)].decode("utf-8", "replace")
            self.entries.append((name, self.data_off + off, size))

    def find(self, suffix):
        return [e for e in self.entries if e[0].lower().endswith(suffix)]

    def read(self, entry, off, n):
        self.f.seek(entry[1] + off)
        return self.f.read(max(0, min(n, entry[2] - off)))


class MemFile:
    def __init__(self, data):
        self.d = data
        self.p = 0

    def seek(self, p):
        self.p = p

    def read(self, n):
        b = self.d[self.p:self.p + n]
        self.p += len(b)
        return b


# ---------------------------------------------------------------------------------------------- NCA

class NcaSection:
    pass


class Nca:
    def __init__(self, f, entry, keys):
        """entry: (name, abs offset, size) in file f."""
        self.f, self.entry, self.keys = f, entry, keys
        self.name, self.base, self.size = entry
        hk = keys.get("header_key")
        self.header_ok = False
        if hk is None or len(hk) != 32:
            return
        f.seek(self.base)
        raw = f.read(0xC00)
        if len(raw) < 0xC00:
            return
        h = xts_decrypt_header(raw, hk)
        self.h = h
        self.magic = h[0x200:0x204]
        if self.magic not in (b"NCA3", b"NCA2", b"NCA0"):
            return
        self.header_ok = True
        self.dist = h[0x204]
        self.content_type = h[0x205]
        self.keygen_old = h[0x206]
        self.kaek_index = h[0x207]
        self.content_size = struct.unpack_from("<Q", h, 0x208)[0]
        self.program_id = struct.unpack_from("<Q", h, 0x210)[0]
        self.keygen_new = h[0x220]
        self.rights_id = h[0x230:0x240]
        self.has_rights = any(self.rights_id)
        g = max(self.keygen_old, self.keygen_new)
        self.keygen = g - 1 if g > 0 else 0
        self.sections = []
        for i in range(4):
            start, end = struct.unpack_from("<II", h, 0x240 + i * 0x10)
            if end <= start:
                continue
            fh = h[0x400 + i * 0x200:0x400 + (i + 1) * 0x200]
            s = NcaSection()
            s.index, s.start, s.end = i, start * 0x200, end * 0x200
            s.fs_type, s.hash_type, s.enc_type = fh[2], fh[3], fh[4]
            s.ctr_raw = fh[0x140:0x148]
            s.fh = fh
            self.sections.append(s)

    # -- key handling
    def kak(self):
        return self.keys.get(kak_name(self.kaek_index, self.keygen)) if self.magic != b"NCA0" else None

    def key_area(self):
        k = self.kak()
        if k is None:
            return None
        return ecb_decrypt(k, self.h[0x300:0x340])

    def titlekek(self):
        return self.keys.get("titlekek_%02x" % self.keygen)

    def keys_needed_present(self, tikdb):
        """True if everything needed to decrypt section data is available (yes/no only)."""
        if not self.header_ok:
            return False
        if self.has_rights:
            return self.title_key_candidates(tikdb) != []
        return self.key_area() is not None

    def title_key_candidates(self, tikdb):
        out = []
        kek = self.titlekek()
        rid = self.rights_id.hex()
        tk = tikdb.get(rid)
        if tk is not None and kek is not None:
            out.append(ecb_decrypt(kek, tk))     # encrypted title key from a ticket
        raw = self.keys.t.get(rid)
        if raw is not None:
            out.append(raw)                      # title.keys: taken as-is
            if kek is not None:
                out.append(ecb_decrypt(kek, raw))   # ... or encrypted
        return out

    def ctr_key_candidates(self, tikdb):
        if self.has_rights:
            return [k for k in self.title_key_candidates(tikdb)]
        ka = self.key_area()
        return [ka[0x20:0x30]] if ka else []

    def read_section(self, sec, off, n, key=None):
        if sec.enc_type == 1:
            self.f.seek(self.base + sec.start + off)
            return self.f.read(n)
        if sec.enc_type not in (0, 3):
            raise ToolError("unsupported section encryption %s" % ENC_TYPES.get(sec.enc_type, sec.enc_type))
        self.f.seek(self.base + sec.start + off)
        data = self.f.read(n)
        return ctr_xcrypt(key, sec.ctr_raw, sec.start + off, data)

    def check_key(self, sec, key):
        """Try to verify that key decrypts this section: True/False, or None if not checkable."""
        try:
            if sec.enc_type not in (0, 3):
                return None
            if sec.hash_type == 2:   # HierarchicalSha256: PFS0 at layer 1
                lo = struct.unpack_from("<Q", sec.fh, 0x30 + 0x10)[0]
                return self.read_section(sec, lo, 4, key) == b"PFS0"
            if sec.hash_type == 3 and sec.fh[8:12] == b"IVFC":
                lo, ls = struct.unpack_from("<QQ", sec.fh, 8 + 0x10)
                master = sec.fh[8 + 0xC0:8 + 0xE0]
                return hashlib.sha256(self.read_section(sec, lo, ls, key)).digest() == master
        except (struct.error, ToolError):
            return None
        return None


# ------------------------------------------------------------------------------------------ tickets

def parse_ticket(b):
    sig = struct.unpack_from("<I", b, 0)[0]
    sizes = {0x10000: 0x200, 0x10001: 0x100, 0x10002: 0x3C, 0x10003: 0x200, 0x10004: 0x100, 0x10005: 0x3C}
    if sig not in sizes:
        raise ToolError("unknown ticket signature type")
    body = 4 + sizes[sig] + 0x3C if sig not in (0x10002, 0x10005) else 4 + 0x3C + 0x40
    t = {}
    t["rights_id"] = b[body + 0x160:body + 0x170]
    t["key_type"] = b[body + 0x141]
    t["keyblock"] = b[body + 0x40:body + 0x140]
    t["size"] = len(b)
    return t


# --------------------------------------------------------------------------------------------- cnmt

class Cnmt:
    def __init__(self, blob):
        self.blob = blob
        (self.title_id, self.version, self.type, _pad, self.ext_size, self.content_count,
         self.meta_count, self.attributes, _p2, self.req_download_sys) = struct.unpack_from("<QIBBHHHB3sI", blob, 8 - 8)
        # struct layout: 0x00 id, 0x08 version, 0x0C type, 0x0D pad, 0x0E ext size, 0x10 count, 0x12 meta count,
        # 0x14 attributes, 0x15 pad[3], 0x18 required download system version
        self.ext_header = blob[0x20:0x20 + self.ext_size]
        self.contents = []
        p = 0x20 + self.ext_size
        for i in range(self.content_count):
            r = blob[p:p + 0x38]
            size = int.from_bytes(r[0x30:0x36], "little")
            self.contents.append({"hash": r[:0x20], "id": r[0x20:0x30], "size": size, "type": r[0x36],
                                  "id_offset": r[0x37]})
            p += 0x38
        # required system version lives in the extended header of Application/Patch/AddOn
        self.req_sys = self.req_download_sys
        if self.type in (0x80, 0x81) and len(self.ext_header) >= 0xC:
            self.req_sys = struct.unpack_from("<I", self.ext_header, 8)[0]


def version_str(v):
    return "%d (%d.%d.%d)" % (v, (v >> 26) & 0x3F, (v >> 20) & 0x3F, (v >> 16) & 0xF)


# ----------------------------------------------------------------------------------------- NSP load

class Package:
    def __init__(self, path, keys):
        self.path, self.keys = path, keys
        self.f = open(path, "rb")
        self.pfs = Pfs0(self.f)
        self.tickets = {}   # rights id hex -> (ticket dict, raw)
        self.certs = {}     # stem -> raw
        self.tik_raw = {}
        self.tikdb = {}
        for e in self.pfs.find(".tik"):
            raw = self.pfs.read(e, 0, e[2])
            t = parse_ticket(raw)
            rid = t["rights_id"].hex()
            self.tickets[rid] = t
            self.tik_raw[rid] = (raw, os.path.splitext(e[0])[0])
            if t["key_type"] == 0:
                self.tikdb[rid] = t["keyblock"][:0x10]
        for e in self.pfs.find(".cert"):
            self.certs[os.path.splitext(e[0])[0].lower()] = self.pfs.read(e, 0, e[2])
        self.ncas = {}
        self.cnmt_nca = None
        for e in self.pfs.entries:
            n = e[0].lower()
            if n.endswith(".cnmt.nca"):
                self.cnmt_nca = e
            if n.endswith(".nca"):
                self.ncas[n.split(".")[0]] = e
        self.cnmt = None
        self.cnmt_error = None
        self._load_cnmt()

    def close(self):
        self.f.close()

    def _load_cnmt(self):
        if not self.cnmt_nca:
            self.cnmt_error = "no .cnmt.nca"
            return
        nca = Nca(self.f, self.cnmt_nca, self.keys)
        if not nca.header_ok:
            self.cnmt_error = "cannot decrypt cnmt NCA header (header_key missing or wrong)"
            return
        ka = nca.key_area()
        if ka is None and not nca.has_rights:
            self.cnmt_error = "key area key for cnmt NCA not available"
            return
        keys = nca.ctr_key_candidates(self.tikdb)
        if not keys or not nca.sections:
            self.cnmt_error = "cnmt NCA key not available"
            return
        sec = nca.sections[0]
        if sec.hash_type != 2:
            self.cnmt_error = "unexpected cnmt section hash type"
            return
        lo, ls = struct.unpack_from("<QQ", sec.fh, 0x30 + 0x10)
        for key in keys:
            data = nca.read_section(sec, lo, min(ls, 0x100000), key)
            if data[:4] == b"PFS0":
                p = Pfs0(MemFile(data))
                cn = p.find(".cnmt")
                if not cn:
                    break
                self.cnmt = Cnmt(p.read(cn[0], 0, cn[0][2]))
                return
        self.cnmt_error = "could not decrypt cnmt section"
        self.cnmt_nca_obj = nca


def content_id_of(name):
    return bytes.fromhex(name.split(".")[0])


def sha256_entry(f, entry, progress=None):
    h = hashlib.sha256()
    f.seek(entry[1])
    left = entry[2]
    done = 0
    while left:
        b = f.read(min(BUFSZ, left))
        if not b:
            raise ToolError("short read in package")
        h.update(b)
        left -= len(b)
        done += len(b)
        if progress:
            progress(done)
    return h.digest()


# ----------------------------------------------------------------------------------------- info cmd

def cmd_info(args):
    keys = Keys(args.keys, args.title_keys)
    rc = 0
    for path in args.nsp:
        print("== %s" % os.path.basename(path))
        pk = Package(path, keys)
        try:
            print("size            : %d bytes, %d PFS0 entries" % (os.path.getsize(path), len(pk.pfs.entries)))
            print("header_key      : %s" % ("yes" if keys.get("header_key") else "NO"))
            all_ok = keys.get("header_key") is not None
            for rid, t in pk.tickets.items():
                print("ticket          : rights id %s, %s title key, titlekek_%02x %s" % (
                    rid, "common" if t["key_type"] == 0 else "personalized",
                    max(t["rights_id"][15] - 1, 0), "yes" if keys.has("titlekek_%02x" % max(t["rights_id"][15] - 1, 0)) else "NO"))
            cn = pk.cnmt
            if cn is None:
                print("cnmt            : unavailable (%s)" % pk.cnmt_error)
                all_ok = False
            else:
                print("title id        : %016X" % cn.title_id)
                print("version         : %d (release %d)" % (cn.version, cn.version >> 16))
                print("type            : %s (0x%02X)" % (META_TYPES.get(cn.type, "?"), cn.type))
                print("req. system ver : %s" % version_str(cn.req_sys))
                print("ext header      : %d bytes" % len(cn.ext_header))
            print("contents:")
            entries = []
            if cn is not None:
                for c in cn.contents:
                    nm = c["id"].hex()
                    entries.append((nm, c["size"], c["type"], c["id_offset"], c["hash"]))
            if pk.cnmt_nca:
                cid = pk.cnmt_nca[0].split(".")[0]
                entries.insert(0, (cid, pk.cnmt_nca[2], 0, 0, None))
            for (nm, size, ctype, idoff, expect) in entries:
                e = pk.ncas.get(nm)
                line = "  %s  %12d  %-16s id_off=%d" % (nm, size, CONTENT_TYPES.get(ctype, "?"), idoff)
                if e is None:
                    if ctype == 6:
                        print(line + "  (delta fragment, not shipped in this package)")
                    else:
                        print(line + "  MISSING FROM PACKAGE")
                        all_ok = False
                    continue
                if e[2] != size:
                    line += "  (package size %d differs)" % e[2]
                print(line)
                nca = Nca(pk.f, e, keys)
                if not nca.header_ok:
                    print("      header: cannot decrypt")
                    all_ok = False
                    continue
                print("      NCA %s, type %s, program id %016X, keygen %d, rights id: %s" % (
                    nca.magic.decode(), NCA_CONTENT_TYPES.get(nca.content_type, "?"), nca.program_id,
                    nca.keygen, "yes" if nca.has_rights else "no"))
                ok = nca.keys_needed_present(pk.tikdb)
                all_ok &= ok
                for s in nca.sections:
                    res = ""
                    if ok and s.enc_type in (0, 3):
                        r = None
                        for k in nca.ctr_key_candidates(pk.tikdb):
                            r = nca.check_key(s, k)
                            if r:
                                break
                        res = {True: ", key verified", False: ", KEY NOT VERIFIED", None: ", key unchecked"}[r]
                        if r is False:
                            all_ok = False
                    print("      section %d: %s, hash %s, enc %s, 0x%X-0x%X%s" % (
                        s.index, FS_TYPES.get(s.fs_type, s.fs_type), HASH_TYPES.get(s.hash_type, s.hash_type),
                        ENC_TYPES.get(s.enc_type, s.enc_type), s.start, s.end, res))
                print("      keys for decryption present: %s" % ("yes" if ok else "no"))
            print("all required keys present: %s" % ("yes" if all_ok else "no"))
            if args.verify:
                good = True
                t0 = time.time()
                for (nm, size, ctype, idoff, expect) in entries:
                    e = pk.ncas.get(nm)
                    if e is None:
                        continue
                    last = [0]

                    def prog(done, nm=nm, size=e[2]):
                        if done - last[0] >= GiB:
                            last[0] = done
                            print("  ... %s %d%%" % (nm, done * 100 // size), flush=True)
                    d = sha256_entry(pk.f, e, prog)
                    okh = (expect is None or d == expect) and d[:16] == bytes.fromhex(nm)
                    print("  sha256 %s: %s" % (nm, "OK" if okh else "MISMATCH"), flush=True)
                    good &= okh
                print("verify: %s (%.0fs)" % ("OK" if good else "FAILED", time.time() - t0))
                rc |= 0 if good else 1
        finally:
            pk.close()
    return rc


# ----------------------------------------------------------------------------------- Windows helpers

def set_sparse(f):
    if os.name != "nt":
        return True
    import msvcrt
    from ctypes import wintypes
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.DeviceIoControl.argtypes = [wintypes.HANDLE, wintypes.DWORD, wintypes.LPVOID, wintypes.DWORD,
                                    wintypes.LPVOID, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD), wintypes.LPVOID]
    ret = wintypes.DWORD()
    ok = k32.DeviceIoControl(wintypes.HANDLE(msvcrt.get_osfhandle(f.fileno())), 0x900C4, None, 0, None, 0,
                             ctypes.byref(ret), None)
    return bool(ok)


def set_size(f, size):
    """Extend a (sparse) file without zero-filling: file.truncate() goes through _chsize and allocates."""
    f.seek(size - 1)
    f.write(b"\0")


def allocated_size(path):
    """Bytes actually allocated on disk (NTFS: compressed/sparse aware)."""
    if os.name != "nt":
        return os.stat(path).st_blocks * 512
    from ctypes import wintypes
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.GetCompressedFileSizeW.argtypes = [wintypes.LPCWSTR, ctypes.POINTER(wintypes.DWORD)]
    k32.GetCompressedFileSizeW.restype = wintypes.DWORD
    hi = wintypes.DWORD()
    lo = k32.GetCompressedFileSizeW(path, ctypes.byref(hi))
    return (hi.value << 32) | lo


def is_sparse(path):
    return bool(getattr(os.stat(path), "st_file_attributes", 0) & 0x200)


def free_bytes(path):
    import shutil
    d = os.path.dirname(os.path.abspath(path)) or "."
    return shutil.disk_usage(d).free


# ----------------------------------------------------------------------------------------------- GPT

def crc32(b):
    return zlib.crc32(b) & 0xFFFFFFFF


def put_guid(a, b, c, d):
    return struct.pack("<IHH", a, b, c) + d.to_bytes(8, "big")


class Gpt:
    def __init__(self, f):
        f.seek(SECTOR)
        h = f.read(SECTOR)
        if h[:8] != b"EFI PART":
            raise ToolError("no GPT in image")
        self.hdr = bytearray(h[:92])
        self.disk_guid = h[56:72]
        ent_lba, n, esz = struct.unpack_from("<QII", h, 72)
        self.num, self.esz = n, esz
        f.seek(ent_lba * SECTOR)
        self.raw = bytearray(f.read(n * esz))
        stored = struct.unpack_from("<I", h, 16)[0]
        chk = bytearray(h[:92])
        chk[16:20] = b"\0\0\0\0"
        if crc32(bytes(chk)) != stored:
            raise ToolError("GPT header CRC mismatch")
        if crc32(bytes(self.raw)) != struct.unpack_from("<I", h, 88)[0]:
            raise ToolError("GPT entries CRC mismatch")

    def parts(self):
        out = []
        for i in range(self.num):
            e = self.raw[i * self.esz:(i + 1) * self.esz]
            if not any(e[:16]):
                continue
            first, last = struct.unpack_from("<QQ", e, 32)
            name = bytes(e[56:128]).decode("utf-16-le").split("\0")[0]
            out.append({"index": i, "name": name, "first": first, "last": last,
                        "offset": first * SECTOR, "size": (last - first + 1) * SECTOR})
        return out

    def find(self, name):
        for p in self.parts():
            if p["name"] == name:
                return p
        raise ToolError("partition %s not found" % name)


def write_gpt(f, disk_sectors, raw_entries, num, esz, disk_guid):
    """Write protective MBR, primary and backup GPT with correct CRCs."""
    entry_sectors = (num * esz + SECTOR - 1) // SECTOR
    ecrc = crc32(bytes(raw_entries))
    for backup in (0, 1):
        hdr = bytearray(SECTOR)
        my_lba = disk_sectors - 1 if backup else 1
        alt_lba = 1 if backup else disk_sectors - 1
        ent_lba = disk_sectors - 1 - entry_sectors if backup else 2
        hdr[0:8] = b"EFI PART"
        struct.pack_into("<IIIIQQQQ", hdr, 8, 0x00010000, 92, 0, 0, my_lba, alt_lba, 2 + entry_sectors,
                         disk_sectors - 1 - entry_sectors - 1)
        hdr[56:72] = disk_guid
        struct.pack_into("<QIII", hdr, 72, ent_lba, num, esz, ecrc)
        struct.pack_into("<I", hdr, 16, crc32(bytes(hdr[:92])))
        f.seek(ent_lba * SECTOR)
        f.write(bytes(raw_entries))
        f.seek(my_lba * SECTOR)
        f.write(bytes(hdr))
    mbr = bytearray(SECTOR)
    mbr[446 + 4] = 0xEE
    struct.pack_into("<II", mbr, 446 + 8, 1, min(disk_sectors - 1, 0xFFFFFFFF))
    mbr[510:512] = b"\x55\xAA"
    f.seek(0)
    f.write(bytes(mbr))


def make_gpt_entry(i, name, first, size):
    e = bytearray(128)
    e[0:16] = put_guid(0xEBD0A0A2, 0xB9E5, 0x4433, 0x87C068B6B72699C7)
    e[16:32] = put_guid(0x4F55434E, 0x0000, 0x4E41, 0x4E44000000000000 | i)
    struct.pack_into("<QQ", e, 32, first, first + size // SECTOR - 1)
    nm = name.encode("utf-16-le")
    e[56:56 + len(nm)] = nm
    return e


# ----------------------------------------------------------------------------------------------- FAT32

def sfn_checksum(s):
    c = 0
    for b in s:
        c = (((c & 1) << 7) | (c >> 1)) + b & 0xFF
    return c


_SFN_OK = set(b"ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!#$%&'()-@^_`{}~")


def valid_sfn(name):
    """If name is a valid upper-case 8.3 name return the 11 byte form, else None."""
    if name in (".", ".."):
        return None
    base, dot, ext = name.partition(".")
    if "." in ext or not base or len(base) > 8 or len(ext) > 3:
        return None
    try:
        bb, eb = base.encode("ascii"), ext.encode("ascii")
    except UnicodeEncodeError:
        return None
    if any(c not in _SFN_OK for c in bb + eb):
        return None
    return bb.ljust(8) + eb.ljust(3)


class Fat32:
    def __init__(self, f, base, size, sparse_fresh=False):
        self.f, self.base, self.size = f, base, size
        b = self._rd(0, SECTOR)
        # FatFs (FF_MULTI_PARTITION 0) formats a whole BIS partition as MBR + one FAT32 partition at LBA 63.
        if b[0] not in (0xEB, 0xE9) and b[510:512] == b"\x55\xAA" and b[446 + 4] in (1, 4, 6, 0xB, 0xC, 0xE):
            start, cnt = struct.unpack_from("<II", b, 446 + 8)
            self.base = base + start * SECTOR
            self.size = cnt * SECTOR
            self.part_start = start
            b = self._rd(0, SECTOR)
        else:
            self.part_start = 0
        if b[510:512] != b"\x55\xAA":
            raise ToolError("volume has no FAT boot sector")
        bps, spc, rsv, nfats = struct.unpack_from("<HBHB", b, 11)
        fatsz16 = struct.unpack_from("<H", b, 22)[0]
        total = struct.unpack_from("<I", b, 32)[0]
        self.fatsz, = struct.unpack_from("<I", b, 36)
        self.root, self.fsinfo, self.bkboot = struct.unpack_from("<IHH", b, 44)
        if bps != SECTOR or fatsz16 != 0 or self.fatsz == 0:
            raise ToolError("not a 512 byte-sector FAT32 volume")
        self.spc, self.rsv, self.nfats, self.total = spc, rsv, nfats, total
        self.csize = spc * SECTOR
        self.data_start = rsv + nfats * self.fatsz
        self.nclus = (total - self.data_start) // spc
        if self.nclus < 65525:
            raise ToolError("not FAT32 (too few clusters)")
        self.bpb = bytearray(b)
        raw = self._rd(rsv * SECTOR, self.fatsz * SECTOR)
        self.fat = np.frombuffer(raw, dtype="<u4").copy()
        self.dirty = False
        self.cache = {}

    # -- raw access
    def _rd(self, off, n):
        self.f.seek(self.base + off)
        b = self.f.read(n)
        if len(b) != n:
            b += b"\0" * (n - len(b))
        return b

    def _wr(self, off, data):
        self.f.seek(self.base + off)
        self.f.write(data)

    def coff(self, c):
        return (self.data_start + (c - 2) * self.spc) * SECTOR

    # -- FAT
    def next(self, c):
        return int(self.fat[c]) & FAT_MASK

    def chain(self, c):
        out = []
        n = self.nclus + 2
        while 2 <= c < n:
            out.append(c)
            if len(out) > n:
                raise ToolError("FAT loop")
            c = int(self.fat[c]) & FAT_MASK
        return out

    @staticmethod
    def to_runs(clusters):
        runs = []
        for c in clusters:
            if runs and runs[-1][0] + runs[-1][1] == c:
                runs[-1][1] += 1
            else:
                runs.append([c, 1])
        return runs

    def free_clusters(self):
        return int(np.count_nonzero(self.fat[2:self.nclus + 2] & FAT_MASK == 0))

    def alloc(self, n):
        """Allocate n clusters (contiguous when possible). Returns list of [start, len] runs."""
        if n <= 0:
            return []
        f = self.fat[2:self.nclus + 2]
        if n == 1:
            i = int(np.argmax(f == 0))
            if f[i] != 0:
                raise ToolError("volume full")
            runs = [[i + 2, 1]]
        else:
            idx = np.flatnonzero(f == 0)
            if len(idx) < n:
                raise ToolError("volume full")
            brk = np.flatnonzero(np.diff(idx) != 1) + 1
            starts = np.concatenate(([0], brk))
            lens = np.diff(np.concatenate((starts, [len(idx)])))
            ok = np.flatnonzero(lens >= n)
            if ok.size:
                s = int(starts[ok[0]])
                runs = [[int(idx[s]) + 2, n]]
            else:
                runs = []
                left = n
                for s, ln in zip(starts, lens):
                    take = min(int(ln), left)
                    runs.append([int(idx[int(s)]) + 2, take])
                    left -= take
                    if not left:
                        break
        for i, (s, ln) in enumerate(runs):
            self.fat[s:s + ln - 1] = np.arange(s + 1, s + ln, dtype=np.uint32)
            self.fat[s + ln - 1] = runs[i + 1][0] if i + 1 < len(runs) else FAT_EOC
        self.dirty = True
        return runs

    def free_chain(self, c):
        for x in self.chain(c):
            self.fat[x] = 0
        self.dirty = True

    def flush(self):
        if not self.dirty:
            return
        data = self.fat.astype("<u4").tobytes()
        for i in range(self.nfats):
            self._wr((self.rsv + i * self.fatsz) * SECTOR, data)
        free = self.free_clusters()
        fi = bytearray(self._rd(self.fsinfo * SECTOR, SECTOR))
        if fi[0:4] == b"RRaA":
            struct.pack_into("<II", fi, 488, free, 0xFFFFFFFF)
            self._wr(self.fsinfo * SECTOR, bytes(fi))
            if self.bkboot:
                self._wr((self.bkboot + self.fsinfo) * SECTOR, bytes(fi))
        self.f.flush()
        self.dirty = False

    # -- clusters
    def read_clusters(self, clusters):
        return b"".join(self._rd(self.coff(c), self.csize) for c in clusters)

    def write_cluster_data(self, runs, chunks):
        """Write an iterable of byte chunks over the given runs, sequentially."""
        it = iter(runs)
        cur = next(it, None)
        pos = 0   # byte position within the current run
        for chunk in chunks:
            mv = memoryview(chunk)
            while len(mv):
                if cur is None:
                    raise ToolError("write past allocated clusters")
                cap = cur[1] * self.csize - pos
                n = min(cap, len(mv))
                self._wr(self.coff(cur[0]) + pos, mv[:n])
                pos += n
                mv = mv[n:]
                if pos == cur[1] * self.csize:
                    cur = next(it, None)
                    pos = 0

    def zero_cluster(self, c):
        self._wr(self.coff(c), b"\0" * self.csize)

    # -- directories
    def _dir_load(self, cl):
        clusters = self.chain(cl)
        return clusters, bytearray(self.read_clusters(clusters))

    def _dir_store(self, clusters, data):
        for i, c in enumerate(clusters):
            self._wr(self.coff(c), bytes(data[i * self.csize:(i + 1) * self.csize]))

    @staticmethod
    def _parse_dir(data):
        out = []
        lfn = {}
        lfn_start = None
        lfn_sum = None
        for i in range(len(data) // 32):
            e = data[i * 32:(i + 1) * 32]
            if e[0] == 0:
                break
            if e[0] == 0xE5:
                lfn, lfn_start = {}, None
                continue
            attr = e[11]
            if attr & 0x3F == ATTR_LFN:
                seq = e[0] & 0x3F
                if e[0] & 0x40:
                    lfn, lfn_start, lfn_sum = {}, i, e[13]
                chars = e[1:11] + e[14:26] + e[28:32]
                lfn[seq] = chars
                continue
            if attr & ATTR_VOL:
                lfn, lfn_start = {}, None
                continue
            short = bytes(e[:11])
            name = None
            if lfn and lfn_sum == sfn_checksum(short) and sorted(lfn) == list(range(1, len(lfn) + 1)):
                raw = b"".join(lfn[k] for k in sorted(lfn))
                s = raw.decode("utf-16-le")
                name = s.split("\0")[0].split("\uffff")[0]
            if name is None:
                base = short[:8].decode("cp437").rstrip()
                ext = short[8:].decode("cp437").rstrip()
                if short[0] == 0x05:
                    base = "\xe5" + base[1:]
                nt = e[12]
                if nt & 0x08:
                    base = base.lower()
                if nt & 0x10:
                    ext = ext.lower()
                name = base + ("." + ext if ext else "")
            first = (struct.unpack_from("<H", e, 20)[0] << 16) | struct.unpack_from("<H", e, 26)[0]
            size = struct.unpack_from("<I", e, 28)[0]
            out.append({"name": name, "attr": attr, "first": first, "size": size, "slot": i,
                        "lfn_slot": lfn_start if lfn_start is not None and lfn else i, "raw": bytes(e),
                        "short": short})
            lfn, lfn_start = {}, None
        return out

    def listdir(self, cl):
        _, data = self._dir_load(cl)
        return [e for e in self._parse_dir(data) if e["name"] not in (".", "..")]

    def lookup(self, cl, name):
        for e in self.listdir(cl):
            if e["name"].lower() == name.lower():
                return e
        return None

    def resolve(self, path):
        """Return (cluster, entry) for a path; root is (root, None)."""
        cl, ent = self.root, None
        for comp in [c for c in path.split("/") if c]:
            if ent is not None and not ent["attr"] & ATTR_DIR:
                return None
            e = self.lookup(cl, comp)
            if e is None:
                return None
            cl, ent = e["first"], e
        return cl, ent

    def _make_entries(self, dirdata, name, attr, first, size, template=None):
        sfn = valid_sfn(name.upper())
        existing = {e["short"] for e in self._parse_dir(dirdata)}
        if sfn is None or sfn in existing:
            base, _, ext = name.upper().rpartition(".") if "." in name else (name.upper(), "", "")
            if not base:
                base, ext = name.upper(), ""
            clean = lambda s: "".join(ch for ch in s if ord(ch) < 128 and ord(ch) in _SFN_OK)
            b, x = clean(base) or "FILE", clean(ext)[:3]
            n = 1
            while True:
                tail = ("~%d" % n).encode()
                cand = (b.encode()[:8 - len(tail)] + tail).ljust(8) + x.encode().ljust(3)
                if cand not in existing:
                    sfn = cand
                    break
                n += 1
        need_lfn = (name != sfn[:8].decode().rstrip() + ("." + sfn[8:].decode().rstrip() if sfn[8:].strip() else ""))
        ents = []
        if need_lfn:
            u = name.encode("utf-16-le")
            chars = [u[i:i + 2] for i in range(0, len(u), 2)]
            nch = len(chars)
            chars += [b"\0\0"] if nch % 13 else []
            chars += [b"\xff\xff"] * ((-len(chars)) % 13)
            count = len(chars) // 13
            cs = sfn_checksum(sfn)
            for seq in range(count, 0, -1):
                part = chars[(seq - 1) * 13:seq * 13]
                e = bytearray(32)
                e[0] = seq | (0x40 if seq == count else 0)
                e[1:11] = b"".join(part[0:5])
                e[11] = ATTR_LFN
                e[13] = cs
                e[14:26] = b"".join(part[5:11])
                e[28:32] = b"".join(part[11:13])
                ents.append(bytes(e))
        e = bytearray(template if template else bytes(32))
        e[0:11] = sfn
        e[11] = attr
        e[12] = 0
        if not template:
            struct.pack_into("<BHHHHHH", e, 13, 0, FAT_TIME & 0xFFFF, FAT_TIME >> 16, FAT_TIME >> 16, 0, FAT_TIME & 0xFFFF, FAT_TIME >> 16)
        struct.pack_into("<H", e, 20, first >> 16)
        struct.pack_into("<H", e, 26, first & 0xFFFF)
        struct.pack_into("<I", e, 28, size)
        ents.append(bytes(e))
        return ents

    def add_entry(self, dircl, name, attr, first, size, template=None):
        clusters, data = self._dir_load(dircl)
        ents = self._make_entries(data, name, attr, first, size, template)
        n = len(ents)
        total = len(data) // 32
        end = total
        for i in range(total):
            if data[i * 32] == 0:
                end = i
                break
        pos = None
        run = 0
        for i in range(end):
            if data[i * 32] == 0xE5:
                run += 1
                if run == n:
                    pos = i - n + 1
                    break
            else:
                run = 0
        if pos is None:
            pos = end
        while pos + n > len(data) // 32:
            nc = self.alloc(1)[0][0]
            self.zero_cluster(nc)
            self.fat[clusters[-1]] = nc
            self.fat[nc] = FAT_EOC
            clusters.append(nc)
            data += bytes(self.csize)
        for k, e in enumerate(ents):
            data[(pos + k) * 32:(pos + k + 1) * 32] = e
        self._dir_store(clusters, data)
        self.dirty = True

    def mkdir(self, parent_cl, name, attr=ATTR_DIR, template=None):
        c = self.alloc(1)[0][0]
        self.zero_cluster(c)
        dots = bytearray(64)
        for i, nm in ((0, b".          "), (1, b"..         ")):
            tgt = c if i == 0 else (0 if parent_cl == self.root else parent_cl)
            e = bytearray(32)
            e[0:11] = nm
            e[11] = ATTR_DIR
            struct.pack_into("<BHHHHHH", e, 13, 0, FAT_TIME & 0xFFFF, FAT_TIME >> 16, FAT_TIME >> 16, tgt >> 16,
                             FAT_TIME & 0xFFFF, FAT_TIME >> 16)
            struct.pack_into("<H", e, 26, tgt & 0xFFFF)
            dots[i * 32:(i + 1) * 32] = e
        self._wr(self.coff(c), bytes(dots))
        self.add_entry(parent_cl, name, attr, c, 0, template)
        return c

    def ensure_dir(self, path):
        cl = self.root
        for comp in [c for c in path.split("/") if c]:
            e = self.lookup(cl, comp)
            if e is None:
                cl = self.mkdir(cl, comp)
            elif not e["attr"] & ATTR_DIR:
                raise ToolError("%s is not a directory" % comp)
            else:
                cl = e["first"]
        return cl

    def create_file(self, dircl, name, size, chunks, attr=ATTR_ARC, template=None):
        """Create a file with contiguous (when possible) clusters; data from the chunk iterator."""
        nclu = (size + self.csize - 1) // self.csize
        if size > 0xFFFFFFFF:
            raise ToolError("file too large for FAT32")
        runs = self.alloc(nclu)
        first = runs[0][0] if runs else 0
        if nclu:
            self.write_cluster_data(runs, self._pad(chunks, size, nclu * self.csize))
        self.flush()
        self.add_entry(dircl, name, attr, first, size, template)
        self.flush()
        return first

    @staticmethod
    def _pad(chunks, size, padded):
        got = 0
        for c in chunks:
            got += len(c)
            if got > size:
                raise ToolError("source produced more data than declared")
            yield c
        if got != size:
            raise ToolError("source produced %d bytes, expected %d" % (got, size))
        if padded > size:
            yield b"\0" * (padded - size)

    def delete(self, dircl, entry):
        clusters, data = self._dir_load(dircl)
        for i in range(entry["lfn_slot"], entry["slot"] + 1):
            data[i * 32] = 0xE5
        self._dir_store(clusters, data)
        if entry["attr"] & ATTR_DIR:
            for ch in self.listdir(entry["first"]):
                self.delete(entry["first"], ch)
        if entry["first"]:
            self.free_chain(entry["first"])

    def iter_file(self, entry, bufsz=BUFSZ):
        left = entry["size"]
        if not left:
            return
        nclu = (left + self.csize - 1) // self.csize
        chain = self.chain(entry["first"])
        if len(chain) < nclu:
            raise ToolError("file %s: FAT chain too short" % entry["name"])
        for s, ln in self.to_runs(chain[:nclu]):
            rl = min(ln * self.csize, left)
            off = self.coff(s)
            while rl:
                n = min(bufsz, rl)
                yield self._rd(off, n)
                off += n
                rl -= n
                left -= n

    def concat_parts(self, entry):
        parts = [e for e in self.listdir(entry["first"]) if not e["attr"] & ATTR_DIR]
        return sorted(parts, key=lambda e: e["name"])

    def content_size(self, entry):
        if entry["attr"] & ATTR_DIR and entry["attr"] & ATTR_ARC:
            return sum(p["size"] for p in self.concat_parts(entry))
        return entry["size"]

    def iter_content(self, entry):
        if entry["attr"] & ATTR_DIR and entry["attr"] & ATTR_ARC:
            for p in self.concat_parts(entry):
                yield from self.iter_file(p)
        else:
            yield from self.iter_file(entry)

    # -- creation
    @classmethod
    def mkfs(cls, f, base, size, spc, rsv=32, nfats=1, label=b"NO NAME    ", volid=FAT_TIME,
             part_start=63):
        """Format like FatFs f_mkfs(FM_FAT32) on a bare partition: MBR with one 0x0C entry at LBA 63, FAT32
        volume there (HiddSec 63), 1 FAT, 32 reserved sectors, FSInfo/backup at 1/6/7."""
        disk_sectors = size // SECTOR
        if part_start:
            n_sc = 63
            n_hd = 8
            while n_hd and disk_sectors // n_hd // n_sc > 1024:
                n_hd = (n_hd * 2) & 0xFF
            if n_hd == 0:
                n_hd = 255
            mbr = bytearray(SECTOR)
            vol = disk_sectors - part_start
            pte = bytearray(16)
            pte[4] = 0x0C
            struct.pack_into("<II", pte, 8, part_start, vol)

            def chs(lba):
                cy, hd, sc = lba // n_sc // n_hd, lba // n_sc % n_hd, lba % n_sc + 1
                return bytes([hd, ((cy >> 2) & 0xC0) | sc, cy & 0xFF])
            pte[1:4] = chs(part_start)
            pte[5:8] = chs(part_start + vol - 1)
            mbr[446:462] = pte
            mbr[510:512] = b"\x55\xAA"
            f.seek(base)
            f.write(bytes(mbr))
        base += part_start * SECTOR
        total = disk_sectors - part_start
        fatsz = 1
        for _ in range(8):
            n = (total - rsv - nfats * fatsz) // spc
            fatsz = ((n + 2) * 4 + SECTOR - 1) // SECTOR
        n = (total - rsv - nfats * fatsz) // spc
        if n < 65525:
            raise ToolError("volume too small for FAT32 with this cluster size")
        b = bytearray(SECTOR)
        b[0:3] = b"\xEB\xFE\x90"
        b[3:11] = b"MSDOS5.0"
        struct.pack_into("<HBHBHHBHHHII", b, 11, SECTOR, spc, rsv, nfats, 0, 0, 0xF8, 0, 63, 255, part_start, total)
        struct.pack_into("<IHHIHH", b, 36, fatsz, 0, 0, 2, 1, 6)
        b[64], b[66] = 0x80, 0x29
        struct.pack_into("<I", b, 67, volid)
        b[71:82] = label
        b[82:90] = b"FAT32   "
        b[510:512] = b"\x55\xAA"
        fi = bytearray(SECTOR)
        fi[0:4], fi[484:488] = b"RRaA", b"rrAa"
        struct.pack_into("<II", fi, 488, n - 1, 2)
        fi[508:512] = b"\x00\x00\x55\xAA"

        def wr(off, data):
            f.seek(base + off)
            f.write(data)
        for s, buf in ((0, b), (1, fi), (6, b), (7, fi)):
            wr(s * SECTOR, bytes(buf))
        fat = np.zeros(fatsz * SECTOR // 4, dtype="<u4")
        fat[0], fat[1], fat[2] = 0x0FFFFFF8, FAT_EOC, FAT_EOC
        for i in range(nfats):
            wr((rsv + i * fatsz) * SECTOR, fat.tobytes())
        wr((rsv + nfats * fatsz) * SECTOR, bytes(spc * SECTOR))   # root directory cluster
        f.flush()
        return cls(f, base - part_start * SECTOR, size)


# ----------------------------------------------------------------------------------- image helpers

def open_image(path, write):
    f = open(path, "r+b" if write else "rb", buffering=0)
    return f


def open_user(f):
    gpt = Gpt(f)
    p = gpt.find("USER")
    return gpt, p, Fat32(f, p["offset"], p["size"])


def copy_sparse(src, dst, start, length, progress=None):
    """Copy a byte range from src to dst, skipping all-zero 64 KiB blocks (dst must already read as zero)."""
    blk = 64 * 1024
    zero = bytes(blk)
    src.seek(start)
    pos, left = start, length
    while left:
        buf = src.read(min(BUFSZ, left))
        if not buf:
            break
        mv = memoryview(buf)
        i, n = 0, len(buf)
        run_start = None
        while i < n:
            piece = mv[i:i + blk]
            nz = bytes(piece) != zero[:len(piece)]
            if nz and run_start is None:
                run_start = i
            elif not nz and run_start is not None:
                dst.seek(pos + run_start)
                dst.write(mv[run_start:i])
                run_start = None
            i += blk
        if run_start is not None:
            dst.seek(pos + run_start)
            dst.write(mv[run_start:n])
        pos += n
        left -= n
        if progress:
            progress(pos - start)


def guard_not_live(path):
    base = os.path.basename(path).lower()
    if base == "nand.img":
        raise ToolError("refusing to write nand.img (a VM may be using it); work on a copy")


# --------------------------------------------------------------------------------------------- grow

def grow_image(src, dst, user_bytes, cluster_size=None, log=print):
    guard_not_live(dst)
    if os.path.exists(dst):
        raise ToolError("destination exists; refusing to overwrite: %s" % dst)
    if os.path.abspath(src) == os.path.abspath(dst):
        raise ToolError("source and destination are the same")
    user_bytes = (user_bytes + MiB - 1) // MiB * MiB
    fs_ = open_image(src, False)
    try:
        gpt = Gpt(fs_)
        parts = gpt.parts()
        user = gpt.find("USER")
        if user["first"] != max(p["first"] for p in parts):
            raise ToolError("USER is not the last partition")
        if user_bytes < user["size"]:
            raise ToolError("new USER size is smaller than the current one")
        old = Fat32(fs_, user["offset"], user["size"])
        used = old.nclus - old.free_clusters()
        log("source USER: %d MiB, %d clusters of %d bytes, %d in use" % (user["size"] // MiB, old.nclus, old.csize, used))
        disk_size = user["offset"] + user_bytes + MiB
        spc = old.spc if not cluster_size else cluster_size // SECTOR
        approx = copy_estimate(fs_, user["offset"]) + used * old.csize
        need = approx + (user_bytes // (spc * SECTOR) + 2) * 4 * 2 + 64 * MiB
        free = free_bytes(dst)
        log("destination free: %.1f GiB, needed about %.1f GiB" % (free / GiB, need / GiB))
        if free < need:
            raise ToolError("not enough free space on destination drive")
        out = open(dst, "w+b", buffering=0)
        try:
            if not set_sparse(out):
                log("warning: could not mark destination sparse")
            set_size(out, disk_size)
            log("copying %d MiB of preceding partitions (sparse)" % (user["offset"] // MiB))
            copy_sparse(fs_, out, 0, user["offset"])
            raw = bytearray(gpt.raw)
            e = raw[user["index"] * gpt.esz:(user["index"] + 1) * gpt.esz]
            struct.pack_into("<Q", e, 40, user["first"] + user_bytes // SECTOR - 1)
            raw[user["index"] * gpt.esz:(user["index"] + 1) * gpt.esz] = e
            # wipe stale primary GPT sectors beyond what write_gpt rewrites (none: layout is identical)
            write_gpt(out, disk_size // SECTOR, raw, gpt.num, gpt.esz, gpt.disk_guid)
            new = Fat32.mkfs(out, user["offset"], user_bytes, spc, old.rsv, old.nfats,
                             bytes(old.bpb[71:82]), struct.unpack_from("<I", old.bpb, 67)[0], old.part_start)
            copy_tree(old, old.root, new, new.root)
            new.flush()
            log("new USER: %d MiB, %d clusters, %d free" % (user_bytes // MiB, new.nclus, new.free_clusters()))
        finally:
            out.close()
    finally:
        fs_.close()
    return dst


def copy_estimate(f, upto):
    return 64 * MiB


def copy_tree(sfs, scl, dfs, dcl):
    for e in sfs.listdir(scl):
        tmpl = e["raw"]
        if e["attr"] & ATTR_DIR:
            nc = dfs.mkdir(dcl, e["name"], e["attr"], tmpl)
            copy_tree(sfs, e["first"], dfs, nc)
        else:
            dfs.create_file(dcl, e["name"], e["size"], sfs.iter_file(e), e["attr"], tmpl)


# ------------------------------------------------------------------------------------------ install

STAGING_DIR = "/Contents/pending/nca"


def registered_path(cid):
    h = hashlib.sha256(cid).digest()[0]
    return "/Contents/registered/%08X" % h, cid.hex() + ".nca"


def content_path(cid):
    # ns deletes registered contents without content meta at boot, so the guest installer moves them there.
    return STAGING_DIR, cid.hex() + ".nca"


def plan_package(pk):
    """Return list of (content_id bytes, entry, size, type) for everything to install, plus cnmt info."""
    if pk.cnmt is None:
        raise ToolError("%s: cannot read cnmt (%s)" % (os.path.basename(pk.path), pk.cnmt_error))
    items = []
    cid = bytes.fromhex(pk.cnmt_nca[0].split(".")[0])
    items.append((cid, pk.cnmt_nca, pk.cnmt_nca[2], 0, 0))
    for c in pk.cnmt.contents:
        e = pk.ncas.get(c["id"].hex())
        if e is None and c["type"] == 6:
            continue    # delta fragments are not shipped in update packages and are not installed
        if e is None:
            raise ToolError("content %s listed in cnmt but missing from the package" % c["id"].hex())
        items.append((c["id"], e, e[2], c["type"], c["id_offset"]))
    return items


def display_name(path):
    """A name for people, from the file's: "Game (EU) [0100...][v0].nsp" is "Game"."""
    stem = os.path.splitext(os.path.basename(path))[0]
    name = re.sub(r"\[[^\]]*\]|\([^)]*\)", " ", stem)
    return re.sub(r"[\s\"\\]+", " ", name).strip() or stem.replace('"', "").replace("\\", "")


def manifest_for(pk, items):
    cn = pk.cnmt
    rid = None
    for tk in pk.tickets:
        rid = tk
        break
    meta_cid = items[0][0].hex()
    m = {
        "title_id": "%016x" % cn.title_id,
        "name": display_name(pk.path),
        "version": cn.version,
        "meta_type": cn.type,
        "meta_type_name": META_TYPES.get(cn.type, "Unknown"),
        "install_type": 0,
        "attributes": cn.attributes,
        "content_meta_key": {"id": "%016x" % cn.title_id, "version": cn.version, "type": cn.type, "install_type": 0},
        "required_download_system_version": cn.req_download_sys,
        "required_system_version": cn.req_sys,
        "extended_header_hex": cn.ext_header.hex(),
        "rights_id": rid,
        "meta_content_id": meta_cid,
        "content_infos": [{"id": cid.hex(), "size": size, "type": ctype, "type_name": CONTENT_TYPES.get(ctype, "?"),
                           "id_offset": idoff} for (cid, e, size, ctype, idoff) in items],
        "storage": "BuiltInUser",
        "omitted_delta_fragments": [c["id"].hex() for c in pk.cnmt.contents if c["type"] == 6 and c["id"].hex() not in pk.ncas],
        "content_meta_b64": base64.b64encode(cn.blob).decode(),
    }
    return m


def install_packages(img, nsps, keys, force=False, log=print, allow_live=False):
    if not allow_live:
        guard_not_live(img)
    pkgs = [Package(p, keys) for p in nsps]
    try:
        plans = [(pk, plan_package(pk)) for pk in pkgs]
        f = open_image(img, True)
        try:
            gpt, part, fat = open_user(f)
            need = 0
            seen = set()
            for pk, items in plans:
                for cid, e, size, _, _ in items:
                    if cid in seen:
                        continue
                    seen.add(cid)
                    clu = (size + fat.csize - 1) // fat.csize
                    need += clu * fat.csize
                    if size > SPLIT_SIZE:
                        need += fat.csize * (1 + size // SPLIT_SIZE)
                need += 4 * fat.csize + sum(t["size"] for t in pk.tickets.values()) + sum(len(c) for c in pk.certs.values())
            free = fat.free_clusters() * fat.csize
            log("USER free: %.2f GiB; needed: %.2f GiB" % (free / GiB, need / GiB))
            if need + 16 * fat.csize > free:
                raise NoSpaceError(need + 16 * fat.csize - free)
            reg_cache = {}
            for pk, items in plans:
                cn = pk.cnmt
                log("installing %016x v%d (%s) from %s" % (cn.title_id, cn.version, META_TYPES.get(cn.type, "?"),
                                                        os.path.basename(pk.path)))
                for cid, e, size, ctype, idoff in items:
                    dpath, fname = content_path(cid)
                    dcl = reg_cache.get(dpath)
                    if dcl is None:
                        dcl = reg_cache[dpath] = fat.ensure_dir(dpath)
                    old = fat.lookup(dcl, fname)
                    if old is None and not force:
                        reg, _ = registered_path(cid)
                        found = fat.resolve(reg + "/" + fname)
                        if found is not None and fat.content_size(found[1]) == size:
                            log("  %s already registered, skipping (use --force to replace)" % fname)
                            continue
                    if old is not None:
                        if fat.content_size(old) == size and not force:
                            log("  %s already present, skipping (use --force to replace)" % fname)
                            continue
                        fat.delete(dcl, old)
                        fat.flush()
                    install_one(fat, dcl, fname, pk.f, e, cid, log)
                # tickets / certs / manifest
                pend = fat.ensure_dir("/Contents/pending")
                for rid, (raw, stem) in pk.tik_raw.items():
                    put_small(fat, pend, rid + ".tik", raw, force)
                    cert = pk.certs.get(stem.lower())
                    if cert is None and len(pk.certs) == 1:
                        cert = next(iter(pk.certs.values()))
                    if cert is not None:
                        put_small(fat, pend, rid + ".cert", cert, force)
                m = manifest_for(pk, items)
                put_small(fat, pend, "%016x_%d.json" % (cn.title_id, cn.version),
                          (json.dumps(m, indent=2) + "\n").encode(), True)
            fat.flush()
            log("done; USER free: %.2f GiB" % (fat.free_clusters() * fat.csize / GiB))
        finally:
            f.close()
    finally:
        for pk in pkgs:
            pk.close()


def put_small(fat, dircl, name, data, force):
    old = fat.lookup(dircl, name)
    if old is not None:
        if not force:
            return
        fat.delete(dircl, old)
    fat.create_file(dircl, name, len(data), iter([data]) if data else iter(()))


def install_one(fat, dcl, fname, srcf, entry, cid, log):
    size = entry[2]
    h = hashlib.sha256()
    expected = cid
    last = [time.time()]

    def source(off, n):
        srcf.seek(entry[1] + off)
        left = n
        done_ = 0
        while left:
            b = srcf.read(min(BUFSZ, left))
            if not b:
                raise ToolError("short read from package")
            h.update(b)
            left -= len(b)
            done_ += len(b)
            if time.time() - last[0] > PROGRESS_SECONDS:
                last[0] = time.time()
                log("    %s %d%%" % (fname, (off + done_) * 100 // size))
            yield b
    if size <= SPLIT_SIZE:
        fat.create_file(dcl, fname, size, source(0, size))
        sub = None
    else:
        nparts = (size + SPLIT_SIZE - 1) // SPLIT_SIZE
        ddir = fat.mkdir(dcl, fname, ATTR_DIR | ATTR_ARC)
        fat.flush()
        for i in range(nparts):
            off = i * SPLIT_SIZE
            n = min(SPLIT_SIZE, size - off)
            fat.create_file(ddir, "%02d" % i, n, source(off, n))
    if h.digest()[:16] != expected:
        raise ToolError("SHA-256 of %s does not match its content id; image left with a bad file, delete it" % fname)
    log("  %s: %d bytes%s" % (fname, size, " (split into %d parts)" % nparts if size > SPLIT_SIZE else ""))


# ----------------------------------------------------------------------------------- manage titles

PENDING_DIR = "/Contents/pending"
DONE_DIR = "/Contents/pending/done"
MAX_PENDING = 16    # boot_install_titles.cpp takes this many manifests
GROW_STEP = 8 * GiB


def application_id(title_id, meta_type):
    return {0x81: (title_id - 0x800) & ~0xFFF, 0x82: (title_id - 0x1000) & ~0xFFF}.get(meta_type, title_id)


def read_manifests(fat, path):
    """The manifests in a directory: (directory cluster, entry, manifest)."""
    d = fat.resolve(path)
    out = []
    for e in fat.listdir(d[0]) if d else ():
        if e["name"].endswith(".json") and not e["attr"] & ATTR_DIR:
            try:
                m = json.loads(b"".join(fat.iter_file(e))[:e["size"]])
                m["application_id"] = application_id(int(m["title_id"], 16), m["meta_type"])
                out.append((d[0], e, m))
            except (ValueError, KeyError):
                pass
    return out


def is_registered(fat, m):
    path, name = registered_path(bytes.fromhex(m["meta_content_id"]))
    return fat.resolve(path + "/" + name) is not None


def installed_titles(fat):
    """Those the console has taken over, unless it deleted them since."""
    return [t for t in read_manifests(fat, DONE_DIR) if is_registered(fat, t[2])]


def removal_name(app):
    return "%016x.remove" % app


def removals(fat):
    """Applications to be removed at the next boot."""
    d = fat.resolve(PENDING_DIR)
    there = {m["application_id"] for _, _, m in installed_titles(fat)}
    return there & {int(e["name"][:16], 16) for e in (fat.listdir(d[0]) if d else ())
            if re.fullmatch(r"[0-9a-fA-F]{16}\.remove", e["name"])}


def remove_file(fat, path, name):
    d = fat.resolve(path)
    e = fat.lookup(d[0], name) if d else None
    if e is not None:
        fat.delete(d[0], e)
        fat.flush()
    return e is not None


def drop_unused_staging(fat):
    """Delete staged contents no manifest asks for, such as those of an install that was cut off."""
    d = fat.resolve(STAGING_DIR)
    used = {c["id"] for _, _, m in read_manifests(fat, PENDING_DIR) for c in m["content_infos"]}
    for e in fat.listdir(d[0]) if d else ():
        if e["name"].split(".")[0].lower() not in used:
            fat.delete(d[0], e)
            fat.flush()


def pending_titles(fat):
    return read_manifests(fat, PENDING_DIR)


def add_packages(img, nsps, keys, log=print):
    new = []
    for p in nsps:
        pk = Package(p, keys)
        try:
            plan_package(pk)
            if pk.cnmt.type not in (0x80, 0x81, 0x82):
                raise ToolError("%s is not a game, an update or additional content" % os.path.basename(p))
            new.append((application_id(pk.cnmt.title_id, pk.cnmt.type), "%016x_%d.json" % (pk.cnmt.title_id, pk.cnmt.version)))
        finally:
            pk.close()
    with open_image(img, True) as f:
        fat = open_user(f)[2]
        drop_unused_staging(fat)
        waiting = {e["name"].lower() for _, e, _ in pending_titles(fat)} | {n for _, n in new}
        if len(waiting) > MAX_PENDING:
            raise ToolError("the console installs at most %d files in one boot; boot it before adding more" % MAX_PENDING)
        if {a for a, _ in new} & removals(fat):
            raise ToolError("a title you are adding is to be removed at the next boot; choose Keep for it, or boot the console first")
        for app, _ in new:      # of a title that is gone already
            remove_file(fat, PENDING_DIR, removal_name(app))
    try:
        install_packages(img, nsps, keys, log=log, allow_live=True)
    except NoSpaceError as e:
        with open_image(img, False) as f:
            size = open_user(f)[1]["size"]
        size = (size + e.missing + 64 * MiB + GROW_STEP - 1) // GROW_STEP * GROW_STEP
        bigger = img + ".grown"
        if os.path.exists(bigger):
            os.remove(bigger)   # left by one that was cut off
        log("Making the storage bigger (%d GiB for users)" % (size // GiB))
        try:
            grow_image(img, bigger, size, log=lambda *a: None)
            with open_image(img, False) as a, open_image(bigger, False) as b:
                if tree_of(open_user(a)[2]) != tree_of(open_user(b)[2]):
                    raise ToolError("the bigger storage does not match the old one, which is unchanged")
        except BaseException:
            if os.path.exists(bigger):
                os.remove(bigger)
            raise
        os.replace(bigger, img)
        install_packages(img, nsps, keys, log=log, allow_live=True)


def tree_of(fat, cl=None):
    out = []
    for e in fat.listdir(fat.root if cl is None else cl):
        out.append((e["name"], e["attr"], e["size"], tree_of(fat, e["first"]) if e["attr"] & ATTR_DIR else None))
    return out


def remove_application(img, app, log=print):
    with open_image(img, True) as f:
        fat = open_user(f)[2]
        found = False
        for dcl, e, m in pending_titles(fat):
            if m["application_id"] != app:
                continue
            found = True
            fat.delete(dcl, e)
            fat.flush()
            if m.get("rights_id") and not any(o.get("rights_id") == m["rights_id"] for _, _, o in pending_titles(fat)):
                remove_file(fat, PENDING_DIR, m["rights_id"] + ".tik")
                remove_file(fat, PENDING_DIR, m["rights_id"] + ".cert")
        drop_unused_staging(fat)
        if any(m["application_id"] == app for _, _, m in installed_titles(fat)):
            found = True
            put_small(fat, fat.ensure_dir(PENDING_DIR), removal_name(app), b"remove\n", True)
            fat.flush()
        if not found:
            raise ToolError("%016x is not on this storage" % app)


def print_titles(img):
    """Lines "title <TAB> application id <TAB> title id <TAB> type <TAB> version <TAB> state <TAB> name"."""
    with open_image(img, False) as f:
        fat = open_user(f)[2]
        gone = removals(fat)
        rows = {}
        for state, titles in (("installed", installed_titles(fat)), ("waiting", pending_titles(fat))):
            for _, _, m in titles:
                shown = "removing" if state == "installed" and m["application_id"] in gone else state
                rows[(m["application_id"], m["meta_type"], int(m["title_id"], 16), m["version"])] = (
                    m.get("meta_type_name", ""), shown, m.get("name", ""))
        for (app, _, tid, version), (kind, state, name) in sorted(rows.items()):
            print("title\t%016x\t%016x\t%s\t%d\t%s\t%s" % (app, tid, kind, version, state, name))


# ------------------------------------------------------------------------------------------- list

def cmd_list(args):
    f = open_image(args.img, False)
    try:
        gpt = Gpt(f)
        print("partitions:")
        for p in gpt.parts():
            print("  %-24s LBA %10d  %8d MiB" % (p["name"], p["first"], p["size"] // MiB))
        gpt_, part, fat = open_user(f)
        print("USER: %d clusters of %d bytes, %.2f GiB free of %.2f GiB, %d FAT(s)" % (
            fat.nclus, fat.csize, fat.free_clusters() * fat.csize / GiB, fat.nclus * fat.csize / GiB, fat.nfats))
        bad = [0]

        def walk(cl, path, depth):
            for e in sorted(fat.listdir(cl), key=lambda x: x["name"]):
                p = path + "/" + e["name"]
                if e["attr"] & ATTR_DIR and e["attr"] & ATTR_ARC:
                    parts = fat.concat_parts(e)
                    tot = sum(x["size"] for x in parts)
                    line = "%s%s  [concatenation file, %d parts] %d bytes" % ("  " * depth, e["name"], len(parts), tot)
                    print(line + verify_note(e, p))
                elif e["attr"] & ATTR_DIR:
                    print("%s%s/" % ("  " * depth, e["name"]))
                    if args.depth is None or depth < args.depth:
                        walk(e["first"], p, depth + 1)
                else:
                    print("%s%s  %d bytes%s" % ("  " * depth, e["name"], e["size"], verify_note(e, p)))

        def verify_note(e, p):
            if not args.verify or not p.endswith(".nca") or not ("/registered/" in p or "/pending/nca/" in p):
                return ""
            h = hashlib.sha256()
            for c in fat.iter_content(e):
                h.update(c)
            ok = h.digest()[:16].hex() == e["name"].split(".")[0]
            bad[0] += 0 if ok else 1
            return "  sha256: " + ("OK (matches content id)" if ok else "MISMATCH")
        r = fat.resolve("/Contents")
        if r is None:
            print("USER:/Contents does not exist")
        else:
            print("USER:/Contents")
            walk(r[0], "/Contents", 1)
        return 1 if bad[0] else 0
    finally:
        f.close()


# --------------------------------------------------------------------------------------------- CLI

def cmd_grow(args):
    size = args.user_mib * MiB if args.user_mib else int(args.user_gib * GiB)
    grow_image(args.src, args.dst, size, args.cluster_size)
    print("wrote %s (sparse=%s, %.1f MiB allocated of %.1f GiB)" % (
        args.dst, is_sparse(args.dst), allocated_size(args.dst) / MiB, os.path.getsize(args.dst) / GiB))
    return 0


def cmd_install(args):
    keys = Keys(args.keys, args.title_keys)
    install_packages(args.img, args.nsp, keys, args.force)
    return 0


def cmd_titles(args):
    print_titles(args.img)
    return 0


def cmd_add(args):
    global PROGRESS_SECONDS
    PROGRESS_SECONDS = 1
    with open(args.list, encoding="utf-8-sig") as f:
        nsps = [line.strip() for line in f if line.strip()]
    # The title keys are only needed for packages without a ticket.
    keys = Keys(args.keys, args.title_keys if os.path.exists(args.title_keys) else None)
    add_packages(args.img, nsps, keys, log=lambda *a: print(*a, flush=True))
    return 0


def cmd_remove(args):
    remove_application(args.img, int(args.application, 16))
    return 0


def cmd_keep(args):
    with open_image(args.img, True) as f:
        remove_file(open_user(f)[2], PENDING_DIR, removal_name(int(args.application, 16)))
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    def keyopts(p):
        p.add_argument("--keys", default="prod.keys", help="path to prod.keys (default ./prod.keys)")
        p.add_argument("--title-keys", default="title.keys", help="path to title.keys (default ./title.keys)")
    p = sub.add_parser("info")
    p.add_argument("nsp", nargs="+")
    p.add_argument("--verify", action="store_true", help="stream SHA-256 of every NCA and compare with the cnmt")
    keyopts(p)
    p.set_defaults(fn=cmd_info)
    p = sub.add_parser("grow")
    p.add_argument("src")
    p.add_argument("dst")
    g = p.add_mutually_exclusive_group(required=True)
    g.add_argument("--user-gib", type=float)
    g.add_argument("--user-mib", type=int, help=argparse.SUPPRESS)
    p.add_argument("--cluster-size", type=int, default=None, help="bytes per cluster (default: as source)")
    p.set_defaults(fn=cmd_grow)
    p = sub.add_parser("install")
    p.add_argument("img")
    p.add_argument("nsp", nargs="+")
    p.add_argument("--force", action="store_true", help="replace contents that are already present")
    keyopts(p)
    p.set_defaults(fn=cmd_install)
    p = sub.add_parser("list")
    p.add_argument("img")
    p.add_argument("--verify", action="store_true", help="hash every registered NCA back out of the image")
    p.add_argument("--depth", type=int, default=None)
    p.set_defaults(fn=cmd_list)
    p = sub.add_parser("titles")
    p.add_argument("img")
    p.set_defaults(fn=cmd_titles)
    p = sub.add_parser("add")
    p.add_argument("img")
    p.add_argument("--from", dest="list", required=True, help="text file with the path of one NSP per line")
    keyopts(p)
    p.set_defaults(fn=cmd_add)
    for name, fn in (("remove", cmd_remove), ("keep", cmd_keep)):
        p = sub.add_parser(name)
        p.add_argument("img")
        p.add_argument("application")
        p.set_defaults(fn=fn)
    args = ap.parse_args(argv)
    try:
        return args.fn(args)
    except ToolError as e:
        print("error: %s" % e, file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
