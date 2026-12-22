/*
 * A file of checksummed records that outlives the emulator, for the shader
 * cache.
 *
 * Records are only ever appended, under a lock that other emulators take too.
 * A torn or damaged record is skipped: readers search for the next one. The
 * file is named after its identity (format, build, driver), so another build
 * or driver uses another file. Nothing but files of that name is ever removed.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace tegra_gpu {

/* For checksums and lookup keys. Not cryptographic. */
uint64_t disk_hash(const void *data, size_t len, uint64_t seed = 0);

class DiskCache {
public:
    static constexpr uint32_t kFormatVersion = 1;
    static constexpr size_t kMaxPayload = 64u << 20;
    static constexpr uint32_t kMaxTypes = 8;

    /*
     * Open or create the file for @identity in @dir and index its records.
     * If the cache files of @dir exceed @max_bytes, the oldest are removed.
     * Returns nullptr and sets @error if the file cannot be used.
     */
    static std::unique_ptr<DiskCache> open(const std::filesystem::path &dir,
                                           const std::string &identity, uint64_t max_bytes,
                                           std::string &error);
    /* Writes what is queued. */
    ~DiskCache();
    DiskCache(const DiskCache &) = delete;
    DiskCache &operator=(const DiskCache &) = delete;

    /*
     * Pass the records of @type and @hash, newest first, to @use until it
     * returns true. False if none did. Callable from any thread.
     */
    bool find(uint32_t type, uint64_t hash,
              const std::function<bool(const std::vector<uint8_t> &)> &use);
    /* Queue a record for the writer thread. */
    void store(uint32_t type, uint64_t hash, std::vector<uint8_t> payload);
    /* Wait until the queue is on disk. */
    void flush();

    /* Records indexed, of @type. */
    size_t entries(uint32_t type) const;
    /* Stretches of the file that were not intact records when it was opened. */
    size_t damaged() const { return damaged_; }
    const std::filesystem::path &path() const { return path_; }

private:
    class File;
    struct Location {
        uint64_t offset;
        uint32_t size; /* of the payload */
    };
    struct Record {
        uint32_t type;
        uint64_t hash;
        std::vector<uint8_t> payload;
    };

    DiskCache() = default;
    /* With the file locked: make it start with our header. */
    bool check_header();
    void scan();
    void append(const Record &record);
    void writer();
    static uint64_t index_key(uint32_t type, uint64_t hash);

    std::filesystem::path path_;
    std::vector<uint8_t> header_;
    uint64_t max_bytes_ = 0;
    std::unique_ptr<File> file_;
    size_t damaged_ = 0;

    mutable std::mutex mutex_; /* all below */
    std::condition_variable cond_;
    std::unordered_map<uint64_t, std::vector<Location>> index_;
    size_t counts_[kMaxTypes] = {};
    std::unordered_set<uint64_t> stored_; /* by this process, not to append twice */
    std::deque<Record> queue_;
    size_t queued_bytes_ = 0;
    bool writing_ = false;
    bool quit_ = false;
    std::thread thread_;
};

} // namespace tegra_gpu
