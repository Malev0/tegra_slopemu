/*
 * Tegra X1 GM20B GPU core: engine classes.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#pragma once

#include <array>
#include <cstdint>
#include <memory>

#include "snapshot.h"

namespace tegra_gpu {

class Channel;

/* Object classes, as bound with SET_OBJECT. */
enum ClassId : uint32_t {
    kClassTwod = 0x902D,          /* FERMI_TWOD_A */
    kClassInlineToMemory = 0xA140, /* KEPLER_INLINE_TO_MEMORY_B */
    kClassGpfifo = 0xB06F,        /* MAXWELL_CHANNEL_GPFIFO_A */
    kClassDma = 0xB0B5,           /* MAXWELL_DMA_COPY_A */
    kClassThreed = 0xB197,        /* MAXWELL_B */
    kClassCompute = 0xB1C0,       /* MAXWELL_COMPUTE_B */
    kClassGpfifoAmpere = 0xC76F,  /* AMPERE_CHANNEL_GPFIFO_A */
    kClassDmaAmpere = 0xC7B5,     /* AMPERE_DMA_COPY_B */
    kClassThreedAmpere = 0xC797,  /* AMPERE_B */
    kClassComputeAmpere = 0xC7C0, /* AMPERE_COMPUTE_B */
};

const char *class_name(uint32_t class_id);

/* Engine methods are word offsets 0x60..0xdff, MME calls start at 0xe00. */
constexpr uint32_t kFirstEngineMethod = 0x60;
constexpr uint32_t kFirstMacroMethod = 0xe00;

using EngineRegs = std::array<uint32_t, kFirstMacroMethod>;

class Engine {
public:
    Engine(Channel &channel, uint32_t class_id) : channel_(channel), class_id_(class_id) {}
    virtual ~Engine() = default;

    uint32_t class_id() const { return class_id_; }

    /* How engine method writes use the shadow copy of the registers. */
    enum ShadowRamControl : uint32_t {
        kShadowTrack = 0,
        kShadowTrackWithFilter = 1,
        kShadowPassthrough = 2,
        kShadowReplay = 3,
    };

    /* @method is a word offset. */
    void write(uint32_t method, uint32_t value, uint32_t shadow_control)
    {
        if (shadow_control == kShadowTrack || shadow_control == kShadowTrackWithFilter) {
            shadow_[method] = value;
        } else if (shadow_control == kShadowReplay) {
            value = shadow_[method];
        }
        before_write(method, value);
        regs_[method] = value;
        on_write(method, value);
    }
    uint32_t reg(uint32_t method) const { return regs_[method]; }
    const EngineRegs &regs() const { return regs_; }

    /* A macro call has finished executing. */
    virtual void on_macro_done() {}
    /* Execute work held back for batching, before others look at memory. */
    virtual void flush_pending() {}
    /* A pushbuffer segment has been processed. */
    virtual void on_segment_end() {}

    /* Registers, shadow registers and the engine's private state. */
    void save_state(SnapWriter &w) const
    {
        w.u32s(regs_);
        w.u32s(shadow_);
        save_private(w);
    }
    bool load_state(SnapReader &r)
    {
        r.u32s(regs_);
        r.u32s(shadow_);
        return load_private(r) && r.ok();
    }

protected:
    /* Before @value is stored in the registers. */
    virtual void before_write(uint32_t method, uint32_t value) { (void)method; (void)value; }
    virtual void on_write(uint32_t method, uint32_t value) { (void)method; (void)value; }

    /* Private state beyond the registers. */
    virtual void save_private(SnapWriter &w) const { (void)w; }
    virtual bool load_private(SnapReader &r) { (void)r; return true; }

    void set_reg(uint32_t method, uint32_t value) { regs_[method] = value; }
    /* A reset value, in the registers and their shadow copy. */
    void set_default(uint32_t method, uint32_t value) { regs_[method] = shadow_[method] = value; }

    uint64_t reg64(uint32_t hi_method) const
    {
        return (uint64_t(regs_[hi_method]) << 32) | regs_[hi_method + 1];
    }

    Channel &channel_;

private:
    uint32_t class_id_;
    EngineRegs regs_{};
    EngineRegs shadow_{};
};

std::unique_ptr<Engine> make_engine(Channel &channel, uint32_t class_id);
std::unique_ptr<Engine> make_threed_engine(Channel &channel, uint32_t class_id);
std::unique_ptr<Engine> make_compute_engine(Channel &channel, uint32_t class_id);
std::unique_ptr<Engine> make_dma_engine(Channel &channel, uint32_t class_id);

} // namespace tegra_gpu
