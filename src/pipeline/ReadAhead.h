#pragma once
#include "world/BsaReader.h"
#include <condition_variable>
#include <deque>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace snan::pipeline
{
// Reads files that are needed soon, so that they come from memory by then. A first build waits for the drive
// more than for anything else. Keeps nothing: whoever needs a file reads it and finds out what is wrong with it.
class ReadAhead
{
    using Omit = world::VirtualFileSystem::OmitRange;
    const world::VirtualFileSystem &files_;
    const Omit unused_; // Of the textures.
    std::mutex mutex_;
    std::condition_variable_any changed_;
    std::deque<std::pair<std::string, bool>> queue_;
    std::unordered_set<std::string> seen_;
    std::vector<std::jthread> threads_; // Last, so that they end before the rest goes.

    void run(std::stop_token stop)
    try
    {
        while (true)
        {
            std::unique_lock lock(mutex_);
            if (!changed_.wait(lock, stop, [&] { return !queue_.empty(); }) || stop.stop_requested()) return;
            const auto [path, texture] = std::move(queue_.front());
            queue_.pop_front();
            lock.unlock();
            files_.Warm(path, texture ? &unused_ : nullptr);
        }
    }
    catch (const std::exception &) {} // Then the files are read later.

  public:
    ReadAhead(const world::VirtualFileSystem &files, Omit unused, unsigned threads) : files_(files), unused_(std::move(unused))
    {
        for (unsigned i = 0; i < threads; ++i) threads_.emplace_back([this](std::stop_token stop) { run(stop); });
    }
    ~ReadAhead()
    {
        for (auto &thread : threads_) thread.request_stop();
    }
    // In this order, after everything before. Each path counts once.
    void Add(std::span<const std::string> paths, bool textures)
    {
        if (paths.empty()) return;
        std::unique_lock lock(mutex_);
        const auto before = queue_.size();
        for (const auto &path : paths)
            if (seen_.insert(path).second) queue_.emplace_back(path, textures);
        const auto added = queue_.size() - before;
        lock.unlock();
        if (added > 1) changed_.notify_all();
        else if (added) changed_.notify_one();
    }
};
} // namespace snan::pipeline
