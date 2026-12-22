/*
 * Tegra X1 GM20B GPU core.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#include "core.h"
#include "shader_store.h"

#ifdef TEGRA_GPU_HAVE_GL
#include "gl/renderer.h"
#endif
#ifdef TEGRA_GPU_HAVE_METAL
#include "metal/renderer.h"
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <vector>

/* From glib, which the QEMU binary links; the core includes no QEMU headers. */
extern "C" void *g_malloc(size_t n_bytes);

namespace tegra_gpu {

namespace {

/* Cores that exist, for tegra_gpu_flush_all() from other devices' threads. */
std::mutex g_cores_mutex;
std::vector<Core *> g_cores;

} // namespace

void Core::submit(const TegraGpuChannelDesc &desc, uint32_t get, uint32_t put)
{
    auto &channel = channels_[desc.id];
    if (!channel || channel->memory().pdb() != desc.pdb ||
        channel->memory().big_page_64k() != desc.big_page_64k ||
        channel->memory().arch() != desc.arch) {
        /* New channel, or the channel was bound to another address space. */
        if (channel) {
            targets_.forget(channel->memory());
            images_.forget(channel->memory());
            buffers_.forget(channel->memory().pdb());
        }
        channel = std::make_unique<Channel>(*this, desc.id, desc.pdb, desc.big_page_64k,
                                           desc.arch);
        channel->memory().set_observer(observer());
    }
    memory_changed();
    channel->submit(desc.gpfifo_base, desc.gpfifo_entries, get, put);
    flush_visible();
    print_stats();
    if (renderer_) {
#ifdef TEGRA_GPU_HAVE_GL
        if (gl_) {
            auto job = [this] {
                renderer_->flush();
                if (renderer_->capturing()) {
                    renderer_->end_capture();
                }
            };
            if (async_gl_) {
                gl_->post(job);
            } else {
                gl_sync(job);
            }
            return;
        }
#endif
        renderer_->flush();
    }
}

void Core::print_stats()
{
    if (!stats_enabled_) {
        return;
    }
    const uint64_t now = timestamp();
    if (now - stats_last_ns_ < 1000000000ull) {
        return;
    }
    const uint64_t cur[5] = { stats_.draws, stats_.flushes, stats_.bytes_read_back,
                              stats_.bytes_uploaded, stats_.gl_waits };
    log("gpu: stats/s: draws %llu flushes %llu read back %llu KiB uploaded %llu KiB gl waits %llu",
        (unsigned long long)(cur[0] - stats_prev_[0]), (unsigned long long)(cur[1] - stats_prev_[1]),
        (unsigned long long)((cur[2] - stats_prev_[2]) >> 10),
        (unsigned long long)((cur[3] - stats_prev_[3]) >> 10),
        (unsigned long long)(cur[4] - stats_prev_[4]));
    std::copy(cur, cur + 5, stats_prev_);
    stats_last_ns_ = now;
}

namespace {
/* 2: 32 constant buffers per stage instead of 18 */
constexpr uint32_t kSnapshotVersion = 2;
}

void Core::save(SnapWriter &w) const
{
    /* Render targets were written to memory by the caller, see tegra_gpu_core_save(). */
    w.u32(kSnapshotVersion);
    w.u64(channels_.size());
    for (const auto &[id, channel] : channels_) {
        w.u32(id);
        w.u64(channel->memory().pdb());
        w.boolean(channel->memory().big_page_64k());
        w.u32(channel->memory().arch());
        channel->save(w);
    }
}

bool Core::load(SnapReader &r)
{
    r.version = r.u32();
    if (r.version < 1 || r.version > kSnapshotVersion) {
        return false;
    }
    std::unordered_map<uint32_t, std::unique_ptr<Channel>> loaded;
    const size_t n = r.count(1024, 17);
    for (size_t i = 0; i < n; i++) {
        const uint32_t id = r.u32();
        const uint64_t pdb = r.u64();
        const bool big_page_64k = r.boolean();
        const uint32_t arch = r.u32();
        if (!r.ok()) {
            return false;
        }
        auto channel = std::make_unique<Channel>(*this, id, pdb, big_page_64k, arch);
        if (!channel->load(r)) {
            return false;
        }
        loaded[id] = std::move(channel);
    }
    if (!r.ok()) {
        return false;
    }
    /* Memory was replaced: whatever the renderer holds is stale. */
    finish_gl(); /* queued draws use the shaders cleared below */
    targets_.reset();
    images_.reset();
    buffers_.reset();
    channels_ = std::move(loaded);
    for (auto &[id, channel] : channels_) {
        channel->memory().set_observer(observer());
    }
    shaders_.clear();
    return true;
}

bool Core::init_gl(const std::string &drm_device)
{
    const char *stats = std::getenv("T239_GPU_STATS");
    stats_enabled_ = stats && *stats && *stats != '0';
    const char *sync = std::getenv("T239_GPU_SYNC_GL");
    async_gl_ = !(sync && *sync && *sync != '0');
#ifdef TEGRA_GPU_HAVE_METAL
    (void)drm_device;
    std::string metal_error;
    renderer_ = metal::make_renderer(*this, metal_error);
    if (renderer_) {
        uses_msl_ = true;
        return true;
    }
    log("gpu: no Metal renderer: %s", metal_error.c_str());
#endif
#ifdef TEGRA_GPU_HAVE_GL
    std::string error;
    gl_ = gl::Thread::create(drm_device, error);
    if (!gl_) {
        log("gpu: no OpenGL renderer: %s", error.c_str());
        return false;
    }
    log("gpu: renderer %s", gl_->description().c_str());
    gl_sync([this] { renderer_ = gl::make_renderer(*this); });
    uses_images_ = renderer_->supports_images();
    {
        const char *env = std::getenv("T239_GPU_BUFFER_CACHE"); /* 0 turns it off */
        bool supported = false;
        gl_sync([&] { supported = uses_images_ && renderer_->supports_buffers(); });
        buffers_.enable(supported && !(env && std::string(env) == "0"));
    }
    uses_msl_ = false;
    open_shader_cache();
    return true;
#else
    (void)drm_device;
#ifndef TEGRA_GPU_HAVE_METAL
    log("gpu: no host renderer: built without OpenGL or Metal");
#endif
    return false;
#endif
}

/* The disk cache of translations and host programs; T239_GPU_SHADER_CACHE=0 turns it off. */
void Core::open_shader_cache()
{
    constexpr uint64_t kMaxBytes = 1ull << 30;
    const char *env = std::getenv("T239_GPU_SHADER_CACHE");
    if (env && std::string(env) == "0") {
        return;
    }
    std::filesystem::path dir;
    if (env && *env) {
        dir = env;
    } else {
        /* From glib, which gives UTF-8. */
        dir = std::filesystem::path(
            std::u8string(shader_cache_dir_.begin(), shader_cache_dir_.end()));
    }
    std::string driver;
    gl_sync([&] { driver = renderer_->driver_identity(); });
    if (dir.empty() || driver.empty()) {
        return;
    }
    std::string error;
    disk_cache_ = DiskCache::open(dir, shader_cache_identity(driver), kMaxBytes, error);
    if (!disk_cache_) {
        log("gpu: no shader cache: %s", error.c_str());
        return;
    }
    const std::u8string path = disk_cache_->path().u8string();
    const auto count = [&](uint32_t type) { return unsigned(disk_cache_->entries(type)); };
    log("gpu: shader cache: %u graphics and %u compute translations, %u programs "
        "(%u damaged) in %s",
        count(kRecordGraphics), count(kRecordCompute), count(kRecordProgram),
        unsigned(disk_cache_->damaged()), reinterpret_cast<const char *>(path.c_str()));
    shaders_.set_disk_cache(disk_cache_.get());
    gl_sync([this] { renderer_->set_disk_cache(disk_cache_.get()); });
}

Core::~Core()
{
    flush_all();
#ifdef TEGRA_GPU_HAVE_GL
    if (gl_) {
        gl_sync([this] { renderer_.reset(); });
    }
#endif
    renderer_.reset();
}

bool Core::draw(DrawInput &input)
{
    if (!renderer_) {
        return false;
    }
    stats_.draws++;
#ifdef TEGRA_GPU_HAVE_GL
    if (gl_) {
        bool drawn = false;
        gl_sync([&] { drawn = renderer_->draw(input); });
        return drawn;
    }
#endif
    return renderer_->draw(input);
}

void Core::finish_gl()
{
#ifdef TEGRA_GPU_HAVE_GL
    if (gl_) {
        gl_sync([] {});
    }
#endif
}

static size_t input_bytes(const DrawInput &in)
{
    size_t n = in.indices.size();
    for (const auto &s : in.streams) {
        n += s.data.size();
    }
    for (const auto &u : in.uniform_buffers) {
        n += u.size();
    }
    for (const auto &t : in.textures) {
        n += t.data.size();
    }
    for (const auto &t : in.bound_textures) {
        n += t.buffer.size();
    }
    for (const auto &b : in.storage_buffers) {
        n += b.data.size();
    }
    return n;
}

void Core::draw_queued(DrawInput &&input)
{
    stats_.draws++;
#ifdef TEGRA_GPU_HAVE_GL
    if (gl_ && renderer_) {
        const size_t bytes = input_bytes(input);
        auto owned = std::make_shared<DrawInput>(std::move(input));
        gl_->post([this, owned] { renderer_->draw(*owned); }, bytes);
        return;
    }
#endif
    if (renderer_) {
        renderer_->draw(input);
    }
}

void Core::dispatch_queued(ComputeInput &&input)
{
#ifdef TEGRA_GPU_HAVE_GL
    if (gl_ && renderer_) {
        size_t bytes = 0;
        for (const auto &u : input.uniform_buffers) {
            bytes += u.size();
        }
        for (const auto &b : input.storage_buffers) {
            bytes += b.data.size();
        }
        auto owned = std::make_shared<ComputeInput>(std::move(input));
        gl_->post([this, owned] { renderer_->dispatch(*owned); }, bytes);
        return;
    }
#endif
    if (renderer_) {
        renderer_->dispatch(input);
    }
}

bool Core::dispatch(ComputeInput &input)
{
    if (!renderer_) {
        return false;
    }
#ifdef TEGRA_GPU_HAVE_GL
    if (gl_) {
        bool ran = false;
        gl_sync([&] { ran = renderer_->dispatch(input); });
        return ran;
    }
#endif
    return renderer_->dispatch(input);
}

/* Without a renderer there are no targets: supports_target() is false. */
void Core::upload_target(uint64_t id, uint32_t format, const Surface &surface,
                         std::vector<uint8_t> *raw)
{
    if (!renderer_) {
        return;
    }
    if (raw) {
        stats_.bytes_uploaded += raw->size();
    }
#ifdef TEGRA_GPU_HAVE_GL
    if (gl_) {
        if (async_gl_) {
            auto data = raw ? std::make_shared<std::vector<uint8_t>>(std::move(*raw)) : nullptr;
            const size_t bytes = data ? data->size() : 0;
            gl_->post([this, id, format, surface, data] {
                renderer_->upload_target(id, format, surface, data.get());
            }, bytes);
        } else {
            gl_sync([&] { renderer_->upload_target(id, format, surface, raw); });
        }
        return;
    }
#endif
    renderer_->upload_target(id, format, surface, raw);
}

bool Core::read_target(uint64_t id, const Surface &surface, std::vector<uint8_t> &raw)
{
    if (!renderer_) {
        return false;
    }
#ifdef TEGRA_GPU_HAVE_GL
    if (gl_) {
        bool ok = false;
        gl_sync([&] { ok = renderer_->read_target(id, surface, raw); });
        stats_.bytes_read_back += ok ? raw.size() : 0;
        return ok;
    }
#endif
    const bool ok = renderer_->read_target(id, surface, raw);
    stats_.bytes_read_back += ok ? raw.size() : 0;
    return ok;
}

bool Core::start_copy(uint64_t id)
{
#ifdef TEGRA_GPU_HAVE_GL
    if (gl_) {
        gl_->post([this, id] { renderer_->start_copy(id); });
        return true;
    }
#endif
    return false;
}

const uint8_t *Core::finish_copy()
{
    const uint8_t *data = nullptr;
#ifdef TEGRA_GPU_HAVE_GL
    /* Poll, so that the GL thread goes on with the guest's work meanwhile. */
    for (int tries = 0; tries < 500; tries++) {
        bool pending = false;
        gl_->run([&] { data = renderer_->finish_copy(pending); });
        if (!pending) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
#endif
    return data;
}

void Core::clear_target(uint64_t id, const TargetClear &clear)
{
    if (!renderer_) {
        return;
    }
#ifdef TEGRA_GPU_HAVE_GL
    if (gl_) {
        if (async_gl_) {
            gl_->post([this, id, clear] { renderer_->clear_target(id, clear); });
        } else {
            gl_sync([&] { renderer_->clear_target(id, clear); });
        }
        return;
    }
#endif
    renderer_->clear_target(id, clear);
}

bool Core::clear_depth_target(const DepthClear &clear)
{
    if (!renderer_) {
        return false;
    }
#ifdef TEGRA_GPU_HAVE_GL
    if (gl_) {
        if (!renderer_->supports_depth_clear()) {
            return false;
        }
        bool ok = false;
        gl_sync([&] { ok = renderer_->clear_depth_target(clear); });
        return ok;
    }
#endif
    return renderer_->clear_depth_target(clear);
}

void Core::drop_target(uint64_t id)
{
    if (!renderer_) {
        return;
    }
#ifdef TEGRA_GPU_HAVE_GL
    if (gl_) {
        if (async_gl_) {
            gl_->post([this, id] { renderer_->drop_target(id); });
        } else {
            gl_sync([&] { renderer_->drop_target(id); });
        }
        return;
    }
#endif
    renderer_->drop_target(id);
}

template <typename F> void Core::on_renderer(F &&job, size_t bytes)
{
    if (!renderer_) {
        return;
    }
#ifdef TEGRA_GPU_HAVE_GL
    if (gl_) {
        if (async_gl_) {
            gl_->post(std::forward<F>(job), bytes);
        } else {
            gl_sync(job);
        }
        return;
    }
#endif
    job();
}

void Core::create_image(uint64_t id, const ImageDesc &desc)
{
    on_renderer([this, id, desc] { renderer_->create_image(id, desc); });
}

void Core::upload_image(uint64_t id, ImageData &&data)
{
    const size_t bytes = data.bytes.size();
    stats_.bytes_uploaded += bytes;
    auto owned = std::make_shared<ImageData>(std::move(data));
    on_renderer([this, id, owned] { renderer_->upload_image(id, *owned); }, bytes);
}

bool Core::read_image(uint64_t id, uint32_t level, uint32_t layer, std::vector<uint8_t> &raw)
{
    bool ok = false;
#ifdef TEGRA_GPU_HAVE_GL
    if (gl_) {
        gl_sync([&] { ok = renderer_->read_image(id, level, layer, raw); });
    }
#endif
    stats_.bytes_read_back += ok ? raw.size() : 0;
    return ok;
}

void Core::clear_image(const ImageClear &clear)
{
    on_renderer([this, clear] { renderer_->clear_image(clear); });
}

void Core::copy_image(const ImageCopy &copy)
{
    on_renderer([this, copy] { renderer_->copy_image(copy); });
}

void Core::create_buffer(uint64_t id, uint64_t size)
{
    on_renderer([this, id, size] { renderer_->create_buffer(id, size); });
}

void Core::commit_buffer(uint64_t id, uint64_t offset, uint64_t size)
{
    on_renderer([this, id, offset, size] { renderer_->commit_buffer(id, offset, size); });
}

void Core::upload_buffer(uint64_t id, uint64_t offset, std::vector<uint8_t> &&data)
{
    const size_t bytes = data.size();
    stats_.bytes_uploaded += bytes;
    auto owned = std::make_shared<std::vector<uint8_t>>(std::move(data));
    on_renderer([this, id, offset, owned] { renderer_->upload_buffer(id, offset, *owned); },
                bytes);
}

bool Core::read_buffers(std::vector<BufferRead> &reads)
{
    bool ok = false;
#ifdef TEGRA_GPU_HAVE_GL
    if (gl_) {
        gl_sync([&] { ok = renderer_->read_buffers(reads); });
    }
#endif
    for (const BufferRead &r : reads) {
        stats_.bytes_read_back += r.data.size();
    }
    return ok;
}

void Core::drop_buffer(uint64_t id)
{
    on_renderer([this, id] { renderer_->drop_buffer(id); });
}

bool Core::start_image_copy(uint64_t id)
{
#ifdef TEGRA_GPU_HAVE_GL
    if (gl_) {
        gl_->post([this, id] { renderer_->start_image_copy(id); });
        return true;
    }
#endif
    return false;
}

void Core::drop_image(uint64_t id)
{
    on_renderer([this, id] { renderer_->drop_image(id); });
}

uint64_t Core::timestamp() const
{
    if (host_.time_ns) {
        return host_.time_ns(host_.opaque);
    }
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

void Core::vlog(const char *fmt, va_list ap)
{
    char buf[512];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    host_.log(host_.opaque, buf);
}

void Core::log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vlog(fmt, ap);
    va_end(ap);
}

void Core::log_once(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::lock_guard lock(log_mutex_);
    if (logged_.insert(buf).second) {
        host_.log(host_.opaque, buf);
    }
}

} // namespace tegra_gpu

using tegra_gpu::Core;

struct TegraGpuCore {
    Core core;
};

extern "C" {

TegraGpuCore *tegra_gpu_core_new(const TegraGpuHost *host)
{
    auto *c = new TegraGpuCore{ Core(*host) };
    std::lock_guard lock(tegra_gpu::g_cores_mutex);
    tegra_gpu::g_cores.push_back(&c->core);
    return c;
}

void tegra_gpu_core_free(TegraGpuCore *core)
{
    {
        std::lock_guard lock(tegra_gpu::g_cores_mutex);
        std::erase(tegra_gpu::g_cores, &core->core);
    }
    delete core;
}

void tegra_gpu_flush_all(void)
{
    /* The core is not freed while this runs: devices live as long as the machine. */
    std::vector<Core *> cores;
    {
        std::lock_guard lock(tegra_gpu::g_cores_mutex);
        cores = tegra_gpu::g_cores;
    }
    for (Core *c : cores) {
        c->flush_all();
    }
}

void tegra_gpu_flush_host(const uint64_t *runs, size_t count)
{
    std::vector<Core *> cores;
    {
        std::lock_guard lock(tegra_gpu::g_cores_mutex);
        cores = tegra_gpu::g_cores;
    }
    for (Core *c : cores) {
        c->flush_host(runs, count);
    }
}

bool tegra_gpu_core_init_gl(TegraGpuCore *core, const char *drm_device)
{
    return core->core.init_gl(drm_device ? drm_device : "");
}

const uint8_t *tegra_gpu_read_surface(const void *host, uint32_t row_bytes, uint32_t height,
                                      uint32_t block_height_log2, uint32_t *stride)
{
    std::vector<Core *> cores;
    {
        std::lock_guard lock(tegra_gpu::g_cores_mutex);
        cores = tegra_gpu::g_cores;
    }
    for (Core *c : cores) {
        if (c->uses_images()
                ? c->images().start_copy(host, row_bytes, height, block_height_log2, *stride)
                : c->targets().start_copy(host, row_bytes, height, block_height_log2, *stride)) {
            return c->finish_copy();
        }
    }
    return nullptr;
}

void tegra_gpu_core_set_shader_cache_dir(TegraGpuCore *core, const char *dir)
{
    core->core.set_shader_cache_dir(dir ? dir : "");
}

void tegra_gpu_core_set_shader_dump_dir(TegraGpuCore *core, const char *dir)
{
    core->core.shaders().set_dump_dir(dir ? dir : "");
}

void tegra_gpu_core_set_trace(TegraGpuCore *core, bool enable)
{
    core->core.set_trace(enable);
}

bool tegra_gpu_core_translate_ga10b(TegraGpuCore *core, uint64_t pdb, uint64_t va,
                                    bool is_write, uint64_t *pa)
{
    tegra_gpu::GpuMemory memory(core->core.host(), pdb, true, TEGRA_GPU_ARCH_GA10B);
    uint64_t page_left;
    auto physical = memory.translate(va, is_write, page_left);

    if (!physical) {
        return false;
    }
    *pa = *physical;
    return true;
}

void tegra_gpu_core_submit(TegraGpuCore *core, const TegraGpuChannelDesc *desc,
                           uint32_t get, uint32_t put)
{
    core->core.submit(*desc, get, put);
}

size_t tegra_gpu_core_save(TegraGpuCore *core, uint8_t **out)
{
    tegra_gpu::SnapWriter w;
    /* Lazily written render targets are not part of the saved state. */
    core->core.flush_all();
    core->core.save(w);
    const size_t len = w.data().size();
    uint8_t *buf = static_cast<uint8_t *>(g_malloc(len));
    memcpy(buf, w.data().data(), len);
    *out = buf;
    return len;
}

bool tegra_gpu_core_load(TegraGpuCore *core, const uint8_t *buf, size_t len)
{
    tegra_gpu::SnapReader r(buf, len);
    return core->core.load(r) && r.ok();
}

} // extern "C"
