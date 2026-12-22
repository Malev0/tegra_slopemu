// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The save manager on a small NAND image it makes itself, with made-up data:
 * no emulator or firmware needed. From the top of the tree:
 *
 *   gcc -O1 -c ui/save-fatfs.c -o build/test_save_fatfs.o
 *   g++ -std=c++17 -O1 ounce/tools/test_save_manager.cpp ui/save-manager.cc \
 *       build/test_save_fatfs.o -o build/test_save_manager
 *   build/test_save_manager
 *
 * It works in a directory of its own under the system's temporary directory.
 *
 *   build/test_save_manager --on-copy <image> <work dir>
 *
 * runs the round trips on the first save of a real image. It writes to that
 * image: only ever give it a throwaway copy.
 */

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../../ui/save-manager.h"
#include "../../ui/save-fatfs.h"

namespace fs = std::filesystem;
using saves::Image;

namespace {

#define CHECK(x)                                                              \
    do {                                                                      \
        if (!(x)) {                                                           \
            std::fprintf(stderr, "%s:%d: failed: %s (%s)\n", __FILE__, __LINE__, \
                         #x, g_error.c_str());                                \
            std::exit(1);                                                     \
        }                                                                     \
    } while (0)

std::string g_error;

constexpr uint64_t kTitle = 0x0100000000ABC000ull, kOther = 0x0100000000DEF000ull;

std::string str(const fs::path &p)
{
    auto s = p.u8string();
    return std::string(s.begin(), s.end());
}

void write_host(const fs::path &path, const std::string &data)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << data;
}

std::string read_host(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

/* Relative path -> contents; directories end in '/'. Without .saveinfo and .savemeta. */
using Tree = std::map<std::string, std::string>;

Tree host_tree(const fs::path &root)
{
    Tree out;
    for (const auto &e : fs::recursive_directory_iterator(root)) {
        std::string rel = str(e.path().lexically_relative(root));
        for (char &c : rel) {
            c = c == '\\' ? '/' : c;
        }
        if (rel.compare(0, 5, ".save") == 0) {
            continue;
        }
        out[rel + (e.is_directory() ? "/" : "")] = e.is_directory() ? "" : read_host(e.path());
    }
    return out;
}

std::string bytes(size_t n, unsigned seed)
{
    std::string s(n, '\0');
    for (size_t i = 0; i < n; i++) {
        seed = seed * 1103515245 + 12345;
        s[i] = (char)(seed >> 16);
    }
    return s;
}

/* ---- An independent look at the FAT32 volumes ---- */

uint64_t le(const char *p, int n)
{
    uint64_t v = 0;
    for (int i = n - 1; i >= 0; i--) {
        v = v << 8 | (uint8_t)p[i];
    }
    return v;
}

struct Volume {
    std::map<std::string, size_t> files; /* path -> hash of attributes and contents */
    size_t lost = 0;                     /* allocated clusters nothing refers to */
    size_t free_clusters = 0;
};

struct Fat {
    std::ifstream &image;
    uint64_t data = 0;
    uint32_t cluster = 0;
    std::vector<uint32_t> table;
    std::vector<bool> used;
    Volume out;

    std::string read(uint64_t offset, size_t n)
    {
        std::string s(n, '\0');
        image.seekg(offset);
        image.read(&s[0], n);
        CHECK(image.good());
        return s;
    }

    std::string chain(uint32_t c, const std::string &what)
    {
        std::string s;
        while (c >= 2 && c < 0x0ffffff8) {
            g_error = what;
            CHECK(c < table.size() && !used[c]); /* no bad or shared cluster */
            used[c] = true;
            s += read(data + (uint64_t)(c - 2) * cluster, cluster);
            c = table[c] & 0x0fffffff;
        }
        return s;
    }

    static std::string short_name(const char *e)
    {
        std::string base(e, 8), ext(e + 8, 3);
        base.erase(base.find_last_not_of(' ') + 1);
        ext.erase(ext.find_last_not_of(' ') + 1);
        /* The flags say which part was in lower case. */
        for (char &c : base) {
            c = e[12] & 0x08 ? (char)std::tolower((unsigned char)c) : c;
        }
        for (char &c : ext) {
            c = e[12] & 0x10 ? (char)std::tolower((unsigned char)c) : c;
        }
        return ext.empty() ? base : base + "." + ext;
    }

    void walk(const std::string &dir, const std::string &path)
    {
        std::string lfn;
        for (size_t at = 0; at + 32 <= dir.size() && dir[at]; at += 32) {
            const char *e = dir.data() + at;
            if ((uint8_t)e[0] == 0xe5) {
                lfn.clear();
                continue;
            }
            uint8_t attr = e[11];
            if (attr == 0x0f) { /* long name parts, last first; the low bytes will do */
                std::string part;
                for (int i : {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30}) {
                    if (e[i] && (uint8_t)e[i] != 0xff) {
                        part += e[i];
                    }
                }
                lfn = part + lfn;
                continue;
            }
            std::string name = lfn.empty() ? short_name(e) : lfn;
            lfn.clear();
            if (attr & 0x08 || e[0] == '.') {
                continue;
            }
            uint32_t first = (uint32_t)(le(e + 20, 2) << 16 | le(e + 26, 2));
            std::string child = path + "/" + name;
            std::string contents = chain(first, child);
            if (attr & 0x10) {
                out.files[child + "/"] = attr;
                walk(contents, child);
            } else {
                size_t size = le(e + 28, 4);
                g_error = child;
                CHECK(size <= contents.size() && contents.size() - size < cluster);
                out.files[child] = std::hash<std::string>()(contents.substr(0, size));
            }
        }
    }
};

Volume check_volume(const std::string &path, const char *partition)
{
    std::ifstream image(fs::u8path(path), std::ios::binary);
    Fat fat{image};
    std::string header = fat.read(512, 512);
    uint64_t base = 0;
    for (uint32_t i = 0; i < le(&header[80], 4); i++) {
        std::string e = fat.read(le(&header[72], 8) * 512 + i * 128, 128), name;
        for (int c = 0; c < 36 && e[56 + 2 * c]; c++) {
            name += e[56 + 2 * c];
        }
        if (name == partition) {
            base = le(&e[32], 8) * 512;
        }
    }
    CHECK(base);
    std::string boot = fat.read(base, 512);
    if ((uint8_t)boot[0] != 0xeb && (uint8_t)boot[0] != 0xe9) {
        base += le(&boot[446 + 8], 4) * 512; /* f_mkfs's MBR */
        boot = fat.read(base, 512);
    }
    uint64_t reserved = le(&boot[14], 2), fats = (uint8_t)boot[16], size = le(&boot[36], 4);
    uint64_t total = le(&boot[32], 4);
    fat.cluster = (uint8_t)boot[13] * 512;
    fat.data = base + (reserved + fats * size) * 512;
    uint32_t clusters = (uint32_t)((total - reserved - fats * size) / (uint8_t)boot[13]);
    std::string raw = fat.read(base + reserved * 512, (clusters + 2) * 4);
    fat.table.resize(clusters + 2);
    for (uint32_t i = 0; i < clusters + 2; i++) {
        fat.table[i] = (uint32_t)le(&raw[4 * i], 4) & 0x0fffffff;
    }
    fat.used.assign(clusters + 2, false);
    fat.walk(fat.chain((uint32_t)le(&boot[44], 4), "/"), "");
    for (uint32_t i = 2; i < clusters + 2; i++) {
        fat.out.lost += fat.table[i] && !fat.used[i];
        fat.out.free_clusters += !fat.table[i];
    }
    return fat.out;
}

/* Everything except what lies under one of @skip. */
std::map<std::string, size_t> others(const Volume &v, const std::vector<std::string> &skip)
{
    std::map<std::string, size_t> out = v.files;
    for (auto it = out.begin(); it != out.end();) {
        bool drop = false;
        for (const std::string &s : skip) {
            drop |= it->first.find(s) != std::string::npos;
        }
        it = drop ? out.erase(it) : std::next(it);
    }
    return out;
}

/*
 * How far FatFs's own free counts (kept in FSInfo, after a fresh mount) are off
 * the FATs of SYSTEM and USER. A guest that was killed may leave them stale.
 */
std::pair<long, long> free_skew(const std::string &path)
{
    long counted[2] = {(long)check_volume(path, "SYSTEM").free_clusters,
                       (long)check_volume(path, "USER").free_clusters};
    Image image;
    CHECK(image.open(path, false, &g_error));
    int i = 0;
    for (const char *drive : {"2:", "3:"}) {
        DWORD n = 0;
        FATFS *f = nullptr;
        CHECK(f_getfree(drive, &n, &f) == FR_OK);
        counted[i] = (long)n - counted[i];
        i++;
    }
    return {counted[0], counted[1]};
}

/* ---- The made-up image ---- */

void fat_write(const std::string &path, const std::string &data)
{
    FIL f;
    UINT done = 0;
    g_error = path;
    CHECK(f_open(&f, path.c_str(), FA_WRITE | FA_CREATE_ALWAYS) == FR_OK);
    CHECK(f_write(&f, data.data(), (UINT)data.size(), &done) == FR_OK && done == data.size());
    CHECK(f_close(&f) == FR_OK);
}

void fat_mkdirs(const std::string &path)
{
    for (size_t at = 3; at != std::string::npos; ) {
        at = path.find('/', at + 1);
        FRESULT fr = f_mkdir(path.substr(0, at).c_str());
        CHECK(fr == FR_OK || fr == FR_EXIST);
    }
}

void put_le(std::string *s, size_t at, uint64_t v, int n)
{
    for (int i = 0; i < n; i++) {
        (*s)[at + i] = (char)(v >> (8 * i));
    }
}

/* Profile ids as profiles.dat has them, and as save data attributes do. */
const uint8_t kProfileA[16] = {0x11, 0x22, 0x33, 0x44, 0x00, 0x00, 0x10, 0x00,
                               0x8a, 0x55, 1, 2, 3, 4, 5, 6};
const saves::Uid kUserA = {0x44, 0x33, 0x22, 0x11, 0x00, 0x00, 0x00, 0x10,
                           0x8a, 0x55, 6, 5, 4, 3, 2, 1};

void make_image(const std::string &path)
{
    const uint64_t system_lba = 2048, sectors = 40 * 2048;
    const uint64_t user_lba = system_lba + sectors;
    {
        std::ofstream out(fs::u8path(path), std::ios::binary);
        std::string head(3 * 512, '\0');
        std::memcpy(&head[512], "EFI PART", 8);
        put_le(&head, 512 + 72, 2, 8);
        put_le(&head, 512 + 80, 2, 4);
        put_le(&head, 512 + 84, 128, 4);
        const char *names[2] = {"SYSTEM", "USER"};
        for (int i = 0; i < 2; i++) {
            size_t e = 1024 + 128 * i;
            uint64_t first = i ? user_lba : system_lba;
            put_le(&head, e + 32, first, 8);
            put_le(&head, e + 40, first + sectors - 1, 8);
            for (int c = 0; names[i][c]; c++) {
                head[e + 56 + 2 * c] = names[i][c];
            }
        }
        out << head;
        out.seekp((user_lba + sectors) * 512 - 1);
        out.put(0);
    }

    Image image;
    CHECK(image.open(path, true, &g_error));
    static BYTE work[1 << 16];
    MKFS_PARM opt = {FM_FAT32, 1, 0, 0, 512};
    CHECK(f_mkfs("2:", &opt, work, sizeof(work)) == FR_OK);
    CHECK(f_mkfs("3:", &opt, work, sizeof(work)) == FR_OK);

    std::string profiles(0x650, '\0');
    std::memcpy(&profiles[0x10], kProfileA, 16);
    std::memcpy(&profiles[0x10 + 0x28], "Alice", 5);
    std::string second(16, '\x7');
    std::memcpy(&profiles[0x10 + 0xc8], second.data(), 16);
    std::memcpy(&profiles[0x10 + 0xc8 + 0x28], "B\xc3\xb6" "b?", 5);
    fat_mkdirs("2:/save/8000000000000010/0/su/avators");
    fat_write("2:/save/8000000000000010/0/su/avators/profiles.dat", profiles);

    std::string control(0x300, '\0');
    std::memcpy(&control[0], "Made-up: Game", 13);
    fat_mkdirs("2:/save/8000000000000041/0/cache0");
    /* The title id's bytes, little endian, then the language. */
    fat_write("2:/save/8000000000000041/0/cache0/00c0ab000000000100000000656e2d5553000000.val",
              control);
    fat_mkdirs("2:/Contents");
    fat_write("2:/Contents/other.bin", bytes(70000, 1));

    /* Alice's save of kTitle, id 1. */
    std::string extra(0x200, '\0');
    put_le(&extra, 0, kTitle, 8);
    std::memcpy(&extra[8], kUserA.data(), 16);
    extra[0x20] = 1;
    put_le(&extra, 0x40, kTitle, 8);
    put_le(&extra, 0x58, 0x400000, 8);
    put_le(&extra, 0x60, 0x200000, 8);
    fat_mkdirs("3:/saveMeta/0000000000000001");
    fat_write("3:/saveMeta/0000000000000001/extradata", extra);
    fat_write("3:/saveMeta/0000000000000001/00000001.meta", bytes(3000, 2));
    for (const char *tree : {"0", "1"}) {
        std::string base = std::string("3:/save/0000000000000001/") + tree;
        fat_mkdirs(base + "/slot_00");
        fat_mkdirs(base + "/empty");
        fat_mkdirs(base + "/big");
        fat_write(base + "/slot_00/progress.sav", bytes(150000, tree[0] == '0' ? 3 : 99));
        fat_write(base + "/slot_00/A long file name with spaces.dat", bytes(700, 4));
        fat_write(base + "/zero", "");
        fat_write(base + "/big/00", bytes(4000, 5));
        CHECK(f_chmod((base + "/big").c_str(), AM_ARC, AM_ARC) == FR_OK);
    }
    fat_write("3:/save/0000000000000001/.lock", "");
    fat_mkdirs("3:/Contents");
    fat_write("3:/Contents/game.nca", bytes(100000, 6));
}

struct Golden {
    std::string path, data;

    void load(const std::string &p)
    {
        path = p;
        data = read_host(fs::u8path(p));
    }
    /* Writes back only the blocks that differ. */
    void restore() const
    {
        std::string now = read_host(fs::u8path(path));
        std::fstream out(fs::u8path(path), std::ios::binary | std::ios::in | std::ios::out);
        for (size_t at = 0; at < data.size(); at += 4096) {
            size_t n = std::min<size_t>(4096, data.size() - at);
            if (std::memcmp(&now[at], &data[at], n) != 0) {
                out.seekp(at);
                out.write(&data[at], n);
            }
        }
    }
};

bool do_export(const std::string &nand, const saves::Uid &user, uint64_t title,
               const fs::path &to)
{
    Image image;
    return image.open(nand, false, &g_error) &&
           image.export_save(user, title, "game", str(to), &g_error);
}

bool do_import(const std::string &nand, const saves::Uid &user, uint64_t title,
               const fs::path &from, const fs::path &backups, std::string *backup = nullptr)
{
    Image image;
    return image.open(nand, true, &g_error) &&
           image.import_save(user, title, "game", str(from), str(backups), &g_error, backup);
}

size_t entries(const fs::path &dir)
{
    return fs::exists(dir) ? std::distance(fs::directory_iterator(dir), fs::directory_iterator()) : 0;
}

void made_up(const fs::path &dir)
{
    const std::string nand = str(dir / "nand.img");
    const fs::path backups = dir / "backups";
    make_image(nand);
    const Volume system0 = check_volume(nand, "SYSTEM"), user0 = check_volume(nand, "USER");
    CHECK(!system0.lost && !user0.lost);
    CHECK(saves::is_nand_image(nand));
    write_host(dir / "not.img", "nothing");
    CHECK(!saves::is_nand_image(str(dir / "not.img")));

    /* Users, saves and names. */
    std::vector<saves::User> users;
    saves::User alice, bob;
    {
        Image image;
        CHECK(image.open(nand, false, &g_error));
        CHECK(image.users(&users, &g_error) && users.size() == 2);
        alice = users[0];
        bob = users[1];
        CHECK(alice.nickname == "Alice" && alice.id == kUserA);
        std::vector<saves::SaveEntry> list;
        CHECK(image.list(alice.id, &list, &g_error) && list.size() == 1);
        CHECK(list[0].title == kTitle && list[0].save_id == 1 && list[0].size == 154700);
        CHECK(image.list(bob.id, &list, &g_error) && list.empty());
        CHECK(image.title(kTitle, {}).name == "Made-up: Game");
        CHECK(image.title(kTitle, {}).source == saves::NameSource::ControlCache);
        CHECK(image.title(kOther, {}).name == "0100000000DEF000");
        write_host(dir / "names.txt", "\xef\xbb\xbf# names\r\n0100000000DEF000 = Other = Game\r\n");
        saves::Names names = saves::load_names(str(dir / "names.txt"));
        CHECK(image.title(kOther, names).name == "Other = Game");
        CHECK(image.titles(names).size() == 2);
    }
    CHECK(saves::folder_name("A: B?.", kTitle) == "A_ B_ [0100000000ABC000]");

    /* Export, and the export back. */
    const fs::path one = dir / "one";
    CHECK(do_export(nand, alice.id, kTitle, one));
    Tree exported = host_tree(one);
    CHECK(exported.at("slot_00/progress.sav") == bytes(150000, 3));
    CHECK(exported.at("big/00") == bytes(4000, 5) && exported.count("empty/"));
    CHECK(read_host(one / ".savemeta/00000001.meta") == bytes(3000, 2));
    CHECK(check_volume(nand, "USER").files == user0.files); /* exporting reads only */

    std::string backup;
    CHECK(do_import(nand, alice.id, kTitle, one, backups, &backup));
    CHECK(!backup.empty() && host_tree(fs::u8path(backup)) == exported);
    const fs::path two = dir / "two";
    CHECK(do_export(nand, alice.id, kTitle, two) && host_tree(two) == exported);
    CHECK(read_host(two / ".saveinfo") == read_host(one / ".saveinfo"));
    Volume user1 = check_volume(nand, "USER");
    CHECK(!user1.lost);
    CHECK(others(user1, {"/save/0000000000000001/"}) == others(user0, {"/save/0000000000000001/"}));
    CHECK(check_volume(nand, "SYSTEM").files == system0.files);
    CHECK(free_skew(nand) == std::make_pair(0l, 0l));

    /* Changed files: the save follows, and the old one is backed up. */
    write_host(two / "slot_00/progress.sav", bytes(90000, 7));
    write_host(two / "slot_01/n\xc3\xa9w.sav", bytes(1234, 8));
    fs::remove(two / "zero");
    Tree changed = host_tree(two);
    CHECK(do_import(nand, alice.id, kTitle, two, backups, &backup));
    CHECK(host_tree(fs::u8path(backup)) == exported);
    const fs::path three = dir / "three";
    CHECK(do_export(nand, alice.id, kTitle, three) && host_tree(three) == changed);
    CHECK(do_export(nand, alice.id, kTitle, three) && entries(dir) >= 2); /* keeps the old export */
    CHECK(!check_volume(nand, "USER").lost);
    CHECK(free_skew(nand) == std::make_pair(0l, 0l));

    /* A title without a save, for the other user. */
    CHECK(do_import(nand, bob.id, kOther, three, backups) == false); /* names another title */
    fs::remove(three / ".saveinfo");
    fs::remove_all(three / ".savemeta"); /* so that an empty thumbnail is made */
    CHECK(do_import(nand, bob.id, kOther, three, backups));
    const fs::path four = dir / "four";
    CHECK(do_export(nand, bob.id, kOther, four) && host_tree(four) == changed);
    CHECK(do_export(nand, alice.id, kTitle, dir / "five") && host_tree(dir / "five") == changed);
    {
        Image image;
        CHECK(image.open(nand, false, &g_error));
        std::vector<saves::SaveEntry> list;
        CHECK(image.list(bob.id, &list, &g_error) && list.size() == 1 && list[0].save_id == 2);
        FIL f;
        unsigned char extra[0x200];
        UINT done = 0;
        CHECK(f_open(&f, "3:/saveMeta/0000000000000002/extradata", FA_READ) == FR_OK);
        CHECK(f_read(&f, extra, sizeof(extra), &done) == FR_OK && done == sizeof(extra));
        f_close(&f);
        const char *x = (const char *)extra;
        CHECK(le(x, 8) == kOther && !std::memcmp(extra + 8, bob.id.data(), 16) && extra[0x20] == 1);
        CHECK(le(x + 0x40, 8) == kOther && le(x + 0x58, 8) == 0x100000);
        FILINFO info;
        CHECK(f_stat("3:/saveMeta/0000000000000002/00000001.meta", &info) == FR_OK);
        CHECK(info.fsize == 0x40060);
        CHECK(f_stat("3:/save/0000000000000002/1", &info) == FR_OK);
        CHECK(f_stat("3:/save/0000000000000002/0/big", &info) == FR_OK);
    }
    CHECK(!check_volume(nand, "USER").lost);
    CHECK(free_skew(nand) == std::make_pair(0l, 0l));

    /* Sources that are refused. */
    fs::create_directories(dir / "nothing/sub");
    CHECK(!do_import(nand, alice.id, kTitle, dir / "nothing", backups));
    CHECK(!do_import(nand, alice.id, kTitle, dir / "missing", backups));
    CHECK(!do_import(nand, alice.id, kTitle, backups, backups));

    /* An image that something else has open for writing. */
#ifdef _WIN32
    {
        std::fstream other(fs::u8path(nand), std::ios::binary | std::ios::in | std::ios::out);
        CHECK(!do_import(nand, alice.id, kTitle, one, backups));
        CHECK(saves::stage(nand, alice, kTitle, "game", str(one), &g_error));
        std::vector<std::string> log;
        CHECK(saves::apply_pending(nand, str(backups), &log) == 1);
        CHECK(saves::pending(nand).size() == 1 && !saves::pending(nand)[0].error.empty());
    }
#endif

    /* Staging: replaced, cancelled, applied. */
    CHECK(saves::stage(nand, alice, kTitle, "game", str(one), &g_error));
    CHECK(saves::stage(nand, alice, kTitle, "game", str(one), &g_error));
    auto waiting = saves::pending(nand);
    CHECK(waiting.size() == 1 && waiting[0].user == alice.id && waiting[0].title == kTitle);
    CHECK(do_export(nand, alice.id, kTitle, dir / "six") && host_tree(dir / "six") == changed);
    CHECK(!saves::cancel(nand, "../x") && saves::cancel(nand, waiting[0].id));
    CHECK(saves::pending(nand).empty());
    CHECK(saves::stage(nand, alice, kTitle, "game", str(one), &g_error));
    std::vector<std::string> log;
    CHECK(saves::apply_pending(nand, str(backups), &log) == 0 && log.size() == 1);
    CHECK(saves::pending(nand).empty() && !fs::exists(fs::u8path(nand + ".pending")));
    CHECK(do_export(nand, alice.id, kTitle, dir / "seven") && host_tree(dir / "seven") == exported);

    /* A write failure at every point of an import leaves the old save or the new. */
    Golden golden;
    golden.load(nand);
    const Volume before = check_volume(nand, "USER");
    for (int create = 0; create < 2; create++) {
        const saves::Uid user = create ? bob.id : alice.id;
        const uint64_t title = create ? kTitle : kTitle;
        const fs::path source = dir / (create ? "one" : "two");
        const Tree wanted = create ? exported : changed;
        golden.restore();
        long start = saves::write_count();
        CHECK(do_import(nand, user, title, source, backups));
        long writes = saves::write_count() - start;
        std::printf("%s: failing each of %ld writes\n", create ? "create" : "replace", writes);
        int old_kept = 0, new_there = 0;
        for (long n = 0; n < writes; n++) {
            golden.restore();
            saves::fail_after_writes(n);
            bool ok = do_import(nand, user, title, source, backups);
            saves::fail_after_writes(-1);
            fs::remove_all(dir / "check");
            bool there = do_export(nand, user, title, dir / "check");
            Tree now = there ? host_tree(dir / "check") : Tree();
            g_error = "after write " + std::to_string(n);
            if (create) {
                CHECK(!there || now == wanted);
                new_there += there;
                old_kept += !there;
                CHECK(do_export(nand, alice.id, kTitle, dir / "check2"));
                CHECK(host_tree(dir / "check2") == exported);
                fs::remove_all(dir / "check2");
            } else {
                CHECK(there && (now == exported || now == changed));
                old_kept += now == exported;
                new_there += now == changed;
            }
            CHECK(!ok || now == wanted);
            /* Chains stay sound (lost clusters are allowed here), other files unchanged. */
            Volume v = check_volume(nand, "USER");
            std::vector<std::string> skip = {"/save/0000000000000001/", "/save/0000000000000003",
                                             "/saveMeta/0000000000000003"};
            CHECK(others(v, skip) == others(before, skip));
            /* And trying again works. */
            if (!there || now != wanted) {
                if (!do_import(nand, user, title, source, backups)) {
                    CHECK(!"retry after a failure");
                }
                fs::remove_all(dir / "check");
                CHECK(do_export(nand, user, title, dir / "check"));
                CHECK(host_tree(dir / "check") == wanted);
                check_volume(nand, "USER");
            }
        }
        std::printf("  old kept %d times, new in place %d times\n", old_kept, new_there);
    }
}

/* The round trips on a copy of a real image; prints no save contents or names of users. */
void on_copy(const std::string &nand, const fs::path &dir)
{
    const fs::path backups = dir / "backups";
    const Volume system0 = check_volume(nand, "SYSTEM"), user0 = check_volume(nand, "USER");
    const auto skew = free_skew(nand);
    std::printf("free count off by %ld/%ld clusters before\n", skew.first, skew.second);
    std::printf("before: %zu files in USER, lost clusters %zu/%zu\n", user0.files.size(),
                system0.lost, user0.lost);
    std::vector<saves::User> users;
    std::vector<saves::SaveEntry> list;
    saves::User user, nobody;
    std::string name;
    {
        Image image;
        CHECK(image.open(nand, false, &g_error));
        CHECK(image.users(&users, &g_error));
        std::printf("%zu user(s)\n", users.size());
        user = users[0];
        CHECK(image.list(user.id, &list, &g_error) && !list.empty());
        for (const auto &s : list) {
            saves::Title t = image.title(s.title, {});
            std::printf("  %s \"%s\" (name source %d) save %llu, %llu bytes\n",
                        saves::title_hex(s.title).c_str(), t.name.c_str(), (int)t.source,
                        (unsigned long long)s.save_id, (unsigned long long)s.size);
        }
        name = image.title(list[0].title, {}).name;
        std::printf("%zu titles known\n", image.titles({}).size());
    }
    const uint64_t title = list[0].title;
    CHECK(do_export(nand, user.id, title, dir / "one"));
    Tree exported = host_tree(dir / "one");
    CHECK(do_import(nand, user.id, title, dir / "one", backups));
    CHECK(do_export(nand, user.id, title, dir / "two") && host_tree(dir / "two") == exported);
    std::printf("round trip: %zu entries identical\n", exported.size());

    for (auto &e : exported) {
        if (!e.second.empty() && e.first.back() != '/') {
            e.second[e.second.size() / 2] ^= 1;
            write_host(dir / "two" / fs::u8path(e.first), e.second);
            break;
        }
    }
    CHECK(do_import(nand, user.id, title, dir / "two", backups));
    CHECK(do_export(nand, user.id, title, dir / "three") && host_tree(dir / "three") == exported);
    std::printf("modified file imported and exported again: identical\n");

    fs::remove(dir / "one/.saveinfo");
    CHECK(do_import(nand, user.id, kOther, dir / "one", backups));
    CHECK(do_export(nand, user.id, kOther, dir / "four"));
    CHECK(host_tree(dir / "four") == host_tree(dir / "one"));
    std::printf("import for a title without a save: identical\n");

    const Volume system1 = check_volume(nand, "SYSTEM"), user1 = check_volume(nand, "USER");
    char id[64];
    snprintf(id, sizeof(id), "/%016llx", (unsigned long long)list[0].save_id);
    /* The changed save, and the new one. */
    size_t changed = 0, gone = 0;
    for (const auto &e : user0.files) {
        if (!user1.files.count(e.first)) {
            gone += e.first.find(id) == std::string::npos;
        } else if (user1.files.at(e.first) != e.second) {
            changed += e.first.find(id) == std::string::npos;
        }
    }
    CHECK(system1.files == system0.files);
    CHECK(!changed && !gone);
    CHECK(system1.lost == system0.lost && user1.lost == user0.lost);
    CHECK(free_skew(nand) == skew);
    std::printf("SYSTEM unchanged, other USER files unchanged by hash, no new lost "
                "clusters, free counts as before\n");
}

} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc == 4 && std::string(argv[1]) == "--on-copy") {
        on_copy(argv[2], fs::u8path(argv[3]));
    } else {
        fs::path dir = fs::temp_directory_path() /
                       ("save-manager-test-" +
                        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(dir);
        made_up(dir);
        fs::remove_all(dir);
    }
    std::printf("all passed\n");
    return 0;
}
