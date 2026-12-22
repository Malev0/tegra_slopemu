/*
 * Tegra X1 GM20B GPU core.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#pragma once

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "buffers.h"
#include "channel.h"
#include "disk_cache.h"
#include "gpu_core.h"
#include "images.h"
#include "renderer.h"
#include "shader.h"
#include "snapshot.h"
#include "targets.h"

#ifdef TEGRA_GPU_HAVE_GL
#include "gl/thread.h"
#endif

namespace tegra_gpu {

/* Cheap counters, printed once per second when T239_GPU_STATS=1. */
struct Stats {
    std::atomic<uint64_t> draws{ 0 };
    std::atomic<uint64_t> flushes{ 0 }; /* render targets written back */
    std::atomic<uint64_t> bytes_read_back{ 0 };
    std::atomic<uint64_t> bytes_uploaded{ 0 };
    std::atomic<uint64_t> gl_waits{ 0 }; /* synchronous hand-offs to the GL thread */
};

class Core {
public:
    explicit Core(const TegraGpuHost &host) : host_(host), shaders_(*this), targets_(*this), images_(*this),
                                               buffers_(*this), observer_(*this) {}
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
    /*
     * Whether draws and dispatches that write no guest memory can be queued
     * to the renderer's thread (T239_GPU_SYNC_GL=1 turns it off).
     */
    bool async_gl() const { return async_gl_; }
    /* Queue a draw/dispatch that owns everything it reads; it writes no memory. */
    void draw_queued(DrawInput &&input);
    void dispatch_queued(ComputeInput &&input);
    bool has_texture(uint64_t key, uint64_t seq) const
    {
        return renderer_ && renderer_->has_texture(key, seq);
    }
    ShaderCache &shaders() { return shaders_; }
    /* Where the shader cache goes unless T239_GPU_SHADER_CACHE says; before init_gl(). */
    void set_shader_cache_dir(const std::string &dir) { shader_cache_dir_ = dir; }

    /* Render targets, run on the renderer's thread. */
    RenderTargetCache &targets() { return targets_; }
    bool supports_target(uint32_t format) const
    {
        return renderer_ && renderer_->supports_target(format);
    }
    /* @raw, if not nullptr, may be moved from. */
    void upload_target(uint64_t id, uint32_t format, const Surface &surface,
                       std::vector<uint8_t> *raw);
    bool read_target(uint64_t id, const Surface &surface, std::vector<uint8_t> &raw);
    /* Copy target @id for the CPU to read, without waiting for the GPU; see Renderer. */
    bool start_copy(uint64_t id);
    const uint8_t *finish_copy();
    void clear_target(uint64_t id, const TargetClear &clear);
    bool clear_depth_target(const DepthClear &clear);
    void drop_target(uint64_t id);

    /* Images, for renderers that support them; else the targets above. */
    bool uses_images() const { return uses_images_; }
    ImageCache &images() { return images_; }
    void create_image(uint64_t id, const ImageDesc &desc);
    void upload_image(uint64_t id, ImageData &&data);
    bool read_image(uint64_t id, uint32_t level, uint32_t layer, std::vector<uint8_t> &raw);
    void clear_image(const ImageClear &clear);
    void copy_image(const ImageCopy &copy);
    bool start_image_copy(uint64_t id);
    void drop_image(uint64_t id);

    /* Buffers that stay on the renderer, see BufferCache. */
    BufferCache &buffers() { return buffers_; }
    void create_buffer(uint64_t id, uint64_t size);
    void commit_buffer(uint64_t id, uint64_t offset, uint64_t size);
    void upload_buffer(uint64_t id, uint64_t offset, std::vector<uint8_t> &&data);
    bool read_buffers(std::vector<BufferRead> &reads);
    void drop_buffer(uint64_t id);

    /* Write back what the renderer has and memory does not: all, or what others can see. */
    void flush_all()
    {
        targets_.flush();
        images_.flush();
        buffers_.flush();
    }
    void flush_host(const uint64_t *runs, size_t count)
    {
        targets_.flush();
        images_.flush_host(runs, count);
        buffers_.flush();
    }
    /* Memory may have changed since it was last looked at: at new submissions and after waits. */
    void memory_changed()
    {
        images_.next_epoch();
        buffers_.next_epoch();
    }
    void flush_visible()
    {
        targets_.flush_visible();
        images_.flush_visible();
        buffers_.flush();
    }

    const TegraGpuHost &host() const { return host_; }
    bool trace() const { return trace_; }
    void set_trace(bool enable) { trace_ = enable; }

    void submit(const TegraGpuChannelDesc &desc, uint32_t get, uint32_t put);

    /* Channels and their engines; caches and renderer objects are not saved. */
    void save(SnapWriter &w) const;
    bool load(SnapReader &r);

    Stats &stats() { return stats_; }

    void syncpt_incr(uint32_t id)
    {
        flush_visible();
        host_.syncpt_incr(host_.opaque, id);
    }
    uint64_t timestamp() const;

    void log(const char *fmt, ...) __attribute__((format(printf, 2, 3)));
    void vlog(const char *fmt, va_list ap) __attribute__((format(printf, 2, 0)));
    /* Like log(), but each distinct message is only logged once. */
    void log_once(const char *fmt, ...) __attribute__((format(printf, 2, 3)));

private:
    void print_stats();
    /* Tells both caches of accesses to memory. */
    struct Observer final : public MemoryObserver {
        explicit Observer(Core &core) : core(core) {}
        void on_access(GpuMemory &memory, uint64_t va, size_t len, bool is_write) override
        {
            core.images_.on_access(memory, va, len, is_write);
            core.buffers_.on_access(memory.pdb(), va, len, is_write);
        }
        void on_read_runs(GpuMemory &memory, const std::vector<uint64_t> &runs) override
        {
            core.images_.on_read_runs(memory, runs);
        }
        Core &core;
    };
    MemoryObserver *observer()
    {
        return uses_images_ ? static_cast<MemoryObserver *>(&observer_) : &targets_;
    }
    /* Run @job on the renderer's thread, now or later. */
    template <typename F> void on_renderer(F &&job, size_t bytes = 0);
    /* Wait until the renderer's thread has run everything queued. */
    void finish_gl();
#ifdef TEGRA_GPU_HAVE_GL
    /* Run on the GL thread and wait. */
    template <typename F> void gl_sync(F &&job)
    {
        stats_.gl_waits++;
        gl_->run(std::forward<F>(job));
    }
#endif

    TegraGpuHost host_;
    Stats stats_;
    bool stats_enabled_ = false;
    uint64_t stats_last_ns_ = 0;
    uint64_t stats_prev_[5] = {};
    bool trace_ = false;
    std::unordered_map<uint32_t, std::unique_ptr<Channel>> channels_;
    std::mutex log_mutex_; /* the renderer's thread logs too */
    std::unordered_set<std::string> logged_;
    bool async_gl_ = false;
    ShaderCache shaders_;
    std::string shader_cache_dir_;
    /* Used by shaders_ and renderer_. */
    std::unique_ptr<DiskCache> disk_cache_;
    void open_shader_cache();
    RenderTargetCache targets_;
    ImageCache images_;
    BufferCache buffers_;
    Observer observer_;
    bool uses_images_ = false;
#ifdef TEGRA_GPU_HAVE_GL
    std::unique_ptr<gl::Thread> gl_;
#endif
    std::unique_ptr<Renderer> renderer_;
    bool uses_msl_ = false;
};

} // namespace tegra_gpu
