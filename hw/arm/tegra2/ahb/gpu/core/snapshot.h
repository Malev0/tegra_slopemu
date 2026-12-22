/*
 * Tegra X1 GM20B GPU core: byte stream used to save and load the core state.
 *
 * Little-endian, no framing beyond what the users write.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace tegra_gpu {

class SnapWriter {
public:
    void u8(uint8_t v) { buf_.push_back(v); }
    void boolean(bool v) { u8(v ? 1 : 0); }
    void u32(uint32_t v)
    {
        for (int i = 0; i < 4; i++) {
            buf_.push_back(uint8_t(v >> (8 * i)));
        }
    }
    void u64(uint64_t v)
    {
        u32(uint32_t(v));
        u32(uint32_t(v >> 32));
    }
    void u32s(const uint32_t *p, size_t n)
    {
        for (size_t i = 0; i < n; i++) {
            u32(p[i]);
        }
    }
    template <size_t N> void u32s(const std::array<uint32_t, N> &a) { u32s(a.data(), N); }
    /* Length-prefixed. */
    void vec32(const std::vector<uint32_t> &v)
    {
        u64(v.size());
        u32s(v.data(), v.size());
    }

    void bytes(const void *p, size_t n)
    {
        const uint8_t *b = static_cast<const uint8_t *>(p);
        buf_.insert(buf_.end(), b, b + n);
    }

    const std::vector<uint8_t> &data() const { return buf_; }
    std::vector<uint8_t> take() { return std::move(buf_); }

private:
    std::vector<uint8_t> buf_;
};

class SnapReader {
public:
    SnapReader(const uint8_t *p, size_t len) : p_(p), end_(p + len) {}

    /* False once a read went past the end or a size was implausible. */
    bool ok() const { return ok_; }
    void fail() { ok_ = false; }
    size_t left() const { return size_t(end_ - p_); }
    uint32_t version = 0; /* of the saved GPU state */

    uint8_t u8()
    {
        if (!need(1)) {
            return 0;
        }
        return *p_++;
    }
    bool boolean() { return u8() != 0; }
    uint32_t u32()
    {
        if (!need(4)) {
            return 0;
        }
        uint32_t v = 0;
        for (int i = 0; i < 4; i++) {
            v |= uint32_t(*p_++) << (8 * i);
        }
        return v;
    }
    uint64_t u64()
    {
        const uint64_t lo = u32();
        return lo | (uint64_t(u32()) << 32);
    }
    void u32s(uint32_t *p, size_t n)
    {
        for (size_t i = 0; i < n; i++) {
            p[i] = u32();
        }
    }
    template <size_t N> void u32s(std::array<uint32_t, N> &a) { u32s(a.data(), N); }
    /* At most @max_words entries. */
    void vec32(std::vector<uint32_t> &v, size_t max_words)
    {
        const uint64_t n = u64();
        v.clear();
        if (n > max_words || n * 4 > left()) {
            ok_ = false;
            return;
        }
        v.resize(n);
        u32s(v.data(), n);
    }
    bool bytes(void *out, size_t n)
    {
        if (!need(n)) {
            return false;
        }
        if (n) {
            std::memcpy(out, p_, n);
        }
        p_ += n;
        return true;
    }
    /* An element count that must fit @max and the bytes left (@min_bytes each). */
    size_t count(size_t max, size_t min_bytes = 1)
    {
        const uint64_t n = u64();
        if (n > max || n * min_bytes > left()) {
            ok_ = false;
            return 0;
        }
        return n;
    }

private:
    bool need(size_t n)
    {
        if (!ok_ || left() < n) {
            ok_ = false;
            return false;
        }
        return true;
    }

    const uint8_t *p_;
    const uint8_t *end_;
    bool ok_ = true;
};

} // namespace tegra_gpu
