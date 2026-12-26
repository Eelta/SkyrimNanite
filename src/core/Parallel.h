#pragma once
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <exception>
#include <thread>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#endif

namespace snan
{
// Runs work(0) .. work(count - 1) on up to `threads` threads. When several items fail,
// the error of the lowest one is thrown, so the message does not depend on timing.
template <class F> void ParallelFor(size_t count, unsigned threads, F work)
{
    std::atomic_size_t next{};
    std::vector<std::exception_ptr> errors(count);
    std::atomic_bool failed{};
    auto run = [&] {
        for (size_t i; (i = next++) < count;)
        {
            try { work(i); }
            catch (...) { errors[i] = std::current_exception(); failed = true; }
        }
    };
    const auto workers = std::min<size_t>(std::clamp(threads, 1u, 64u), count);
#ifdef _WIN32
    // Thread startup and teardown can hold up several simultaneous grass
    // and mesh batches for seconds. Let the system reuse workers. The
    // caller always drains the same queue, even if no worker is available.
    const auto invoke = [](PTP_CALLBACK_INSTANCE, void *context, PTP_WORK) {
        (*static_cast<decltype(run) *>(context))();
    };
    const auto batch = workers > 1 ? CreateThreadpoolWork(invoke, &run, nullptr) : nullptr;
    if (batch)
        for (size_t i = 1; i < workers; ++i) SubmitThreadpoolWork(batch);
    run();
    if (batch)
    {
        // Every item has been claimed. Cancel pending callbacks and wait
        // for the active ones before inspecting errors or releasing work.
        WaitForThreadpoolWorkCallbacks(batch, TRUE);
        CloseThreadpoolWork(batch);
    }
#else
    {
        std::vector<std::jthread> pool;
        for (size_t n = 1; n < workers; ++n) pool.emplace_back(run);
        run();
    }
#endif
    if (failed)
        for (const auto &error : errors)
            if (error) std::rethrow_exception(error);
}
}
