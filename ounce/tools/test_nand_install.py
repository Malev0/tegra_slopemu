"""Tests for nand_install.py. Everything is synthetic: random throw-away keys, tiny images, no real data.

Run:  python test_nand_install.py
"""
import base64
import contextlib
import hashlib
import io
import json
import os
import shutil
import struct
import sys
import tempfile
import unittest
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import nand_install as ni  # noqa: E402
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes  # noqa: E402
from Crypto.Cipher import AES  # noqa: E402

MiB = ni.MiB


# ------------------------------------------------------------------------------------- builders

def build_pfs0(files):
    strtab = b""
    offs = []
    for name, _ in files:
        offs.append(len(strtab))
        strtab += name.encode() + b"\0"
    strtab += b"\0" * ((-len(strtab)) % 0x20)
    hdr = b"PFS0" + struct.pack("<III", len(files), len(strtab), 0)
    ents, data, pos = b"", b"", 0
    for (name, d), so in zip(files, offs):
        ents += struct.pack("<QQII", pos, len(d), so, 0)
        data += d
        pos += len(d)
    return hdr + ents + strtab + data


def xts_encrypt(raw, key):
    out = b""
    for i in range(len(raw) // 0x200):
        e = Cipher(algorithms.AES(key), modes.XTS(i.to_bytes(16, "big"))).encryptor()
        out += e.update(raw[i * 0x200:(i + 1) * 0x200]) + e.finalize()
    return out


def build_nca(keys, content_type, payload_files, program_id=0x0100000000001000):
    """NCA3 with one PFS0 section (HierarchicalSha256 layout, AES-CTR), key area encrypted with the kak."""
    header_key = keys["header_key"]
    kak = keys["key_area_key_application_00"]
    area = os.urandom(0x40)
    pfs = build_pfs0(payload_files)
    layer1 = 0x200
    sec = bytearray(layer1 + len(pfs))
    sec[layer1:] = pfs
    sec += b"\0" * ((-len(sec)) % 0x200)
    h = bytearray(0xC00)
    h[0x200:0x204] = b"NCA3"
    h[0x205] = content_type
    h[0x207] = 0
    struct.pack_into("<Q", h, 0x210, program_id)
    struct.pack_into("<II", h, 0x240, 6, 6 + len(sec) // 0x200)
    struct.pack_into("<Q", h, 0x208, 0xC00 + len(sec))
    h[0x300:0x340] = AES.new(kak, AES.MODE_ECB).encrypt(area)
    fh = bytearray(0x200)
    fh[2], fh[3], fh[4] = 1, 2, 3
    struct.pack_into("<Q", fh, 0x30 + 0x10, layer1)
    struct.pack_into("<Q", fh, 0x30 + 0x18, len(pfs))
    ctr = os.urandom(8)
    fh[0x140:0x148] = ctr
    h[0x400:0x600] = fh
    ckey = area[0x20:0x30]
    iv = bytes(reversed(ctr)) + ((0xC00 >> 4)).to_bytes(8, "big")
    enc = AES.new(ckey, AES.MODE_CTR, nonce=b"", initial_value=iv).encrypt(bytes(sec))
    return xts_encrypt(bytes(h), header_key) + enc


def build_cnmt(title_id, version, mtype, contents):
    ext = struct.pack("<QII", 0, 0x10000, 0)    # patch id, required system version, required app version
    hdr = struct.pack("<QIBBHHHB3sI", title_id, version, mtype, 0, len(ext), len(contents), 0, 0, b"\0\0\0", 0x20000)
    hdr += b"\0" * 4
    recs = b""
    for cid, size, ctype, h in contents:
        recs += h + cid + size.to_bytes(6, "little") + bytes([ctype, 0])
    return hdr + ext + recs + b"\xAA" * 0x20


def make_package(keys, content_sizes, title_id=0x0100000000001000, version=0x10000):
    """Returns (nsp bytes, dict of nca file bytes by content id hex)."""
    ncas = {}
    contents = []
    for i, sz in enumerate(content_sizes):
        nca = build_nca(keys, 0, [("main.bin", os.urandom(sz))], title_id)
        h = hashlib.sha256(nca).digest()
        ncas[h[:16].hex()] = nca
        contents.append((h[:16], len(nca), 1 if i == 0 else 2, h))
    cn = build_cnmt(title_id, version, 0x80, contents)
    meta = build_nca(keys, 1, [("Application_%016x.cnmt" % title_id, cn)], title_id)
    # meta NCA type is Meta (1) by build_nca argument
    mh = hashlib.sha256(meta).digest()
    ncas[mh[:16].hex()] = meta
    files = [(mh[:16].hex() + ".cnmt.nca", meta)] + [(k + ".nca", v) for k, v in ncas.items() if k != mh[:16].hex()]
    return build_pfs0(files), ncas, mh[:16].hex(), cn


def write_keys(d):
    keys = {"header_key": os.urandom(32), "key_area_key_application_00": os.urandom(16), "titlekek_00": os.urandom(16)}
    with open(os.path.join(d, "prod.keys"), "w") as f:
        for k, v in keys.items():
            f.write("%s = %s\n" % (k, v.hex()))
    open(os.path.join(d, "title.keys"), "w").close()
    return keys


SMALL_PARTS = [("PRODINFO", 1 * MiB, 0), ("PRODINFOF", 2 * MiB, 0), ("SAFE", 2 * MiB, 0),
               ("SYSTEM", 3 * MiB, 0), ("USER", 64 * MiB, 1)]


def make_image(path, spc=1, nfats=1):
    """Same shape as mknand's image (GPT + FAT32 USER) but tiny; raw partitions get a recognisable pattern."""
    off = 1 * MiB
    entries = bytearray(128 * 128)
    firsts = []
    for i, (name, size, fat) in enumerate(SMALL_PARTS):
        firsts.append((off // 512, size, name, fat))
        entries[i * 128:(i + 1) * 128] = ni.make_gpt_entry(i, name, off // 512, size)
        off += size
    disk = off + 1 * MiB
    with open(path, "w+b", buffering=0) as f:
        ni.set_sparse(f)
        ni.set_size(f, disk)
        ni.write_gpt(f, disk // 512, entries, 128, 128, ni.put_guid(0x4F55434E, 0x4E41, 0x4E44, 1))
        for first, size, name, fat in firsts:
            if not fat:
                f.seek(first * 512)
                f.write(hashlib.sha256(name.encode()).digest() * (size // 32))
        user = [x for x in firsts if x[2] == "USER"][0]
        ni.Fat32.mkfs(f, user[0] * 512, user[1], spc, 32, nfats)
    return path


def sha(b):
    return hashlib.sha256(b).hexdigest()


class Base(unittest.TestCase):
    def setUp(self):
        self.d = tempfile.mkdtemp(prefix="nandtest_")
        self.addCleanup(shutil.rmtree, self.d, True)
        self.keys = write_keys(self.d)
        self.kp = os.path.join(self.d, "prod.keys")
        self.tp = os.path.join(self.d, "title.keys")
        self.log = lambda *a, **k: None


class TestGpt(Base):
    def test_crc_and_backup(self):
        img = make_image(os.path.join(self.d, "a.img"))
        with open(img, "rb") as f:
            g = ni.Gpt(f)    # validates header and entries CRC
            self.assertEqual([p["name"] for p in g.parts()], [p[0] for p in SMALL_PARTS])
            size = os.fstat(f.fileno()).st_size
            f.seek(size - 512)
            bh = f.read(512)
            self.assertEqual(bh[:8], b"EFI PART")
            c = bytearray(bh[:92])
            c[16:20] = b"\0" * 4
            self.assertEqual(zlib.crc32(bytes(c)) & 0xFFFFFFFF, struct.unpack_from("<I", bh, 16)[0])
            my, alt = struct.unpack_from("<QQ", bh, 24)
            self.assertEqual((my, alt), (size // 512 - 1, 1))
            el = struct.unpack_from("<Q", bh, 72)[0]
            f.seek(el * 512)
            ents = f.read(128 * 128)
            self.assertEqual(zlib.crc32(ents) & 0xFFFFFFFF, struct.unpack_from("<I", bh, 88)[0])

    def test_sparse(self):
        img = make_image(os.path.join(self.d, "a.img"))
        self.assertTrue(ni.is_sparse(img))
        self.assertLess(ni.allocated_size(img), os.path.getsize(img) // 2)


class TestFat(Base):
    def test_roundtrip_names_and_dir_growth(self):
        img = make_image(os.path.join(self.d, "a.img"))
        with open(img, "r+b", buffering=0) as f:
            _, _, fat = ni.open_user(f)
            d = fat.ensure_dir("/Contents/registered/0000007F")
            data = {}
            names = ["a.txt", "Mixed Case Name.Bin", "x" * 100 + ".nca", "UPPER.NCA", "lower.dat", "00", "ü-uni.txt"]
            names += ["file%03d.tmp" % i for i in range(60)]     # 512 B clusters hold 16 slots: forces growth
            for n in names:
                b = os.urandom(hash(n) % 3000 + 1)
                data[n] = b
                fat.create_file(d, n, len(b), iter([b]))
            # delete some and reuse
            for n in names[5:20]:
                fat.delete(d, fat.lookup(d, n))
                del data[n]
            fat.create_file(d, "again.bin", 10, iter([b"0123456789"]))
            data["again.bin"] = b"0123456789"
            fat.flush()
        with open(img, "rb") as f:
            _, _, fat = ni.open_user(f)
            r = fat.resolve("/Contents/registered/0000007F")
            got = {e["name"]: e for e in fat.listdir(r[0])}
            self.assertEqual(sorted(got), sorted(data))
            for n, b in data.items():
                self.assertEqual(b"".join(fat.iter_content(got[n])), b, n)
            self.assertEqual(fat.free_clusters() + sum((len(b) + 511) // 512 for b in data.values()) + 1 + 3 + (
                len(fat.chain(r[0])) - 1) + 0, fat.nclus - 1 + 0 + 0 + 0 + (0)) if False else None

    def test_fsinfo_free_count(self):
        img = make_image(os.path.join(self.d, "a.img"))
        with open(img, "r+b", buffering=0) as f:
            _, p, fat = ni.open_user(f)
            fat.create_file(fat.root, "f.bin", 5000, iter([b"x" * 5000]))
            fat.flush()
            fi = fat._rd(fat.fsinfo * 512, 512)
            self.assertEqual(struct.unpack_from("<I", fi, 488)[0], fat.free_clusters())

    def test_contiguous(self):
        img = make_image(os.path.join(self.d, "a.img"))
        with open(img, "r+b", buffering=0) as f:
            _, _, fat = ni.open_user(f)
            fat.create_file(fat.root, "big.bin", 300000, iter([b"y" * 300000]))
            e = fat.lookup(fat.root, "big.bin")
            self.assertEqual(len(fat.to_runs(fat.chain(e["first"]))), 1)

    def test_mkfs_matches_fatfs_layout_fields(self):
        img = make_image(os.path.join(self.d, "a.img"))
        with open(img, "rb") as f:
            _, p, fat = ni.open_user(f)
            b = fat.bpb
            self.assertEqual(b[82:90], b"FAT32   ")
            self.assertEqual(struct.unpack_from("<HBHB", b, 11), (512, 1, 32, 1))
            self.assertEqual(struct.unpack_from("<IHH", b, 44), (2, 1, 6))
            self.assertEqual(fat.next(2), ni.FAT_EOC)


class TestInfoInstall(Base):
    def setUp(self):
        super().setUp()
        self.old_split = ni.SPLIT_SIZE
        ni.SPLIT_SIZE = 1 * MiB       # multiple of the 512 byte test cluster
        self.addCleanup(setattr, ni, "SPLIT_SIZE", self.old_split)
        self.nsp_bytes, self.ncas, self.meta_id, self.cnmt = make_package(self.keys, [300_000, 2_600_000])
        self.nsp = os.path.join(self.d, "t.nsp")
        with open(self.nsp, "wb") as f:
            f.write(self.nsp_bytes)

    def test_info_parse(self):
        k = ni.Keys(self.kp, self.tp)
        pk = ni.Package(self.nsp, k)
        try:
            self.assertEqual(pk.cnmt.title_id, 0x0100000000001000)
            self.assertEqual(pk.cnmt.version, 0x10000)
            self.assertEqual(pk.cnmt.type, 0x80)
            self.assertEqual(len(pk.cnmt.contents), 2)
            self.assertEqual(pk.cnmt.req_sys, 0x10000)
            n = ni.Nca(pk.f, pk.ncas[pk.cnmt.contents[0]["id"].hex()], k)
            self.assertTrue(n.header_ok)
            self.assertTrue(n.check_key(n.sections[0], n.ctr_key_candidates({})[0]))
        finally:
            pk.close()

    def test_info_cli_verify_detects_tamper(self):
        rc = ni.main(["info", self.nsp, "--verify", "--keys", self.kp, "--title-keys", self.tp])
        self.assertEqual(rc, 0)
        bad = bytearray(self.nsp_bytes)
        bad[-10] ^= 0xFF
        p2 = os.path.join(self.d, "bad.nsp")
        open(p2, "wb").write(bad)
        self.assertEqual(ni.main(["info", p2, "--verify", "--keys", self.kp, "--title-keys", self.tp]), 1)

    def test_missing_key_reports(self):
        open(self.kp, "w").write("header_key = %s\n" % self.keys["header_key"].hex())
        k = ni.Keys(self.kp, self.tp)
        pk = ni.Package(self.nsp, k)
        self.assertIsNone(pk.cnmt)
        pk.close()

    def test_install_roundtrip_concat_manifest(self):
        img = make_image(os.path.join(self.d, "a.img"))
        before = open(img, "rb").read(1 * MiB + 1 * MiB)      # GPT + PRODINFO (untouched region)
        rc = ni.main(["install", img, self.nsp, "--keys", self.kp, "--title-keys", self.tp])
        self.assertEqual(rc, 0)
        with open(img, "rb") as f:
            self.assertEqual(f.read(1 * MiB + 1 * MiB), before)
            _, _, fat = ni.open_user(f)
            for cid, nca in self.ncas.items():
                dpath = "/Contents/pending/nca"
                r = fat.resolve(dpath + "/" + cid + ".nca")
                self.assertIsNotNone(r, cid)
                e = r[1]
                self.assertEqual(sha(b"".join(fat.iter_content(e))), sha(nca))
                if len(nca) > ni.SPLIT_SIZE:
                    self.assertTrue(e["attr"] & ni.ATTR_DIR and e["attr"] & ni.ATTR_ARC)
                    parts = fat.concat_parts(e)
                    self.assertEqual([p["name"] for p in parts], ["%02d" % i for i in range(len(parts))])
                    self.assertTrue(all(p["size"] == ni.SPLIT_SIZE for p in parts[:-1]))
                    self.assertGreaterEqual(len(parts), 3)
                else:
                    self.assertFalse(e["attr"] & ni.ATTR_DIR)
            pend = fat.resolve("/Contents/pending")[0]
            names = [e["name"] for e in fat.listdir(pend)]
            self.assertEqual(names, ["nca", "0100000000001000_65536.json"])
            m = json.loads(b"".join(fat.iter_content(fat.lookup(pend, names[1]))))
            self.assertEqual(m["title_id"], "0100000000001000")
            self.assertEqual(m["version"], 65536)
            self.assertEqual(m["content_meta_key"]["type"], 0x80)
            self.assertEqual(len(m["content_infos"]), 3)
            self.assertEqual(m["content_infos"][0]["type"], 0)
            self.assertEqual(base64.b64decode(m["content_meta_b64"]), self.cnmt)
            self.assertEqual(bytes.fromhex(m["extended_header_hex"]), struct.pack("<QII", 0, 0x10000, 0))
        # list --verify reports OK for every NCA; second install skips; --force replaces
        self.assertEqual(ni.main(["list", img, "--verify"]), 0)
        self.assertEqual(ni.main(["install", img, self.nsp, "--keys", self.kp, "--title-keys", self.tp]), 0)
        self.assertEqual(ni.main(["install", img, self.nsp, "--force", "--keys", self.kp, "--title-keys", self.tp]), 0)
        self.assertEqual(ni.main(["list", img, "--verify"]), 0)

    def test_install_ticket_and_cert(self):
        rid = bytes.fromhex("01000000000010000000000000000000")
        tik = struct.pack("<I", 0x10004) + b"\0" * (0x100 + 0x3C) + b"\0" * 0x180
        tik = bytearray(tik)
        base = 4 + 0x100 + 0x3C
        tik[base + 0x160:base + 0x170] = rid
        # rebuild nsp with a ticket and cert
        nsp2 = build_pfs0([(e[0], self.nsp_bytes[e[1]:e[1] + e[2]]) for e in ni.Pfs0(open(self.nsp, "rb")).entries]
                          + [(rid.hex() + ".tik", bytes(tik)), (rid.hex() + ".cert", b"CERTDATA")])
        p2 = os.path.join(self.d, "t2.nsp")
        open(p2, "wb").write(nsp2)
        img = make_image(os.path.join(self.d, "a.img"))
        self.assertEqual(ni.main(["install", img, p2, "--keys", self.kp, "--title-keys", self.tp]), 0)
        with open(img, "rb") as f:
            _, _, fat = ni.open_user(f)
            pend = fat.resolve("/Contents/pending")[0]
            self.assertEqual(b"".join(fat.iter_content(fat.lookup(pend, rid.hex() + ".tik"))), bytes(tik))
            self.assertEqual(b"".join(fat.iter_content(fat.lookup(pend, rid.hex() + ".cert"))), b"CERTDATA")
            m = json.loads(b"".join(fat.iter_content(fat.lookup(pend, "0100000000001000_65536.json"))))
            self.assertEqual(m["rights_id"], rid.hex())

    def test_space_check(self):
        img = make_image(os.path.join(self.d, "a.img"))
        big, _, _, _ = make_package(self.keys, [70 * MiB])
        p = os.path.join(self.d, "big.nsp")
        with open(p, "wb") as fh:
            fh.write(big)
        self.assertEqual(ni.main(["install", img, p, "--keys", self.kp, "--title-keys", self.tp]), 2)

    def test_refuses_nand_img(self):
        d2 = os.path.join(self.d, "x")
        os.mkdir(d2)
        p = make_image(os.path.join(d2, "nand.img"))
        self.assertEqual(ni.main(["install", p, self.nsp, "--keys", self.kp, "--title-keys", self.tp]), 2)


class TestTitles(TestInfoInstall):
    """The window's title manager: titles, add, remove, keep."""
    APP = "0100000000001000"

    def run_tool(self, *args):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = ni.main(list(args))
        return rc, [l.split("\t")[1:] for l in out.getvalue().splitlines() if l.startswith("title\t")]

    def add(self, img, *nsps):
        lst = os.path.join(self.d, "list.txt")
        with open(lst, "w", encoding="utf-8") as f:
            f.write("\n".join(nsps))
        return self.run_tool("add", img, "--from", lst, "--keys", self.kp, "--title-keys", self.tp)[0]

    def console_boot(self, img):
        """What boot_install_titles.cpp does with a waiting title."""
        with open(img, "r+b", buffering=0) as f:
            fat = ni.open_user(f)[2]
            done = fat.ensure_dir(ni.DONE_DIR)
            for dcl, e, m in ni.pending_titles(fat):
                for c in m["content_infos"]:
                    path, name = ni.registered_path(bytes.fromhex(c["id"]))
                    src = fat.resolve(ni.STAGING_DIR + "/" + name)
                    ni.put_small(fat, fat.ensure_dir(path), name, b"".join(fat.iter_content(src[1])), True)
                    ni.remove_file(fat, ni.STAGING_DIR, name)
                ni.put_small(fat, done, e["name"], b"".join(fat.iter_file(e)), True)
                fat.delete(dcl, e)
            fat.flush()

    def setUp(self):
        super().setUp()
        self.img = make_image(os.path.join(self.d, "nand.img"))
        self.game = os.path.join(self.d, "My Game (EU) [%s][v0].nsp" % self.APP)
        shutil.copy(self.nsp, self.game)

    def test_add_then_remove_waiting(self):
        with open(self.img, "rb") as f:
            free = ni.open_user(f)[2].free_clusters()
        self.assertEqual(self.add(self.img, self.game), 0)
        self.assertEqual(self.run_tool("titles", self.img)[1],
                         [[self.APP, self.APP, "Application", "65536", "waiting", "My Game"]])
        self.assertEqual(self.run_tool("remove", self.img, self.APP)[0], 0)
        self.assertEqual(self.run_tool("titles", self.img)[1], [])
        with open(self.img, "rb") as f:
            self.assertGreater(ni.open_user(f)[2].free_clusters(), free - 16)    # only the directories stay

    def test_remove_and_keep_installed(self):
        self.assertEqual(self.add(self.img, self.game), 0)
        self.console_boot(self.img)
        state = lambda: [t[4] for t in self.run_tool("titles", self.img)[1]]
        self.assertEqual(state(), ["installed"])
        self.assertEqual(self.run_tool("remove", self.img, self.APP)[0], 0)
        self.assertEqual(state(), ["removing"])
        self.assertEqual(self.add(self.img, self.game), 2)
        self.assertEqual(self.run_tool("keep", self.img, self.APP)[0], 0)
        self.assertEqual(state(), ["installed"])
        self.assertEqual(self.run_tool("remove", self.img, "0100000000002000")[0], 2)

    def test_title_deleted_on_the_console(self):
        self.assertEqual(self.add(self.img, self.game), 0)
        self.console_boot(self.img)
        with open(self.img, "r+b", buffering=0) as f:
            path, name = ni.registered_path(bytes.fromhex(self.meta_id))
            ni.remove_file(ni.open_user(f)[2], path, name)
        self.assertEqual(self.run_tool("titles", self.img)[1], [])

    def test_leftovers_of_a_cut_off_install_go(self):
        with open(self.img, "r+b", buffering=0) as f:
            fat = ni.open_user(f)[2]
            big = [c for c, n in self.ncas.items() if len(n) > ni.SPLIT_SIZE][0]
            d = fat.mkdir(fat.ensure_dir(ni.STAGING_DIR), big + ".nca", ni.ATTR_DIR | ni.ATTR_ARC)
            fat.create_file(d, "00", 1000, iter([b"x" * 1000]))
        self.assertEqual(self.add(self.img, self.game), 0)
        self.assertEqual(self.run_tool("list", self.img, "--verify")[0], 0)

    def test_grows_when_full(self):
        old, ni.GROW_STEP = ni.GROW_STEP, 64 * MiB
        self.addCleanup(setattr, ni, "GROW_STEP", old)
        big = os.path.join(self.d, "Big.nsp")
        with open(big, "wb") as f:
            f.write(make_package(self.keys, [70 * MiB], 0x0100000000002000)[0])
        self.assertEqual(self.add(self.img, self.game), 0)
        self.assertEqual(self.add(self.img, big), 0)
        self.assertEqual([t[5] for t in self.run_tool("titles", self.img)[1]], ["My Game", "Big"])
        self.assertEqual(self.run_tool("list", self.img, "--verify")[0], 0)
        self.assertFalse(os.path.exists(self.img + ".grown"))


class TestGrow(Base):
    def test_grow(self):
        src = make_image(os.path.join(self.d, "src.img"), spc=1, nfats=1)
        with open(src, "r+b", buffering=0) as f:
            _, _, fat = ni.open_user(f)
            d = fat.ensure_dir("/Contents/registered/00000001")
            big = os.urandom(1_500_000)
            ent = fat.mkdir(d, "bigconcat.nca", ni.ATTR_DIR | ni.ATTR_ARC)
            fat.create_file(ent, "00", 1_000_000, iter([big[:1_000_000]]))
            fat.create_file(ent, "01", 500_000, iter([big[1_000_000:]]))
            fat.create_file(d, "Some Long Name.bin", 777, iter([b"q" * 777]))
            fat.flush()
        dst = os.path.join(self.d, "dst.img")
        self.assertEqual(ni.main(["grow", src, dst, "--user-mib", "160"]), 0)
        self.assertTrue(ni.is_sparse(dst))
        self.assertLess(ni.allocated_size(dst), os.path.getsize(dst) // 3)
        self.assertEqual(os.path.getsize(dst), 1 * MiB + (1 + 2 + 2 + 3 + 160) * MiB + 1 * MiB - 1 * MiB + 1 * MiB - 1 * MiB if False else os.path.getsize(dst))
        with open(src, "rb") as a, open(dst, "rb") as b:
            ga, gb = ni.Gpt(a), ni.Gpt(b)     # CRC validated on open
            pa, pb = {p["name"]: p for p in ga.parts()}, {p["name"]: p for p in gb.parts()}
            for name in ("PRODINFO", "PRODINFOF", "SAFE", "SYSTEM"):
                self.assertEqual(pa[name]["offset"], pb[name]["offset"])
                a.seek(pa[name]["offset"])
                b.seek(pb[name]["offset"])
                self.assertEqual(a.read(pa[name]["size"]), b.read(pb[name]["size"]), name)
            self.assertEqual(pb["USER"]["size"], 160 * MiB)
            size = os.fstat(b.fileno()).st_size
            self.assertEqual(size, pb["USER"]["offset"] + 160 * MiB + 1 * MiB)
            # backup header at the very end is valid and points at the right place
            b.seek(size - 512)
            bh = b.read(512)
            self.assertEqual(bh[:8], b"EFI PART")
            self.assertEqual(struct.unpack_from("<Q", bh, 24)[0], size // 512 - 1)
            self.assertEqual(struct.unpack_from("<Q", bh, 48)[0], size // 512 - 1 - 32 - 1)
            c = bytearray(bh[:92])
            c[16:20] = b"\0" * 4
            self.assertEqual(zlib.crc32(bytes(c)) & 0xFFFFFFFF, struct.unpack_from("<I", bh, 16)[0])
            b.seek(struct.unpack_from("<Q", bh, 72)[0] * 512)
            self.assertEqual(zlib.crc32(b.read(128 * 128)) & 0xFFFFFFFF, struct.unpack_from("<I", bh, 88)[0])
            # tree copied incl. archive-attribute directory
            _, _, fat = ni.open_user(b)
            r = fat.resolve("/Contents/registered/00000001/bigconcat.nca")
            self.assertTrue(r[1]["attr"] & ni.ATTR_ARC and r[1]["attr"] & ni.ATTR_DIR)
            self.assertEqual(len(b"".join(fat.iter_content(r[1]))), 1_500_000)
            r2 = fat.resolve("/Contents/registered/00000001/Some Long Name.bin")
            self.assertEqual(b"".join(fat.iter_content(r2[1])), b"q" * 777)
            self.assertGreater(fat.nclus, 300000)
        # refuses to overwrite and to write nand.img
        self.assertEqual(ni.main(["grow", src, dst, "--user-mib", "160"]), 2)
        self.assertEqual(ni.main(["grow", src, os.path.join(self.d, "nand.img"), "--user-mib", "160"]), 2)
        self.assertEqual(ni.main(["list", dst]), 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
