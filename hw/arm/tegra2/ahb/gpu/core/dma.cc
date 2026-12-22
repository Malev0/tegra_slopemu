/*
 * Tegra X1 GM20B GPU core: copy engine (MAXWELL_DMA_COPY_A).
 *
 * Behaviour as in Ryujinx's Engine/Dma/DmaClass.cs (Copyright Ryujinx
 * Team and Contributors, MIT).
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#include <algorithm>
#include <cstring>

#include "channel.h"
#include "engine.h"
#include "surface.h"

namespace tegra_gpu {

namespace {

/* Word offsets. */
enum : uint32_t {
    kSemaphoreA = 0x90,
    kSemaphoreB = 0x91,
    kSemaphorePayload = 0x92,
    kLaunchDma = 0xc0,
    kOffsetInUpper = 0x100,
    kOffsetInLower = 0x101,
    kOffsetOutUpper = 0x102,
    kOffsetOutLower = 0x103,
    kPitchIn = 0x104,
    kPitchOut = 0x105,
    kLineLengthIn = 0x106,
    kLineCount = 0x107,
    kRemapConstA = 0x1c0,
    kRemapConstB = 0x1c1,
    kRemapComponents = 0x1c2,
    kDstBlockSize = 0x1c3, /* then width, height, depth, layer, origin */
    kSrcBlockSize = 0x1ca,
    /*
     * Pascal and later: the origins with 32 bits each. The older methods,
     * with 16, set the same ones.
     */
    kSrcOriginX = 0x1d1,
    kSrcOriginY = 0x1d2,
    kDstOriginX = 0x1d3,
    kDstOriginY = 0x1d4,
};

enum : uint32_t {
    kTexBlockSize = 0,
    kTexWidth = 1,
    kTexHeight = 2,
    kTexDepth = 3,
    kTexLayer = 4,
    kTexOrigin = 5,
};

/* LAUNCH_DMA fields. */
enum : uint32_t {
    kDataTransferMask = 0x3,
    kSrcPitch = 1u << 7,
    kDstPitch = 1u << 8,
    kMultiLine = 1u << 9,
    kRemap = 1u << 10,
};

enum RemapSource : uint32_t {
    kRemapSrcX = 0,
    kRemapSrcW = 3,
    kRemapConstAComp = 4,
    kRemapConstBComp = 5,
    kRemapNoWrite = 6,
};

class DmaEngine : public Engine {
public:
    DmaEngine(Channel &channel, uint32_t class_id) : Engine(channel, class_id) {}

protected:
    void on_write(uint32_t method, uint32_t value) override
    {
        if (method == kLaunchDma) {
            if (value & kDataTransferMask) {
                copy(value);
            }
            release_semaphore(value);
        } else if (method == kSrcBlockSize + kTexOrigin) {
            set_reg(kSrcOriginX, value & 0xffff);
            set_reg(kSrcOriginY, value >> 16);
        } else if (method == kDstBlockSize + kTexOrigin) {
            set_reg(kDstOriginX, value & 0xffff);
            set_reg(kDstOriginY, value >> 16);
        }
    }

private:
    struct Side {
        Surface surface;
        uint32_t x = 0; /* in elements */
        uint32_t y = 0;
    };

    /* One side of a 2D copy; @bpp is the element size. */
    Side side(bool pitch, uint64_t address, uint32_t pitch_reg, uint32_t tex, uint32_t bpp,
              uint32_t x_count) const
    {
        Side side;
        Surface &s = side.surface;
        s.address = address;
        s.bytes_per_pixel = bpp;
        if (pitch) {
            s.pitch_linear = true;
            s.pitch = reg(pitch_reg);
            s.width = std::max(s.pitch / bpp, x_count);
            s.height = reg(kLineCount);
        } else {
            s.width = reg(tex + kTexWidth);
            s.height = reg(tex + kTexHeight);
            s.block_height_log2 = (reg(tex + kTexBlockSize) >> 4) & 0xf;
            s.turing_color = channel_.turing_color(address);
            side.x = reg(tex == kSrcBlockSize ? kSrcOriginX : kDstOriginX);
            side.y = reg(tex == kSrcBlockSize ? kSrcOriginY : kDstOriginY);
        }
        return side;
    }

    void copy(uint32_t launch)
    {
        const bool remap = launch & kRemap;
        const uint32_t remap_cfg = reg(kRemapComponents);
        const uint32_t comp_size = ((remap_cfg >> 16) & 3) + 1;
        const uint32_t src_comps = ((remap_cfg >> 20) & 3) + 1;
        const uint32_t dst_comps = ((remap_cfg >> 24) & 3) + 1;
        const uint32_t src_bpp = remap ? src_comps * comp_size : 1;
        const uint32_t dst_bpp = remap ? dst_comps * comp_size : 1;

        const uint64_t src_va = reg64(kOffsetInUpper);
        const uint64_t dst_va = reg64(kOffsetOutUpper);
        const uint32_t x_count = reg(kLineLengthIn);
        const bool multi_line = launch & kMultiLine;
        const uint32_t y_count = multi_line ? reg(kLineCount) : 1;
        if (x_count == 0 || y_count == 0) {
            return;
        }

        channel_.trace("dma: copy 0x%llx -> 0x%llx, %ux%u, launch 0x%x remap 0x%x",
                       (unsigned long long)src_va, (unsigned long long)dst_va, x_count, y_count,
                       launch, remap ? remap_cfg : 0);

        if (!multi_line && !remap) {
            copy_linear(src_va, dst_va, x_count);
            return;
        }

        Side src, dst;
        if (multi_line) {
            src = side(launch & kSrcPitch, src_va, kPitchIn, kSrcBlockSize, src_bpp, x_count);
            dst = side(launch & kDstPitch, dst_va, kPitchOut, kDstBlockSize, dst_bpp, x_count);
        } else {
            src = side(true, src_va, 0, 0, src_bpp, x_count);
            dst = side(true, dst_va, 0, 0, dst_bpp, x_count);
            src.surface.pitch = x_count * src_bpp;
            dst.surface.pitch = x_count * dst_bpp;
            src.surface.width = dst.surface.width = x_count;
            src.surface.height = dst.surface.height = 1;
        }
        if (int32_t(src.surface.pitch) < 0 || int32_t(dst.surface.pitch) < 0) {
            channel_.log_unimp("dma: copy with a negative pitch");
            return;
        }
        if ((!src.surface.pitch_linear && src.x + x_count > src.surface.width) ||
            (!dst.surface.pitch_linear && dst.x + x_count > dst.surface.width)) {
            channel_.log_unimp("dma: copy past a block linear surface width");
            return;
        }

        /* A remap that reads no source component does not need the source. */
        bool needs_src = !remap;
        bool writes_all = true;
        for (uint32_t c = 0; c < dst_comps && remap; c++) {
            const uint32_t sel = (remap_cfg >> (4 * c)) & 7;
            needs_src |= sel <= kRemapSrcW;
            writes_all &= sel != kRemapNoWrite;
        }

        SurfaceWindow sw, dw;
        const bool dst_whole = dst.surface.pitch_linear && dst.x == 0 && writes_all &&
                               x_count * dst_bpp == dst.surface.pitch;
        if ((needs_src && !sw.load(channel_.memory(), src.surface, (src.x + x_count) * src_bpp,
                                   src.y, src.y + y_count)) ||
            !dw.load(channel_.memory(), dst.surface, (dst.x + x_count) * dst_bpp, dst.y,
                     dst.y + y_count, !dst_whole)) {
            channel_.log_unimp("dma: cannot access copy 0x%llx -> 0x%llx",
                               (unsigned long long)src_va, (unsigned long long)dst_va);
            return;
        }

        if (!remap) {
            /* Bytes, in runs that are contiguous on both sides. */
            for (uint32_t y = 0; y < y_count; y++) {
                for (uint32_t x = 0; x < x_count;) {
                    const uint32_t n = std::min({ src.surface.run_bytes(src.x + x),
                                                  dst.surface.run_bytes(dst.x + x), x_count - x });
                    uint8_t *s = sw.at(src.x + x, src.y + y);
                    uint8_t *d = dw.at(dst.x + x, dst.y + y);
                    if (!s || !d) {
                        break;
                    }
                    std::memcpy(d, s, n);
                    x += n;
                }
            }
        } else {
            const uint32_t consts[2] = { reg(kRemapConstA), reg(kRemapConstB) };
            for (uint32_t y = 0; y < y_count; y++) {
                for (uint32_t x = 0; x < x_count; x++) {
                    const uint8_t *s = needs_src ? sw.at((src.x + x) * src_bpp, src.y + y)
                                                 : nullptr;
                    uint8_t *d = dw.at((dst.x + x) * dst_bpp, dst.y + y);
                    if ((needs_src && !s) || !d) {
                        break;
                    }
                    for (uint32_t c = 0; c < dst_comps; c++) {
                        const uint32_t sel = (remap_cfg >> (4 * c)) & 7;
                        const uint8_t *from;
                        if (sel <= kRemapSrcW) {
                            if (sel >= src_comps) {
                                continue;
                            }
                            from = s + sel * comp_size;
                        } else if (sel == kRemapConstAComp || sel == kRemapConstBComp) {
                            from = reinterpret_cast<const uint8_t *>(&consts[sel - kRemapConstAComp]);
                        } else {
                            continue;
                        }
                        std::memcpy(d + c * comp_size, from, std::min(comp_size, 4u));
                    }
                }
            }
        }
        dw.store(channel_.memory());
    }

    void copy_linear(uint64_t src_va, uint64_t dst_va, uint64_t len)
    {
        /* TODO: pitch/block linear conversion by page kind, as Ryujinx does. */
        std::vector<uint8_t> buf(std::min<uint64_t>(len, 1u << 20));
        for (uint64_t off = 0; off < len; off += buf.size()) {
            const uint64_t n = std::min<uint64_t>(buf.size(), len - off);
            if (!channel_.memory().read(src_va + off, buf.data(), n) ||
                !channel_.memory().write(dst_va + off, buf.data(), n)) {
                channel_.log_unimp("dma: cannot access copy 0x%llx -> 0x%llx",
                                   (unsigned long long)src_va, (unsigned long long)dst_va);
                return;
            }
        }
    }

    void release_semaphore(uint32_t launch)
    {
        const uint32_t type = (launch >> 3) & 3;
        const uint64_t va = reg64(kSemaphoreA);
        const uint32_t payload = reg(kSemaphorePayload);
        if (type == 1) {
            channel_.release_write(va, &payload, sizeof(payload));
        } else if (type == 2) {
            const uint64_t report[2] = { payload, channel_.timestamp() };
            channel_.release_write(va, report, sizeof(report));
        }
    }
};

} // namespace

std::unique_ptr<Engine> make_dma_engine(Channel &channel, uint32_t class_id)
{
    return std::make_unique<DmaEngine>(channel, class_id);
}

} // namespace tegra_gpu
