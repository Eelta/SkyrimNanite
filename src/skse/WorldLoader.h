#pragma once
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

namespace snan::skse {
// The frame owner is the sole producer. A fast travel burst can have one
// executing load and one queued replacement, regardless of disk latency.
class WorldLoader {
  public:
    using Job = std::move_only_function<void(std::stop_token)>;
    ~WorldLoader() { Shutdown(); }

    void Cancel() {
        Job abandoned;
        std::stop_source active(std::nostopstate);
        {
            const std::lock_guard lock(gate_);
            abandoned.swap(next_);
            active = current_;
        }
        // Stop callbacks and destructors may release files or GPU resources.
        // Run neither while holding the queue lock.
        active.request_stop();
    }

    void Submit(Job job) {
        Cancel();
        if (!worker_.joinable())
            worker_ = std::jthread([this](std::stop_token stop) {
                for (;;) {
                    Job run;
                    std::stop_source active;
                    {
                        std::unique_lock lock(gate_);
                        if (!ready_.wait(lock, stop, [this] { return bool(next_); }) || stop.stop_requested())
                            return;
                        current_ = active;
                        run.swap(next_);
                    }
                    run(active.get_token());
                }
            });
        {
            const std::lock_guard lock(gate_);
            next_.swap(job);
        }
        ready_.notify_one();
    }

    void Shutdown() {
        Cancel();
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
    }

  private:
    std::mutex gate_;
    std::condition_variable_any ready_;
    Job next_;
    std::stop_source current_{std::nostopstate};
    std::jthread worker_;
};
} // namespace snan::skse
