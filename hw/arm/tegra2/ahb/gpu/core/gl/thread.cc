/*
 * Tegra X1 GM20B GPU core: the thread that owns the OpenGL context.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#include "thread.h"
#include "../../../../include/t239_perf.h"

#include <cstdlib>
#include <set>

namespace tegra_gpu::gl {

namespace {

/*
 * The GL driver tears itself down in its own exit handlers, which crashes
 * a thread still using it (and the core dump can fill the disk under
 * other emulators' snapshot overlays). Stop the threads first: handlers
 * registered later run earlier, and ours is registered after the driver
 * was loaded.
 */
std::mutex live_mutex;
std::set<Thread *> live;

void stop_all()
{
    std::lock_guard lock(live_mutex);
    for (Thread *t : live) {
        t->stop();
    }
}

} // namespace

std::unique_ptr<Thread> Thread::create(const std::string &drm_device, std::string &error)
{
    std::unique_ptr<Thread> t(new Thread());
    t->thread_ = std::thread(&Thread::main, t.get(), drm_device);

    std::unique_lock lock(t->mutex_);
    t->cond_.wait(lock, [&] { return t->started_; });
    if (!t->context_) {
        error = t->error_;
        lock.unlock();
        t->thread_.join();
        return nullptr;
    }
    lock.unlock();

    static std::once_flag registered;
    std::call_once(registered, [] { std::atexit(stop_all); });
    std::lock_guard live_lock(live_mutex);
    live.insert(t.get());
    return t;
}

void Thread::stop()
{
    {
        std::lock_guard lock(mutex_);
        quit_ = true;
        stopping_ = true;
    }
    cond_.notify_all();
    space_cond_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
}

Thread::~Thread()
{
    {
        std::lock_guard live_lock(live_mutex);
        live.erase(this);
    }
    if (thread_.joinable()) {
        {
            std::lock_guard lock(mutex_);
            quit_ = true;
        }
        cond_.notify_all();
        thread_.join();
    }
}

void Thread::main(const std::string &drm_device)
{
    std::string error;
    std::unique_ptr<Context> context = Context::create(drm_device, error);
    bool ok = context && context->make_current();
    {
        std::lock_guard lock(mutex_);
        started_ = true;
        if (ok) {
            description_ = context->description();
            context_ = std::move(context);
        } else {
            error_ = context ? "eglMakeCurrent failed" : error;
        }
    }
    cond_.notify_all();
    if (!ok) {
        return;
    }

    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock lock(mutex_);
            cond_.wait(lock, [&] { return quit_ || !jobs_.empty(); });
            /* At exit, whoever waits for queued jobs goes away with the process. */
            if (jobs_.empty() || stopping_) {
                break;
            }
            job = std::move(jobs_.front());
            jobs_.pop_front();
        }
        const int64_t begin = t239_perf_begin();
        job();
        t239_perf_end(T239_PERF_GL, begin);
    }
    /* The context must be destroyed while it is still current here. */
    context_.reset();
}

void Thread::post(std::function<void()> job, size_t bytes)
{
    constexpr size_t kMaxJobs = 512;
    constexpr size_t kMaxBytes = 256u << 20;
    {
        std::unique_lock lock(mutex_);
        space_cond_.wait(lock, [&] {
            return stopping_ || (jobs_.size() < kMaxJobs &&
                                 (queued_bytes_ == 0 || queued_bytes_ + bytes <= kMaxBytes));
        });
        if (stopping_) {
            return;
        }
        queued_bytes_ += bytes;
        jobs_.push_back([this, bytes, job = std::move(job)] {
            job();
            std::lock_guard lock(mutex_);
            queued_bytes_ -= bytes;
            space_cond_.notify_all();
        });
    }
    cond_.notify_all();
}

void Thread::run(std::function<void()> job)
{
    std::mutex done_mutex;
    std::condition_variable done_cond;
    bool done = false;
    {
        std::lock_guard lock(mutex_);
        if (stopping_) {
            return;
        }
        jobs_.push_back([&] {
            job();
            std::lock_guard done_lock(done_mutex);
            done = true;
            done_cond.notify_one();
        });
    }
    cond_.notify_all();
    std::unique_lock lock(done_mutex);
    done_cond.wait(lock, [&] { return done; });
}

} // namespace tegra_gpu::gl
