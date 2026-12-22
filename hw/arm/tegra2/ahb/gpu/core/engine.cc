/*
 * Tegra X1 GM20B GPU core: engine classes.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#include "engine.h"

#include "channel.h"
#include "i2m.h"

namespace tegra_gpu {

const char *class_name(uint32_t class_id)
{
    switch (class_id) {
    case kClassTwod: return "2d";
    case kClassInlineToMemory: return "i2m";
    case kClassGpfifo: return "fifo";
    case kClassGpfifoAmpere: return "fifo-a";
    case kClassDma: return "dma";
    case kClassDmaAmpere: return "dma-a";
    case kClassThreed: return "3d";
    case kClassThreedAmpere: return "3d-a";
    case kClassCompute: return "compute";
    case kClassComputeAmpere: return "compute-a";
    default: return "?";
    }
}

namespace {

/* The class of which only the inline to memory methods are implemented. */
class InlineToMemoryEngine : public Engine {
public:
    InlineToMemoryEngine(Channel &channel, uint32_t class_id)
        : Engine(channel, class_id), i2m_(channel) {}

protected:
    void on_write(uint32_t method, uint32_t value) override
    {
        i2m_.write(*this, method, value);
    }

    size_t on_write_run(uint32_t method, const uint32_t *data, size_t count, bool increment,
                        uint32_t shadow_control) override
    {
        const size_t n = i2m_.run_length(method, count, increment);
        if (n) {
            store_run(method, data, n, increment, shadow_control);
            i2m_.load_run(data, n);
        }
        return n;
    }

    void save_private(SnapWriter &w) const override { i2m_.save(w); }
    bool load_private(SnapReader &r) override { return i2m_.load(r); }

private:
    InlineToMemory i2m_;
};

} // namespace

std::unique_ptr<Engine> make_engine(Channel &channel, uint32_t class_id)
{
    switch (class_id) {
    case kClassThreed:
    case kClassThreedAmpere:
        return make_threed_engine(channel, class_id);
    case kClassDma:
    case kClassDmaAmpere:
        return make_dma_engine(channel, class_id);
    case kClassCompute:
    case kClassComputeAmpere:
        return make_compute_engine(channel, class_id);
    case kClassInlineToMemory:
        return std::make_unique<InlineToMemoryEngine>(channel, class_id);
    default:
        return std::make_unique<Engine>(channel, class_id);
    }
}

} // namespace tegra_gpu
