/*
 * Tegra X1 GM20B GPU core.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#pragma once

#include <cstdarg>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "channel.h"
#include "gpu_core.h"
#include "renderer.h"
#include "shader.h"
#include "snapshot.h"
#include "targets.h"

#ifdef TEGRA_GPU_HAVE_GL
#include "gl/thread.h"
#endif

namespace tegra_gpu {

class Core {
public:
    explicit Core(const TegraGpuHost &host) : host_(host), shaders_(*this), targets_(*this) {}
    ~Core();

    bool init_gl(const std::string &drm_device);
    /* Whether draws can be executed. */
    bool has_renderer() const { return renderer_ != nullptr; }
    /* Whether the active renderer consumes MSL instead of GLSL. */
    bool uses_msl() const { return uses_msl_; }
    /* Execute a draw on the renderer's thread; false if nothing was drawn. */
    bool draw(DrawInput &input);
    /* Run a compute dispatch on the renderer's thread; false if it did not run. */
    bool dispatch(ComputeInput &input);
    bool has_texture(uint64_t key, uint64_t seq) const
    {
        return renderer_ && renderer_->has_texture(key, seq);
    }
    ShaderCache &shaders() { return shaders_; }

    /* Render targets, run on the renderer's thread. */
    RenderTargetCache &targets() { return targets_; }
    bool supports_target(uint32_t format) const
    {
        return renderer_ && renderer_->supports_target(format);
    }
    void upload_target(uint64_t id, uint32_t format, const Surface &surface,
                       const std::vector<uint8_t> *raw);
    bool read_target(uint64_t id, const Surface &surface, std::vector<uint8_t> &raw);
    void clear_target(uint64_t id, const TargetClear &clear);
    bool clear_depth_target(const DepthClear &clear);
    void drop_target(uint64_t id);

    const TegraGpuHost &host() const { return host_; }
    bool trace() const { return trace_; }
    void set_trace(bool enable) { trace_ = enable; }

    void submit(const TegraGpuChannelDesc &desc, uint32_t get, uint32_t put);

    /* Channels and their engines; caches and renderer objects are not saved. */
    void save(SnapWriter &w) const;
    bool load(SnapReader &r);

    void syncpt_incr(uint32_t id)
    {
        targets_.flush();
        host_.syncpt_incr(host_.opaque, id);
    }
    uint64_t timestamp() const;

    void log(const char *fmt, ...) __attribute__((format(printf, 2, 3)));
    void vlog(const char *fmt, va_list ap) __attribute__((format(printf, 2, 0)));
    /* Like log(), but each distinct message is only logged once. */
    void log_once(const char *fmt, ...) __attribute__((format(printf, 2, 3)));

private:
    TegraGpuHost host_;
    bool trace_ = false;
    std::unordered_map<uint32_t, std::unique_ptr<Channel>> channels_;
    std::unordered_set<std::string> logged_;
    ShaderCache shaders_;
    RenderTargetCache targets_;
#ifdef TEGRA_GPU_HAVE_GL
    std::unique_ptr<gl::Thread> gl_;
#endif
    std::unique_ptr<Renderer> renderer_;
    bool uses_msl_ = false;
};

} // namespace tegra_gpu
