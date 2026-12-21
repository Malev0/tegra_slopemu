/*
 * Tegra X1 GM20B GPU core: the thread that owns the OpenGL context.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * later.  See the COPYING file in the top-level directory.
 */

#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "context.h"

namespace tegra_gpu::gl {

/*
 * A GL context is current on one thread only, while GPU commands arrive on
 * whichever vCPU thread wrote GP_PUT. All GL work therefore runs here.
 */
class Thread {
public:
    ~Thread();
    Thread(const Thread &) = delete;
    Thread &operator=(const Thread &) = delete;

    /* Returns nullptr and sets @error if no context can be created. */
    static std::unique_ptr<Thread> create(const std::string &drm_device, std::string &error);

    /* Run @job on the GL thread and wait for it to finish (and all queued before it). */
    void run(std::function<void()> job);
    /*
     * Queue @job and return. @bytes is the memory it owns, for back-pressure:
     * blocks while too much is queued. Jobs run in order, also with run().
     */
    void post(std::function<void()> job, size_t bytes = 0);
    /* Finish the current job, drop the rest and end the thread; run() does nothing after. */
    void stop();

    const std::string &description() const { return description_; }

private:
    Thread() = default;
    void main(const std::string &drm_device);

    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable cond_;
    std::condition_variable space_cond_;
    size_t queued_bytes_ = 0;
    std::deque<std::function<void()>> jobs_;
    bool started_ = false;
    bool quit_ = false;
    bool stopping_ = false;
    std::unique_ptr<Context> context_;
    std::string description_;
    std::string error_;
};

} // namespace tegra_gpu::gl
