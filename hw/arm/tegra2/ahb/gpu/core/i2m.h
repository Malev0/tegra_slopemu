/*
 * Tegra X1 GM20B GPU core: inline to memory transfers.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#pragma once

#include <cstdint>
#include <vector>

#include "snapshot.h"

namespace tegra_gpu {

class Channel;
class Engine;

/*
 * Data pushed inline in the command stream, written to memory. The
 * standalone class and the 3D and compute classes share these methods.
 */
class InlineToMemory {
public:
    enum : uint32_t {
        kLineLengthIn = 0x60,
        kLaunchDma = 0x6c,
        kLoadInlineData = 0x6d,
    };

    explicit InlineToMemory(Channel &channel) : channel_(channel) {}

    /* Handles @method of @engine, returns false if it is not an I2M method. */
    bool write(const Engine &engine, uint32_t method, uint32_t value);

    void save(SnapWriter &w) const;
    bool load(SnapReader &r);

private:
    void launch(const Engine &engine, uint32_t value);
    void finish();

    Channel &channel_;
    bool active_ = false;
    bool linear_ = false;
    uint64_t address_ = 0;
    uint32_t line_length_ = 0;
    uint32_t line_count_ = 0;
    uint32_t pitch_ = 0;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t block_height_log2_ = 0;
    uint32_t x_ = 0;
    uint32_t y_ = 0;
    std::vector<uint32_t> data_;
    size_t expected_words_ = 0;
};

} // namespace tegra_gpu
