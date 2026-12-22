/*
 * A file of checksummed records that outlives the emulator, for the shader
 * cache. See disk_cache.h.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#include "disk_cache.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace tegra_gpu {

namespace {

constexpr uint64_t kFileMagic = 0x4548434143533254ull;   /* "T2SCACHE" */
constexpr uint64_t kRecordMagic = 0x9a3c52454432c5d1ull; /* not text, unlikely in a payload */
constexpr size_t kMaxQueued = 128u << 20;
constexpr char kPrefix[] = "t239-shaders-";
constexpr char kSuffix[] = ".t239sc";

/* All fields are host endian: the file stays on the machine that wrote it. */
struct RecordHeader {
    uint64_t magic;
    uint32_t type;
    uint32_t size;
    uint64_t hash;
    uint64_t checksum; /* of the fields above and the payload */
};
static_assert(sizeof(RecordHeader) == 32);

uint64_t record_checksum(const RecordHeader &h, const uint8_t *payload)
{
    const uint64_t seed = disk_hash(&h, offsetof(RecordHeader, checksum));
    return disk_hash(payload, h.size, seed);
}

/* Whether @at, of @left bytes, starts an intact record. */
bool intact(const uint8_t *at, size_t left, RecordHeader &h)
{
    if (left < sizeof(h)) {
        return false;
    }
    std::memcpy(&h, at, sizeof(h));
    return h.magic == kRecordMagic && h.type < DiskCache::kMaxTypes &&
           h.size <= DiskCache::kMaxPayload && h.size <= left - sizeof(h) &&
           h.checksum == record_checksum(h, at + sizeof(h));
}

/* Whether @name is one the cache gives its files. */
bool is_cache_file(const std::string &name)
{
    const size_t prefix = sizeof(kPrefix) - 1, suffix = sizeof(kSuffix) - 1;
    if (name.size() != prefix + 16 + suffix || name.compare(0, prefix, kPrefix) ||
        name.compare(prefix + 16, suffix, kSuffix)) {
        return false;
    }
    return name.find_first_not_of("0123456789abcdef", prefix) == prefix + 16;
}

void trim_directory(const std::filesystem::path &dir, uint64_t max_bytes)
{
    namespace fs = std::filesystem;
    struct Old {
        fs::file_time_type time;
        uint64_t size;
        fs::path path;
    };
    std::vector<Old> files;
    uint64_t total = 0;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e;
        const std::u8string name = it->path().filename().u8string();
        if (!is_cache_file(std::string(name.begin(), name.end())) || !it->is_regular_file(e) ||
            it->is_symlink(e)) {
            continue;
        }
        const uint64_t size = it->file_size(e);
        const fs::file_time_type time = it->last_write_time(e);
        if (!e) {
            files.push_back({ time, size, it->path() });
            total += size;
        }
    }
    std::sort(files.begin(), files.end(),
              [](const Old &a, const Old &b) { return a.time < b.time; });
    for (const Old &f : files) {
        if (total <= max_bytes) {
            break;
        }
        std::error_code e;
        if (fs::remove(f.path, e)) {
            total -= f.size;
        }
    }
}

} // namespace

uint64_t disk_hash(const void *data, size_t len, uint64_t seed)
{
    constexpr uint64_t kA = 0x9e3779b97f4a7c15ull, kB = 0xc2b2ae3d27d4eb4full;
    const uint8_t *p = static_cast<const uint8_t *>(data);
    uint64_t h = seed ^ (uint64_t(len) * kA);
    const auto mix = [&](uint64_t word) {
        h ^= word * kB;
        h = ((h << 31) | (h >> 33)) * kA;
    };
    for (; len >= 8; p += 8, len -= 8) {
        uint64_t word;
        std::memcpy(&word, p, 8);
        mix(word);
    }
    if (len) {
        uint64_t word = 0;
        std::memcpy(&word, p, len);
        mix(word);
    }
    h ^= h >> 29;
    h *= kB;
    return h ^ (h >> 32);
}

/* A file with positional reads and writes, and a lock against other openers. */
class DiskCache::File {
public:
#ifdef _WIN32
    ~File()
    {
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
    }
    bool open(const std::filesystem::path &path)
    {
        handle_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        return handle_ != INVALID_HANDLE_VALUE;
    }
    uint64_t size() const
    {
        LARGE_INTEGER n;
        return GetFileSizeEx(handle_, &n) ? uint64_t(n.QuadPart) : 0;
    }
    bool read(uint64_t offset, void *buf, size_t len) const
    {
        OVERLAPPED o = at(offset);
        DWORD done = 0;
        return ReadFile(handle_, buf, DWORD(len), &done, &o) && done == len;
    }
    bool write(uint64_t offset, const void *buf, size_t len)
    {
        OVERLAPPED o = at(offset);
        DWORD done = 0;
        return WriteFile(handle_, buf, DWORD(len), &done, &o) && done == len;
    }
    bool truncate(uint64_t len)
    {
        LARGE_INTEGER n;
        n.QuadPart = LONGLONG(len);
        return SetFilePointerEx(handle_, n, nullptr, FILE_BEGIN) && SetEndOfFile(handle_);
    }
    /* Windows locks bar others from the bytes themselves: lock one far past the data. */
    bool lock()
    {
        OVERLAPPED o = at(kLockByte);
        return LockFileEx(handle_, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &o);
    }
    void unlock()
    {
        OVERLAPPED o = at(kLockByte);
        UnlockFileEx(handle_, 0, 1, 0, &o);
    }

private:
    static constexpr uint64_t kLockByte = 1ull << 62;
    static OVERLAPPED at(uint64_t offset)
    {
        OVERLAPPED o{};
        o.Offset = DWORD(offset);
        o.OffsetHigh = DWORD(offset >> 32);
        return o;
    }
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    ~File()
    {
        if (fd_ >= 0) {
            close(fd_);
        }
    }
    bool open(const std::filesystem::path &path)
    {
        fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        return fd_ >= 0;
    }
    uint64_t size() const
    {
        struct stat st;
        return fstat(fd_, &st) ? 0 : uint64_t(st.st_size);
    }
    bool read(uint64_t offset, void *buf, size_t len) const
    {
        return pread(fd_, buf, len, off_t(offset)) == ssize_t(len);
    }
    bool write(uint64_t offset, const void *buf, size_t len)
    {
        return pwrite(fd_, buf, len, off_t(offset)) == ssize_t(len);
    }
    bool truncate(uint64_t len) { return ftruncate(fd_, off_t(len)) == 0; }
    bool lock() { return flock(fd_, LOCK_EX) == 0; }
    void unlock() { flock(fd_, LOCK_UN); }

private:
    int fd_ = -1;
#endif
};

std::unique_ptr<DiskCache> DiskCache::open(const std::filesystem::path &dir,
                                           const std::string &identity, uint64_t max_bytes,
                                           std::string &error)
{
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        error = "cannot create the directory: " + ec.message();
        return nullptr;
    }
    trim_directory(dir, max_bytes);

    std::unique_ptr<DiskCache> c(new DiskCache());
    c->max_bytes_ = max_bytes;
    char name[64];
    snprintf(name, sizeof(name), "%s%016" PRIx64 "%s", kPrefix,
             disk_hash(identity.data(), identity.size(), kFormatVersion), kSuffix);
    c->path_ = dir / name;

    /* Magic, version, identity length, identity, checksum. */
    const uint32_t fields[2] = { kFormatVersion, uint32_t(identity.size()) };
    std::vector<uint8_t> &h = c->header_;
    h.resize(sizeof(kFileMagic) + sizeof(fields) + identity.size());
    std::memcpy(h.data(), &kFileMagic, sizeof(kFileMagic));
    std::memcpy(h.data() + sizeof(kFileMagic), fields, sizeof(fields));
    std::memcpy(h.data() + sizeof(kFileMagic) + sizeof(fields), identity.data(), identity.size());
    const uint64_t sum = disk_hash(h.data(), h.size());
    h.resize(h.size() + sizeof(sum));
    std::memcpy(h.data() + h.size() - sizeof(sum), &sum, sizeof(sum));

    c->file_ = std::make_unique<File>();
    if (!c->file_->open(c->path_) || !c->file_->lock()) {
        error = "cannot open or lock the file";
        return nullptr;
    }
    const bool ok = c->check_header();
    c->file_->unlock();
    if (!ok) {
        error = "cannot write the file";
        return nullptr;
    }
    c->scan();
    c->thread_ = std::thread(&DiskCache::writer, c.get());
    return c;
}

DiskCache::~DiskCache()
{
    if (thread_.joinable()) {
        {
            std::lock_guard lock(mutex_);
            quit_ = true;
        }
        cond_.notify_all();
        thread_.join();
    }
}

bool DiskCache::check_header()
{
    std::vector<uint8_t> have(header_.size());
    if (file_->size() >= have.size() && file_->read(0, have.data(), have.size()) &&
        have == header_) {
        return true;
    }
    return file_->truncate(0) && file_->write(0, header_.data(), header_.size());
}

uint64_t DiskCache::index_key(uint32_t type, uint64_t hash)
{
    return disk_hash(&hash, sizeof(hash), type);
}

/* Index the intact records. Runs before the writer thread exists. */
void DiskCache::scan()
{
    const uint64_t size = std::min<uint64_t>(file_->size(), max_bytes_);
    if (size <= header_.size()) {
        return;
    }
    std::vector<uint8_t> data;
    try {
        data.resize(size);
    } catch (const std::bad_alloc &) {
        return;
    }
    constexpr size_t kChunk = 1u << 24;
    for (uint64_t at = 0; at < size; at += kChunk) {
        if (!file_->read(at, data.data() + at, std::min<uint64_t>(kChunk, size - at))) {
            data.resize(at); /* shrunk under us */
            break;
        }
    }
    bool skipping = false;
    for (size_t at = header_.size(); at < data.size();) {
        RecordHeader h;
        if (!intact(data.data() + at, data.size() - at, h)) {
            damaged_ += !skipping;
            skipping = true;
            const auto next = std::search(
                data.begin() + at + 1, data.end(),
                reinterpret_cast<const uint8_t *>(&kRecordMagic),
                reinterpret_cast<const uint8_t *>(&kRecordMagic) + sizeof(kRecordMagic));
            at = size_t(next - data.begin());
            continue;
        }
        skipping = false;
        index_[index_key(h.type, h.hash)].push_back({ at, h.size });
        counts_[h.type]++;
        at += sizeof(h) + h.size;
    }
}

bool DiskCache::find(uint32_t type, uint64_t hash,
                     const std::function<bool(const std::vector<uint8_t> &)> &use)
{
    std::vector<Location> locations;
    {
        std::lock_guard lock(mutex_);
        auto it = index_.find(index_key(type, hash));
        if (it == index_.end()) {
            return false;
        }
        locations = it->second;
    }
    std::vector<uint8_t> record, payload;
    for (auto it = locations.rbegin(); it != locations.rend(); ++it) {
        record.resize(sizeof(RecordHeader) + it->size);
        RecordHeader h;
        /* Another emulator may have started the file over since it was indexed. */
        if (!file_->read(it->offset, record.data(), record.size()) ||
            !intact(record.data(), record.size(), h) || h.type != type || h.hash != hash ||
            h.size != it->size) {
            continue;
        }
        payload.assign(record.begin() + sizeof(h), record.end());
        if (use(payload)) {
            return true;
        }
    }
    return false;
}

void DiskCache::store(uint32_t type, uint64_t hash, std::vector<uint8_t> payload)
{
    if (type >= kMaxTypes || payload.size() > kMaxPayload) {
        return;
    }
    const uint64_t content = disk_hash(payload.data(), payload.size(), index_key(type, hash));
    {
        std::lock_guard lock(mutex_);
        /* A full queue means the disk cannot keep up: losing an entry is harmless. */
        if (queued_bytes_ + payload.size() > kMaxQueued || !stored_.insert(content).second) {
            return;
        }
        queued_bytes_ += payload.size();
        queue_.push_back({ type, hash, std::move(payload) });
    }
    cond_.notify_all();
}

void DiskCache::flush()
{
    std::unique_lock lock(mutex_);
    cond_.wait(lock, [&] { return queue_.empty() && !writing_; });
}

size_t DiskCache::entries(uint32_t type) const
{
    std::lock_guard lock(mutex_);
    return type < kMaxTypes ? counts_[type] : 0;
}

void DiskCache::writer()
{
    std::unique_lock lock(mutex_);
    for (;;) {
        cond_.wait(lock, [&] { return quit_ || !queue_.empty(); });
        if (queue_.empty()) {
            return;
        }
        const Record record = std::move(queue_.front());
        queue_.pop_front();
        queued_bytes_ -= record.payload.size();
        writing_ = true;
        lock.unlock();
        append(record);
        lock.lock();
        writing_ = false;
        cond_.notify_all();
    }
}

void DiskCache::append(const Record &record)
{
    RecordHeader h{ kRecordMagic, record.type, uint32_t(record.payload.size()), record.hash, 0 };
    h.checksum = record_checksum(h, record.payload.data());
    std::vector<uint8_t> bytes(sizeof(h) + record.payload.size());
    std::memcpy(bytes.data(), &h, sizeof(h));
    std::copy(record.payload.begin(), record.payload.end(), bytes.begin() + sizeof(h));
    if (header_.size() + bytes.size() > max_bytes_ || !file_->lock()) {
        return;
    }
    if (check_header()) {
        uint64_t end = file_->size();
        if (end + bytes.size() > max_bytes_ && file_->truncate(header_.size())) {
            /* Full: start over. */
            end = header_.size();
            std::lock_guard lock(mutex_);
            index_.clear();
            std::fill(std::begin(counts_), std::end(counts_), 0);
            stored_.clear();
        }
        if (end + bytes.size() <= max_bytes_ && file_->write(end, bytes.data(), bytes.size())) {
            std::lock_guard lock(mutex_);
            index_[index_key(h.type, h.hash)].push_back({ end, h.size });
            counts_[h.type]++;
        }
    }
    file_->unlock();
}

} // namespace tegra_gpu
