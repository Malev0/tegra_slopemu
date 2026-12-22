/*
 * The save data in a Switch 2 NAND image (see save-manager.h).
 *
 * The layout is the one our fs module writes (Ozone,
 * fssrv_emulator_save_data.cpp and DirectorySaveDataFileSystem):
 *
 *   USER:/save/<save id>/{.lock,0,1}     0 is the committed tree, 1 the working one
 *   USER:/saveMeta/<save id>/extradata   SaveDataExtraData, 0x200 bytes
 *   USER:/saveMeta/<save id>/<n>.meta    the thumbnail
 *
 * A save is found by the attribute in its extra data, not by its id. Users come
 * from the account module's system save, title names from ns's control cache.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "save-manager.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <set>
#include <system_error>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "save-fatfs.h"

namespace fs = std::filesystem;

namespace {

/* ---- The image file and the FatFs disk layer ---- */

constexpr uint64_t kSector = 512;
/* FatFs volume numbers of the partitions used (ffconf.h's FF_VOLUME_STRS). */
constexpr int kSystem = 2;
constexpr int kUser = 3;

#ifdef _WIN32
HANDLE g_file = INVALID_HANDLE_VALUE;
#else
int g_file = -1;
#endif
bool g_writable;
uint64_t g_offset[FF_VOLUMES];
uint64_t g_size[FF_VOLUMES];
FATFS g_fat[FF_VOLUMES];
std::mutex g_mutex; /* FatFs and the state above; held while an Image is open */
long g_fail_after = -1;
long g_writes;

fs::path u8(const std::string &s)
{
    return fs::u8path(s);
}

std::string str(const fs::path &p)
{
    auto s = p.u8string();
    return std::string(s.begin(), s.end());
}

bool file_open(const std::string &path, bool writable, std::string *error)
{
#ifdef _WIN32
    /* Not sharing writes makes a writable open fail while a guest has it. */
    g_file = CreateFileW(u8(path).wstring().c_str(),
                         GENERIC_READ | (writable ? GENERIC_WRITE : 0),
                         FILE_SHARE_READ | (writable ? 0 : FILE_SHARE_WRITE),
                         nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_file == INVALID_HANDLE_VALUE) {
        *error = GetLastError() == ERROR_SHARING_VIOLATION
                     ? "the NAND image is in use: " + path
                     : "cannot open the NAND image " + path;
        return false;
    }
#else
    g_file = ::open(path.c_str(), writable ? O_RDWR : O_RDONLY);
    if (g_file < 0) {
        *error = "cannot open the NAND image " + path;
        return false;
    }
#endif
    g_writable = writable;
    return true;
}

bool file_io(uint64_t offset, void *data, size_t size, bool write)
{
#ifdef _WIN32
    OVERLAPPED at = {};
    at.Offset = (DWORD)offset;
    at.OffsetHigh = (DWORD)(offset >> 32);
    DWORD done = 0;
    BOOL ok = write ? WriteFile(g_file, data, (DWORD)size, &done, &at)
                    : ReadFile(g_file, data, (DWORD)size, &done, &at);
    return ok && done == size;
#else
    ssize_t done = write ? pwrite(g_file, data, size, offset)
                         : pread(g_file, data, size, offset);
    return done == (ssize_t)size;
#endif
}

void file_flush()
{
#ifdef _WIN32
    if (g_writable) {
        FlushFileBuffers(g_file);
    }
#else
    if (g_writable) {
        fsync(g_file);
    }
#endif
}

void file_close()
{
#ifdef _WIN32
    if (g_file != INVALID_HANDLE_VALUE) {
        CloseHandle(g_file);
        g_file = INVALID_HANDLE_VALUE;
    }
#else
    if (g_file >= 0) {
        ::close(g_file);
        g_file = -1;
    }
#endif
}

uint64_t le(const uint8_t *p, int bytes)
{
    uint64_t v = 0;
    for (int i = bytes - 1; i >= 0; i--) {
        v = v << 8 | p[i];
    }
    return v;
}

bool read_partitions(std::string *error)
{
    uint8_t header[kSector];
    std::memset(g_offset, 0, sizeof(g_offset));
    std::memset(g_size, 0, sizeof(g_size));
    if (!file_io(kSector, header, sizeof(header), false) ||
        std::memcmp(header, "EFI PART", 8) != 0 || le(header + 84, 4) != 128 ||
        le(header + 80, 4) > 128) {
        *error = "not a NAND image (no partition table)";
        return false;
    }
    uint64_t entries = le(header + 72, 8) * kSector;
    for (uint32_t i = 0; i < le(header + 80, 4); i++) {
        uint8_t e[128];
        if (!file_io(entries + i * sizeof(e), e, sizeof(e), false)) {
            break;
        }
        std::string name;
        for (int c = 0; c < 36 && e[56 + 2 * c]; c++) {
            name += (char)e[56 + 2 * c];
        }
        int v = name == "SYSTEM" ? kSystem : name == "USER" ? kUser : -1;
        if (v >= 0 && le(e + 32, 8)) {
            g_offset[v] = le(e + 32, 8) * kSector;
            g_size[v] = (le(e + 40, 8) - le(e + 32, 8) + 1) * kSector;
        }
    }
    if (!g_size[kSystem] || !g_size[kUser]) {
        *error = "not a NAND image (no SYSTEM and USER partitions)";
        return false;
    }
    return true;
}

} // namespace

extern "C" {

DSTATUS disk_initialize(BYTE pdrv)
{
    return 0;
}

DSTATUS disk_status(BYTE pdrv)
{
    return 0;
}

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count)
{
    if ((sector + (uint64_t)count) * kSector > g_size[pdrv]) {
        return RES_PARERR;
    }
    return file_io(g_offset[pdrv] + sector * kSector, buff, count * kSector, false)
               ? RES_OK : RES_ERROR;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count)
{
    if (!g_writable) {
        return RES_WRPRT;
    }
    if (g_fail_after == 0 || (sector + (uint64_t)count) * kSector > g_size[pdrv]) {
        return RES_ERROR;
    }
    if (g_fail_after > 0) {
        g_fail_after--;
    }
    g_writes++;
    return file_io(g_offset[pdrv] + sector * kSector, const_cast<BYTE *>(buff),
                   count * kSector, true) ? RES_OK : RES_ERROR;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
    switch (cmd) {
    case CTRL_SYNC:
        return RES_OK; /* flushed at the points that matter */
    case GET_SECTOR_COUNT:
        *(LBA_t *)buff = (LBA_t)(g_size[pdrv] / kSector);
        return RES_OK;
    case GET_SECTOR_SIZE:
        *(WORD *)buff = (WORD)kSector;
        return RES_OK;
    case GET_BLOCK_SIZE:
        *(DWORD *)buff = 1;
        return RES_OK;
    default:
        return RES_PARERR;
    }
}

} // extern "C"

namespace {

/* ---- FAT files and directories ---- */

struct Entry {
    std::string name;
    bool dir;
    bool archive;
    uint64_t size;
};

bool list_dir(const std::string &path, std::vector<Entry> *out)
{
    DIR dir;
    out->clear();
    if (f_opendir(&dir, path.c_str()) != FR_OK) {
        return false;
    }
    FRESULT fr;
    FILINFO info;
    while ((fr = f_readdir(&dir, &info)) == FR_OK && info.fname[0]) {
        out->push_back({info.fname, (info.fattrib & AM_DIR) != 0,
                        (info.fattrib & AM_ARC) != 0, info.fsize});
    }
    f_closedir(&dir);
    std::sort(out->begin(), out->end(),
              [](const Entry &a, const Entry &b) { return a.name < b.name; });
    return fr == FR_OK;
}

bool present(const std::string &path)
{
    FILINFO info;
    return f_stat(path.c_str(), &info) == FR_OK;
}

bool read_file(const std::string &path, std::string *out, size_t limit = 1 << 20)
{
    FIL file;
    if (f_open(&file, path.c_str(), FA_READ) != FR_OK) {
        return false;
    }
    out->resize(std::min<uint64_t>(f_size(&file), limit));
    UINT done = 0;
    bool ok = f_read(&file, &(*out)[0], (UINT)out->size(), &done) == FR_OK &&
              done == out->size();
    f_close(&file);
    return ok;
}

bool write_file(const std::string &path, const std::string &data)
{
    FIL file;
    if (f_open(&file, path.c_str(), FA_WRITE | FA_CREATE_ALWAYS) != FR_OK) {
        return false;
    }
    UINT done = 0;
    bool ok = f_write(&file, data.data(), (UINT)data.size(), &done) == FR_OK &&
              done == data.size();
    return f_close(&file) == FR_OK && ok;
}

bool make_dir(const std::string &path)
{
    FRESULT fr = f_mkdir(path.c_str());
    return fr == FR_OK || fr == FR_EXIST;
}

bool remove_contents(const std::string &path, int depth = 0)
{
    std::vector<Entry> entries;
    if (depth > 32 || !list_dir(path, &entries)) {
        return false;
    }
    bool ok = true;
    for (const Entry &e : entries) {
        std::string child = path + "/" + e.name;
        if (e.dir) {
            ok &= remove_contents(child, depth + 1);
        }
        ok &= f_unlink(child.c_str()) == FR_OK;
    }
    return ok;
}

bool remove_tree(const std::string &path)
{
    if (!present(path)) {
        return true;
    }
    return remove_contents(path) && f_unlink(path.c_str()) == FR_OK;
}

/* ---- Between the image and the PC ---- */

constexpr size_t kChunk = 1 << 20;
const char *const kInfo = ".saveinfo";
const char *const kMeta = ".savemeta";

/* Files that the PC leaves in folders, and our own at a save folder's root. */
bool skipped(const std::string &name, bool root)
{
    return name == "desktop.ini" || name == "Thumbs.db" || name == ".DS_Store" ||
           (root && (name == kInfo || name == kMeta));
}

bool copy_file_out(const std::string &from, const fs::path &to)
{
    FIL file;
    if (f_open(&file, from.c_str(), FA_READ) != FR_OK) {
        return false;
    }
    std::ofstream out(to, std::ios::binary | std::ios::trunc);
    std::vector<char> buffer(kChunk);
    UINT done = 0;
    bool ok = out.good();
    while (ok && (ok = f_read(&file, buffer.data(), kChunk, &done) == FR_OK) && done) {
        ok = out.write(buffer.data(), done).good();
    }
    f_close(&file);
    out.close();
    return ok && !out.fail();
}

/* Concatenation files (directories with the archive bit) go to @concat. */
bool copy_tree_out(const std::string &from, const fs::path &to,
                   const std::string &relative, std::vector<std::string> *concat,
                   std::string *error)
{
    std::vector<Entry> entries;
    std::error_code ec;
    fs::create_directories(to, ec);
    if (ec || !list_dir(from, &entries)) {
        *error = "cannot read " + from;
        return false;
    }
    for (const Entry &e : entries) {
        std::string child = from + "/" + e.name, rel = relative + e.name;
        if (relative.empty() && (e.name == kInfo || e.name == kMeta)) {
            *error = "the save holds a file named " + e.name;
            return false;
        }
        if (e.dir) {
            if (e.archive && concat) {
                concat->push_back(rel);
            }
            if (!copy_tree_out(child, to / u8(e.name), rel + "/", concat, error)) {
                return false;
            }
        } else if (!copy_file_out(child, to / u8(e.name))) {
            *error = "cannot copy " + rel;
            return false;
        }
    }
    return true;
}

bool same_file(const std::string &fat, const fs::path &host)
{
    FIL file;
    if (f_open(&file, fat.c_str(), FA_READ) != FR_OK) {
        return false;
    }
    std::ifstream in(host, std::ios::binary);
    std::error_code ec;
    bool same = in.good() && fs::file_size(host, ec) == f_size(&file) && !ec;
    std::vector<char> a(kChunk), b(kChunk);
    UINT done = 0;
    while (same && (same = f_read(&file, a.data(), kChunk, &done) == FR_OK) && done) {
        same = in.read(b.data(), done).good() &&
               std::memcmp(a.data(), b.data(), done) == 0;
    }
    f_close(&file);
    return same;
}

bool host_entries(const fs::path &dir, bool root, std::vector<fs::directory_entry> *out)
{
    std::error_code ec;
    out->clear();
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (!skipped(str(it->path().filename()), root)) {
            out->push_back(*it);
        }
    }
    std::sort(out->begin(), out->end());
    return !ec;
}

bool same_tree(const std::string &fat, const fs::path &host, bool root)
{
    std::vector<Entry> ours;
    std::vector<fs::directory_entry> theirs;
    if (!list_dir(fat, &ours) || !host_entries(host, root, &theirs)) {
        return false;
    }
    ours.erase(std::remove_if(ours.begin(), ours.end(), [root](const Entry &e) {
                   return skipped(e.name, root);
               }), ours.end());
    if (ours.size() != theirs.size()) {
        return false;
    }
    for (const Entry &e : ours) {
        std::error_code ec;
        fs::path other = host / u8(e.name);
        if (e.dir ? !fs::is_directory(other, ec) || !same_tree(fat + "/" + e.name, other, false)
                  : !same_file(fat + "/" + e.name, other)) {
            return false;
        }
    }
    return true;
}

bool copy_file_in(const fs::path &from, const std::string &to)
{
    std::ifstream in(from, std::ios::binary);
    FIL file;
    if (!in.good() || f_open(&file, to.c_str(), FA_WRITE | FA_CREATE_NEW) != FR_OK) {
        return false;
    }
    std::vector<char> buffer(kChunk);
    bool ok = true;
    while (ok && in) {
        in.read(buffer.data(), kChunk);
        UINT size = (UINT)in.gcount(), done = 0;
        ok = !size || (f_write(&file, buffer.data(), size, &done) == FR_OK && done == size);
    }
    ok &= !in.bad();
    return f_close(&file) == FR_OK && ok;
}

bool copy_tree_in(const fs::path &from, const std::string &to, bool root,
                  const std::string &relative, const std::set<std::string> &concat,
                  std::string *error)
{
    std::vector<fs::directory_entry> entries;
    if (!host_entries(from, root, &entries)) {
        *error = "cannot read " + str(from);
        return false;
    }
    for (const fs::directory_entry &e : entries) {
        std::string name = str(e.path().filename()), child = to + "/" + name;
        std::error_code ec;
        if (e.is_directory(ec)) {
            if (f_mkdir(child.c_str()) != FR_OK ||
                !copy_tree_in(e.path(), child, false, relative + name + "/", concat, error) ||
                (concat.count(relative + name) &&
                 f_chmod(child.c_str(), AM_ARC, AM_ARC) != FR_OK)) {
                if (error->empty()) {
                    *error = "cannot write " + relative + name;
                }
                return false;
            }
        } else if (!copy_file_in(e.path(), child)) {
            *error = "cannot write " + relative + name + " (is the partition full?)";
            return false;
        }
    }
    return true;
}

/* ---- .saveinfo, request.ini and title-names.txt: "key = value" lines ---- */

std::string trim(const std::string &s)
{
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

std::vector<std::pair<std::string, std::string>> read_lines(const fs::path &path)
{
    std::vector<std::pair<std::string, std::string>> out;
    std::ifstream in(path, std::ios::binary);
    std::string line;
    while (std::getline(in, line)) {
        if (out.empty() && line.compare(0, 3, "\xef\xbb\xbf") == 0) {
            line.erase(0, 3);
        }
        size_t eq = line.find('=');
        if (eq != std::string::npos && trim(line)[0] != '#') {
            out.push_back({trim(line.substr(0, eq)), trim(line.substr(eq + 1))});
        }
    }
    return out;
}

std::string value(const std::vector<std::pair<std::string, std::string>> &lines,
                  const char *key)
{
    for (const auto &l : lines) {
        if (l.first == key) {
            return l.second;
        }
    }
    return "";
}

uint64_t hex64(const std::string &s)
{
    return std::strtoull(s.c_str(), nullptr, 16);
}

std::string uid_hex(const saves::Uid &id)
{
    char out[33];
    for (int i = 0; i < 16; i++) {
        snprintf(out + 2 * i, 3, "%02x", id[i]);
    }
    return out;
}

std::string stamp()
{
    std::time_t now = std::time(nullptr);
    char out[32] = "";
    std::strftime(out, sizeof(out), "%Y%m%d-%H%M%S", std::localtime(&now));
    return out;
}

/* @path, or @path with a number, whichever does not exist yet. */
fs::path unused(const fs::path &path)
{
    std::error_code ec;
    fs::path out = path;
    for (int i = 2; fs::exists(out, ec); i++) {
        out = path;
        out += " (" + std::to_string(i) + ")";
    }
    return out;
}

/* Windows may refuse for a moment, while a scanner reads what was just written. */
void rename_dir(const fs::path &from, const fs::path &to)
{
    std::error_code ec;
    for (int i = 0; i < 40; i++) {
        fs::rename(from, to, ec);
        if (!ec) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    throw fs::filesystem_error("cannot rename", from, to, ec);
}

/* ---- Save data ---- */

constexpr size_t kExtraSize = 0x200;
constexpr uint8_t kTypeAccount = 1;
const char *const kSaveRoot = "3:/save";
const char *const kMetaRoot = "3:/saveMeta";

struct Save {
    uint64_t id;
    std::string extra; /* SaveDataExtraData */

    uint64_t field(size_t offset) const
    {
        return le((const uint8_t *)extra.data() + offset, 8);
    }
    uint64_t title() const { return field(0); }
    saves::Uid user() const
    {
        saves::Uid u;
        std::memcpy(u.data(), extra.data() + 8, u.size());
        return u;
    }
    uint8_t type() const { return (uint8_t)extra[0x20]; }
    bool primary() const { return extra[0x21] == 0 && !extra[0x22] && !extra[0x23]; }
};

std::string save_dir(const char *root, uint64_t id)
{
    char name[24];
    snprintf(name, sizeof(name), "/%016llx", (unsigned long long)id);
    return root + std::string(name);
}

/* Every save of the user partition with readable extra data. */
std::vector<Save> scan_saves()
{
    std::vector<Save> out;
    std::vector<Entry> entries;
    list_dir(kSaveRoot, &entries);
    for (const Entry &e : entries) {
        Save s;
        s.id = hex64(e.name);
        if (e.dir && save_dir(kSaveRoot, s.id) == std::string(kSaveRoot) + "/" + e.name &&
            read_file(save_dir(kMetaRoot, s.id) + "/extradata", &s.extra) &&
            s.extra.size() == kExtraSize) {
            out.push_back(s);
        }
    }
    return out;
}

bool find_save(const saves::Uid &user, uint64_t title, Save *out)
{
    for (const Save &s : scan_saves()) {
        if (s.type() == kTypeAccount && s.primary() && s.title() == title && s.user() == user) {
            *out = s;
            return true;
        }
    }
    return false;
}

/*
 * The committed tree of a directory save, empty if it has none. Without a "0"
 * the fs module takes the working tree; "_old" is our own interrupted switch.
 */
std::string committed(const std::string &save)
{
    for (const char *name : {"/0", "/_old", "/1"}) {
        if (present(save + name)) {
            return save + name;
        }
    }
    return "";
}

uint64_t tree_size(const std::string &path, int depth = 0)
{
    std::vector<Entry> entries;
    uint64_t size = 0;
    if (depth < 32 && list_dir(path, &entries)) {
        for (const Entry &e : entries) {
            size += e.dir ? tree_size(path + "/" + e.name, depth + 1) : e.size;
        }
    }
    return size;
}

/* A profile id in the order the save data holds it: the UUID's fields swapped. */
saves::Uid swapped(const saves::Uid &p)
{
    return {p[3], p[2], p[1], p[0], p[5], p[4], p[7], p[6],
            p[8], p[9], p[15], p[14], p[13], p[12], p[11], p[10]};
}

/* ns's control cache: "<title id, little endian><...><language>.val". */
saves::Names control_cache()
{
    saves::Names out;
    std::set<uint64_t> english;
    std::string base = committed("2:/save/8000000000000041");
    for (const char *cache : {"/cache0", "/cache1"}) {
        std::vector<Entry> entries;
        list_dir(base + cache, &entries);
        for (const Entry &e : entries) {
            std::string data;
            if (e.dir || e.name.size() < 28 || e.name.compare(e.name.size() - 4, 4, ".val") != 0 ||
                !read_file(base + cache + "/" + e.name, &data, 0x200)) {
                continue;
            }
            uint64_t id = 0;
            for (int i = 7; i >= 0; i--) {
                id = id << 8 | hex64(e.name.substr(2 * i, 2));
            }
            std::string name = data.c_str();
            bool is_english = e.name.compare(24, 10, "656e2d5553") == 0;
            if (id && !name.empty() && (!out.count(id) || (is_english && !english.count(id)))) {
                out[id] = name;
                if (is_english) {
                    english.insert(id);
                }
            }
        }
    }
    return out;
}

saves::Title make_title(uint64_t id, const saves::Names &names, const saves::Names &cache)
{
    using saves::NameSource;
    if (names.count(id)) {
        return {id, names.at(id), NameSource::NamesFile};
    }
    if (cache.count(id)) {
        return {id, cache.at(id), NameSource::ControlCache};
    }
    if (id == 0x0100F2C0115B6000ull) {
        return {id, "The Legend of Zelda: Tears of the Kingdom", NameSource::BuiltIn};
    }
    return {id, saves::title_hex(id), NameSource::Id};
}

std::string nickname_of(const std::vector<saves::User> &users, const saves::Uid &id)
{
    for (const saves::User &u : users) {
        if (u.id == id) {
            return u.nickname;
        }
    }
    return uid_hex(id).substr(0, 8);
}

void put(std::string *s, size_t offset, uint64_t v)
{
    for (int i = 0; i < 8; i++) {
        (*s)[offset + i] = (char)(v >> (8 * i));
    }
}

/* Replaces the committed tree of an existing save; the old one stays until then. */
bool replace_save(const Save &save, const fs::path &source,
                  const std::set<std::string> &concat, std::string *error)
{
    std::string dir = save_dir(kSaveRoot, save.id);
    std::string current = dir + "/0", old = dir + "/_old", next = dir + "/_import";

    if (!remove_tree(next) || f_mkdir(next.c_str()) != FR_OK) {
        *error = "cannot write to the save";
        return false;
    }
    if (!copy_tree_in(source, next, true, "", concat, error)) {
        remove_tree(next);
        return false;
    }
    if (!same_tree(next, source, true)) {
        *error = "the copy in the image does not match the folder";
        remove_tree(next);
        return false;
    }
    /* The fs module needs the working tree once there is a committed one. */
    if (!make_dir(dir + "/1") || (!present(dir + "/.lock") && !write_file(dir + "/.lock", "")) ||
        (present(current) && !remove_tree(old))) {
        *error = "cannot write to the save";
        return false;
    }
    file_flush();
    bool moved = present(current);
    if (moved && f_rename(current.c_str(), old.c_str() + 2) != FR_OK) {
        *error = "cannot move the old save aside";
        return false;
    }
    if (f_rename(next.c_str(), current.c_str() + 2) != FR_OK) {
        if (moved) {
            f_rename(old.c_str(), current.c_str() + 2);
        }
        *error = "cannot switch to the new save";
        return false;
    }
    file_flush();
    /* Done. The fs module copies the committed tree over the working one at its next mount. */
    remove_contents(dir + "/1");
    remove_tree(old);
    return true;
}

bool create_save(const saves::Uid &user, uint64_t title, const fs::path &source,
                 const std::set<std::string> &concat, std::string *error)
{
    std::vector<std::pair<std::string, std::string>> info = read_lines(source / kInfo);

    /* The id after the highest one; fixed (system) ids have the top bit set. */
    uint64_t id = 1;
    for (const char *root : {kSaveRoot, kMetaRoot}) {
        std::vector<Entry> entries;
        list_dir(root, &entries);
        for (const Entry &e : entries) {
            uint64_t other = hex64(e.name);
            if (!(other >> 63)) {
                id = std::max(id, other + 1);
            }
        }
    }

    /* Owner and sizes: from the export, else another user's save of the title. */
    uint64_t owner = hex64(value(info, "owner"));
    uint64_t flags = hex64(value(info, "flags"));
    uint64_t available = hex64(value(info, "available"));
    uint64_t journal = hex64(value(info, "journal"));
    for (const Save &s : scan_saves()) {
        if (s.type() == kTypeAccount && s.title() == title && !available) {
            owner = s.field(0x40);
            flags = le((const uint8_t *)s.extra.data() + 0x50, 4);
            available = s.field(0x58);
            journal = s.field(0x60);
        }
    }
    std::string extra(kExtraSize, '\0');
    put(&extra, 0, title);
    std::memcpy(&extra[8], user.data(), user.size());
    extra[0x20] = kTypeAccount;
    put(&extra, 0x40, owner ? owner : title);
    put(&extra, 0x50, flags & 0xffffffff);
    /* A game extends a save that is too small, so err on the small side. */
    put(&extra, 0x58, available ? available : 0x100000);
    put(&extra, 0x60, journal ? journal : 0x100000);

    std::string dir = save_dir(kSaveRoot, id), meta = save_dir(kMetaRoot, id);
    bool ok = make_dir(kSaveRoot) && make_dir(kMetaRoot) &&
              f_mkdir(dir.c_str()) == FR_OK && write_file(dir + "/.lock", "") &&
              f_mkdir((dir + "/0").c_str()) == FR_OK &&
              f_mkdir((dir + "/1").c_str()) == FR_OK &&
              copy_tree_in(source, dir + "/0", true, "", concat, error) &&
              same_tree(dir + "/0", source, true) && make_dir(meta);
    if (ok) {
        std::vector<fs::directory_entry> metas;
        std::error_code ec;
        bool has_thumbnail = false;
        if (fs::is_directory(source / kMeta, ec) && host_entries(source / kMeta, false, &metas)) {
            for (const fs::directory_entry &e : metas) {
                std::string name = str(e.path().filename());
                ok = ok && copy_file_in(e.path(), meta + "/" + name);
                has_thumbnail |= name == "00000001.meta";
            }
        }
        if (!has_thumbnail) {
            /* As creating the save does for an application: an empty thumbnail. */
            ok = ok && write_file(meta + "/00000001.meta", std::string(0x40060, '\0'));
        }
    }
    /* The extra data comes last: without it there is no save. */
    ok = ok && write_file(meta + "/extradata.new", extra) &&
         f_rename((meta + "/extradata.new").c_str(),
                  (meta + "/extradata").c_str() + 2) == FR_OK;
    if (!ok) {
        remove_tree(dir);
        remove_tree(meta);
        if (error->empty()) {
            *error = "cannot create the save (is the partition full?)";
        }
        return false;
    }
    file_flush();
    return true;
}

} // namespace

namespace saves {

std::string title_hex(uint64_t title)
{
    char out[17];
    snprintf(out, sizeof(out), "%016llX", (unsigned long long)title);
    return out;
}

std::string safe_name(const std::string &name)
{
    std::string out;
    for (unsigned char c : name) {
        out += c < 0x20 || std::strchr("<>:\"/\\|?*", c) ? '_' : (char)c;
    }
    if (out.size() > 80) {
        size_t n = 80;
        while (n && (out[n] & 0xc0) == 0x80) {
            n--; /* not inside a UTF-8 character */
        }
        out.resize(n);
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) {
        out.pop_back();
    }
    std::string stem = out.substr(0, out.find('.'));
    for (char &c : stem) {
        c = (char)std::toupper((unsigned char)c);
    }
    bool device = stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL" ||
                  (stem.size() == 4 && (stem.compare(0, 3, "COM") == 0 ||
                                        stem.compare(0, 3, "LPT") == 0));
    return out.empty() ? "_" : device ? "_" + out : out;
}

std::string folder_name(const std::string &name, uint64_t title)
{
    return safe_name(name) + " [" + title_hex(title) + "]";
}

Names load_names(const std::string &path)
{
    Names out;
    for (const auto &l : read_lines(u8(path))) {
        uint64_t id = hex64(l.first);
        if (id && !l.second.empty()) {
            out[id] = l.second;
        }
    }
    return out;
}

bool is_nand_image(const std::string &path)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    std::string error;
    bool ok = file_open(path, false, &error) && read_partitions(&error);
    file_close();
    return ok;
}

Image::~Image()
{
    close();
}

bool Image::open(const std::string &path, bool writable, std::string *error)
{
    close();
    g_mutex.lock();
    if (!file_open(path, writable, error) || !read_partitions(error)) {
        file_close();
        g_mutex.unlock();
        return false;
    }
    /* Mounted at first use. */
    f_mount(&g_fat[kSystem], "2:", 0);
    f_mount(&g_fat[kUser], "3:", 0);
    is_open = true;
    return true;
}

void Image::close()
{
    if (is_open) {
        f_mount(nullptr, "2:", 0);
        f_mount(nullptr, "3:", 0);
        file_flush();
        file_close();
        is_open = false;
        g_mutex.unlock();
    }
}

bool Image::users(std::vector<User> *out, std::string *error)
{
    out->clear();
    std::string data;
    std::string base = committed("2:/save/8000000000000010");
    bool found = read_file(base + "/su/avators/profiles.dat", &data);

    std::vector<Save> all = scan_saves();
    std::set<Uid> known;
    /* A 0x10 header, then 8 entries: id, id, time, nickname[0x20], data[0x80]. */
    for (int i = 0; found && i < 8 && data.size() >= 0x10 + 8 * 0xc8; i++) {
        const char *entry = data.data() + 0x10 + i * 0xc8;
        Uid raw;
        std::memcpy(raw.data(), entry, raw.size());
        if (raw == Uid{}) {
            continue;
        }
        User user;
        user.nickname.assign(entry + 0x28, strnlen(entry + 0x28, 0x20));
        user.id = swapped(raw);
        for (const Save &s : all) {
            if (s.type() == kTypeAccount && s.user() == raw) {
                user.id = raw;
            }
        }
        known.insert(user.id);
        out->push_back(user);
    }
    for (const Save &s : all) {
        if (s.type() == kTypeAccount && known.insert(s.user()).second) {
            out->push_back({s.user(), "no profile " + uid_hex(s.user()).substr(0, 8)});
        }
    }
    if (out->empty()) {
        *error = found ? "the image has no users yet" : "cannot read the account profiles";
        return false;
    }
    return true;
}

bool Image::list(const Uid &user, std::vector<SaveEntry> *out, std::string *error)
{
    out->clear();
    std::vector<Entry> root;
    if (!list_dir("3:/", &root)) {
        *error = "cannot read the user partition";
        return false;
    }
    for (const Save &s : scan_saves()) {
        if (s.type() == kTypeAccount && s.primary() && s.user() == user) {
            out->push_back({s.title(), s.id, tree_size(committed(save_dir(kSaveRoot, s.id))),
                            (int64_t)s.field(0x48)});
        }
    }
    return true;
}

Title Image::title(uint64_t id, const Names &names)
{
    return make_title(id, names, control_cache());
}

std::vector<Title> Image::titles(const Names &names)
{
    const Names cache = control_cache();
    std::set<uint64_t> ids;
    for (const Save &s : scan_saves()) {
        if (s.type() == kTypeAccount) {
            ids.insert(s.title());
        }
    }
    for (const Names *n : {&cache, &names}) {
        for (const auto &e : *n) {
            ids.insert(e.first);
        }
    }
    std::vector<Title> out;
    for (uint64_t id : ids) {
        out.push_back(make_title(id, names, cache));
    }
    std::sort(out.begin(), out.end(),
              [](const Title &a, const Title &b) { return a.name < b.name; });
    return out;
}

bool Image::export_save(const Uid &user, uint64_t title, const std::string &name,
                        const std::string &dir, std::string *error)
try {
    Save save;
    if (!find_save(user, title, &save)) {
        *error = "this user has no save of the title";
        return false;
    }
    fs::path target = u8(dir), temp = target;
    temp += ".partial";
    error->clear();

    /* A running guest may commit while we read: check, and try again. */
    for (int attempt = 0; attempt < 3; attempt++) {
        fs::remove_all(temp);
        fs::create_directories(temp);
        std::string tree = committed(save_dir(kSaveRoot, save.id));
        std::string meta = save_dir(kMetaRoot, save.id);
        std::vector<std::string> concat;
        bool ok = tree.empty() || copy_tree_out(tree, temp, "", &concat, error);

        std::vector<Entry> metas;
        list_dir(meta, &metas);
        for (const Entry &e : metas) {
            if (ok && !e.dir && e.name.size() > 5 &&
                e.name.compare(e.name.size() - 5, 5, ".meta") == 0) {
                fs::create_directories(temp / kMeta);
                ok = copy_file_out(meta + "/" + e.name, temp / kMeta / u8(e.name));
            }
        }

        std::ofstream info(temp / kInfo, std::ios::binary);
        char line[128];
        info << "title = " << title_hex(title) << "\nname = " << name << "\n";
        snprintf(line, sizeof(line), "owner = %llx\nflags = %llx\navailable = %llx\njournal = %llx\n",
                 (unsigned long long)save.field(0x40),
                 (unsigned long long)le((const uint8_t *)save.extra.data() + 0x50, 4),
                 (unsigned long long)save.field(0x58), (unsigned long long)save.field(0x60));
        info << line;
        for (const std::string &path : concat) {
            info << "concat = " << path << "\n";
        }
        info.close();

        /* Read again from the image, not from FatFs's buffers. */
        f_mount(&g_fat[kUser], "3:", 0);
        if (ok && info && (tree.empty() || (tree == committed(save_dir(kSaveRoot, save.id)) &&
                                            same_tree(tree, temp, true)))) {
            if (fs::exists(target)) {
                fs::path older = target;
                older += " " + stamp();
                rename_dir(target, unused(older));
            }
            rename_dir(temp, target);
            return true;
        }
    }
    fs::remove_all(temp);
    if (error->empty()) {
        *error = "the save kept changing, or could not be read; try again";
    }
    return false;
} catch (const std::exception &e) {
    *error = e.what();
    return false;
}

bool check_source(const std::string &dir, uint64_t title, std::string *error)
try {
    fs::path root = u8(dir);
    std::error_code ec;
    if (dir.empty() || !fs::is_directory(root, ec)) {
        *error = "not a folder: " + dir;
        return false;
    }
    std::string other = value(read_lines(root / kInfo), "title");
    if (!other.empty() && hex64(other) != title) {
        *error = "this folder is a save of another title, " + other;
        return false;
    }
    size_t files = 0;
    for (auto it = fs::recursive_directory_iterator(root);
         it != fs::recursive_directory_iterator(); ++it) {
        std::string name = str(it->path().filename());
        if (name == kMeta && it.depth() == 0) {
            it.disable_recursion_pending();
        } else if (it->is_symlink() || (!it->is_directory() && !it->is_regular_file())) {
            *error = "links and special files cannot be imported: " + name;
            return false;
        } else if (name == kInfo && it.depth() > 0) {
            *error = "this folder holds exports: pick the save folder itself";
            return false;
        } else if (it->is_regular_file() && !skipped(name, it.depth() == 0)) {
            if (it->file_size() > 0xffffffffull) {
                *error = "too big for the partition's file system: " + name;
                return false;
            }
            files++;
        }
    }
    if (!files) {
        *error = "the folder holds no files";
        return false;
    }
    return true;
} catch (const std::exception &e) {
    *error = e.what();
    return false;
}

bool Image::import_save(const Uid &user, uint64_t title, const std::string &name,
                        const std::string &dir, const std::string &backup_dir,
                        std::string *error, std::string *backup)
try {
    error->clear();
    if (!check_source(dir, title, error)) {
        return false;
    }
    fs::path source = u8(dir);
    std::set<std::string> concat;
    for (const auto &l : read_lines(source / kInfo)) {
        if (l.first == "concat") {
            concat.insert(l.second);
        }
    }

    Save save;
    bool exists = find_save(user, title, &save);
    if (exists) {
        std::string at = save_dir(kSaveRoot, save.id);
        /* Finish undoing a switch that was cut off. */
        if (!present(at + "/0") && present(at + "/_old") &&
            f_rename((at + "/_old").c_str(), (at + "/0").c_str() + 2) != FR_OK) {
            *error = "cannot recover the old save";
            return false;
        }
        std::vector<User> all;
        std::string ignored;
        users(&all, &ignored);
        fs::path folder = u8(backup_dir) /
                          u8(stamp() + " " + safe_name(nickname_of(all, user)) + " " +
                             folder_name(name, title));
        std::string where = str(unused(folder));
        if (!export_save(user, title, name, where, error)) {
            *error = "no backup of the old save, so nothing was changed: " + *error;
            return false;
        }
        if (backup) {
            *backup = where;
        }
    }

    /* The new copy is written while the old one still exists. */
    DWORD free_clusters = 0;
    FATFS *fat = nullptr;
    if (f_getfree("3:", &free_clusters, &fat) != FR_OK) {
        *error = "cannot read the user partition";
        return false;
    }
    uint64_t cluster = fat->csize * kSector, needed = 64;
    for (const auto &e : fs::recursive_directory_iterator(source)) {
        needed += e.is_regular_file() ? (e.file_size() + cluster - 1) / cluster : 1;
    }
    if (needed > free_clusters) {
        *error = "not enough free space in the user partition";
        return false;
    }

    return exists ? replace_save(save, source, concat, error)
                  : create_save(user, title, source, concat, error);
} catch (const std::exception &e) {
    *error = e.what();
    return false;
}

/* ---- Pending imports ---- */

namespace {

fs::path pending_dir(const std::string &image)
{
    return u8(image + ".pending");
}

} // namespace

bool stage(const std::string &image, const User &user, uint64_t title,
           const std::string &name, const std::string &dir, std::string *error)
try {
    if (!check_source(dir, title, error)) {
        return false;
    }
    std::string id = title_hex(title) + "-" + uid_hex(user.id);
    fs::path target = pending_dir(image) / id, temp = target;
    temp += ".new";
    fs::remove_all(temp);
    fs::create_directories(temp);
    fs::copy(u8(dir), temp / "data", fs::copy_options::recursive);
    std::ofstream out(temp / "request.ini", std::ios::binary);
    out << "user = " << uid_hex(user.id) << "\nnickname = " << user.nickname
        << "\ntitle = " << title_hex(title) << "\nname = " << name << "\n";
    out.close();
    if (!out) {
        *error = "cannot write the pending import";
        return false;
    }
    fs::remove_all(target);
    rename_dir(temp, target);
    return true;
} catch (const std::exception &e) {
    *error = e.what();
    return false;
}

std::vector<Pending> pending(const std::string &image)
{
    std::vector<Pending> out;
    std::error_code ec;
    for (fs::directory_iterator it(pending_dir(image), ec), end; !ec && it != end;
         it.increment(ec)) {
        auto lines = read_lines(it->path() / "request.ini");
        std::string user = value(lines, "user");
        if (it->path().extension() == ".new" || user.size() != 32) {
            continue;
        }
        Pending p;
        p.id = str(it->path().filename());
        for (int i = 0; i < 16; i++) {
            p.user[i] = (uint8_t)hex64(user.substr(2 * i, 2));
        }
        p.nickname = value(lines, "nickname");
        p.title = hex64(value(lines, "title"));
        p.name = value(lines, "name");
        std::ifstream error(it->path() / "error.txt", std::ios::binary);
        std::getline(error, p.error);
        out.push_back(p);
    }
    std::sort(out.begin(), out.end(),
              [](const Pending &a, const Pending &b) { return a.id < b.id; });
    return out;
}

bool cancel(const std::string &image, const std::string &id)
{
    std::error_code ec;
    bool removed = !id.empty() && id.find_first_of("/\\.") == std::string::npos &&
                   fs::remove_all(pending_dir(image) / id, ec) > 0 && !ec;
    fs::remove(pending_dir(image), ec); /* if empty */
    return removed;
}

int apply_pending(const std::string &image, const std::string &backup_dir,
                  std::vector<std::string> *log)
{
    int failures = 0;
    for (const Pending &p : pending(image)) {
        fs::path request = pending_dir(image) / p.id;
        std::string what = p.name + " for " + p.nickname, error, backup;
        Image nand;
        if (nand.open(image, true, &error) &&
            nand.import_save(p.user, p.title, p.name, str(request / "data"), backup_dir,
                             &error, &backup)) {
            nand.close();
            /* The request goes first: it must never be applied a second time. */
            std::error_code ec;
            fs::remove(request / "request.ini", ec);
            if (ec) {
                log->push_back("remove " + str(request) + " by hand: it was applied");
                failures++;
            }
            cancel(image, p.id);
            log->push_back("imported " + what +
                           (backup.empty() ? "" : "; the old save is in " + backup));
        } else {
            std::ofstream(request / "error.txt", std::ios::binary) << error << "\n";
            log->push_back("could not import " + what + ": " + error);
            failures++;
        }
    }
    return failures;
}

void fail_after_writes(long writes)
{
    g_fail_after = writes;
}

long write_count()
{
    return g_writes;
}

} // namespace saves
