#pragma once
#include <Windows.h>
#include <Psapi.h>
#include <chrono>
#include <format>
#include <ostream>
#include <string>

namespace snan::pipeline
{
// One "Timing:" line per stage of a bake: wall time, and what the whole process did meanwhile. Stages that
// run side by side have a timer each, so their processor and file numbers include each other's.
class StageTimer
{
    struct Sample
    {
        std::chrono::steady_clock::time_point wall;
        uint64_t cpu{}, read{}, written{};
    };
    static uint64_t ticks(const FILETIME &t) { return uint64_t(t.dwHighDateTime) << 32 | t.dwLowDateTime; }
    static Sample now()
    {
        Sample s{std::chrono::steady_clock::now()};
        FILETIME created, ended, kernel, user;
        if (GetProcessTimes(GetCurrentProcess(), &created, &ended, &kernel, &user)) s.cpu = ticks(kernel) + ticks(user);
        IO_COUNTERS io{};
        if (GetProcessIoCounters(GetCurrentProcess(), &io)) s.read = io.ReadTransferCount, s.written = io.WriteTransferCount;
        return s;
    }
    static const Sample &begin()
    {
        static const Sample first = now();
        return first;
    }
    std::ostream &out_;
    std::string scope_;
    Sample last_ = (begin(), now());

    void print(const std::string &name, const Sample &a, const Sample &b) const
    {
        const auto seconds = [](auto time) { return std::chrono::duration<double>(time).count(); };
        out_ << std::format("Timing: {:<28} {:7.2f} s, done at {:7.2f} s, {:7.2f} s cpu {:7.0f} MB read {:7.0f} MB written\n",
                            scope_ + name, seconds(b.wall - a.wall), seconds(b.wall - begin().wall), double(b.cpu - a.cpu) / 1e7,
                            double(b.read - a.read) / 1e6, double(b.written - a.written) / 1e6);
    }

  public:
    explicit StageTimer(std::ostream &out, std::string scope = {}) : out_(out), scope_(std::move(scope)) {}
    // Everything since the previous mark belongs to this stage.
    void Mark(const std::string &name)
    {
        const auto s = now();
        print(name, last_, s);
        last_ = s;
    }
    void Total() const
    {
        print("total", begin(), now());
        PROCESS_MEMORY_COUNTERS memory{sizeof(memory)};
        if (GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory)))
            out_ << std::format("Timing: peak memory {:.0f} MB\n", double(memory.PeakPagefileUsage) / 1e6);
    }
};
} // namespace snan::pipeline
