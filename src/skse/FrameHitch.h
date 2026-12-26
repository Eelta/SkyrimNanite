#pragma once
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>

namespace snan::skse {
// Render-thread wall time between successive samples in PrepareFrame. Charge
// each interval to the innermost scope: a reference scan can run in a cell
// update inside either PrepareFrame or Dispatch. Driver waits are included.
struct FrameHitch {
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;
    enum class Part {
        Other,
        Prepare,
        Parents,
        Cells,
        Refs,
        Main,
        Reflection,
        Image,
        World,
        Shadow,
        End,
        BeginHook,
        ReflectionFinish,
        OtherFinish,
        Between,
        Count
    };
    struct Sample {
        std::uint64_t frame{};
        double totalMs{}, baselineMs{};
        std::array<double, static_cast<std::size_t>(Part::Count)> time{};
        unsigned scans{}, grassUpdates{}, streamed{}, pending{}, skipped{};
        bool poolBlocked{};
        // Subsets of Main. The streaming total includes its feedback wait.
        double grassMs{}, streamMs{}, streamWaitMs{};
        double& operator[](Part p) { return time[static_cast<std::size_t>(p)]; }
        double operator[](Part p) const { return time[static_cast<std::size_t>(p)]; }
    };

    bool Active() const { return active; }
    Part Enter(Part part, Time now) {
        sample[current] += Milliseconds(now - last);
        last = now;
        if (part == Part::Refs) ++sample.scans;
        return std::exchange(current, part);
    }
    void MarkBetween(Time now) {
        if (active && current == Part::Other)
            Enter(Part::Between, now);
    }
    void NoteGrass(std::uint32_t before, std::uint32_t after, double lastUpdateMs) {
        if (active && after != before) {
            ++sample.grassUpdates;
            sample.grassMs += lastUpdateMs;
        }
    }
    void NoteStreaming(double elapsedMs, double waitMs, unsigned uploaded, unsigned pending, bool poolBlocked) {
        sample.streamMs += elapsedMs;
        sample.streamWaitMs += waitMs;
        sample.streamed += uploaded;
        sample.pending = pending;
        sample.poolBlocked |= poolBlocked;
    }

    // Called once per outer frame, before mutating the previous frame's
    // world/cell state. Discard interrupted intervals (focus, menu, load,
    // or nonconsecutive frames). Limit log bursts on sustained slow runs.
    std::optional<Sample> Boundary(std::uint64_t frame, bool enable, Time now) {
        std::optional<Sample> result;
        if (active && enable && frame == sample.frame + 1 &&
            (current == Part::Other || current == Part::Between)) {
            Enter(Part::Other, now);
            sample.totalMs = Milliseconds(now - start);
            // Don't report a steady 18 fps as a sequence of hitches. Seed
            // conservatively after a load and limit each spike's influence.
            sample.baselineMs = baselineMs;
            if (sample.totalMs >= 50.0 && sample.totalMs >= 1.5 * baselineMs) {
                if (now >= nextWindow) {
                    nextWindow = now + std::chrono::seconds(1);
                    emitted = 0;
                }
                if (emitted < 4) {
                    ++emitted;
                    sample.skipped = std::exchange(skipped, 0u);
                    result = sample;
                } else {
                    ++skipped;
                }
            }
            const double capped = (std::min)(sample.totalMs, 2.0 * baselineMs);
            baselineMs += (capped - baselineMs) / 16.0;
        } else {
            nextWindow = {};
            skipped = emitted = 0;
            baselineMs = 30.0;
        }
        active = enable;
        current = Part::Other;
        start = last = now;
        sample = {};
        sample.frame = frame;
        return result;
    }

  private:
    static double Milliseconds(Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }
    Sample sample{};
    Time start{}, last{}, nextWindow{};
    double baselineMs{30.0};
    Part current{Part::Other};
    unsigned skipped{}, emitted{};
    bool active{};
};

inline thread_local FrameHitch frameHitch;
struct HitchScope {
    explicit HitchScope(FrameHitch::Part p, bool record = true) : timed(record && frameHitch.Active()) {
        if (timed) prior = frameHitch.Enter(p, FrameHitch::Clock::now());
    }
    HitchScope(const HitchScope&) = delete;
    HitchScope& operator=(const HitchScope&) = delete;
    ~HitchScope() {
        if (timed) frameHitch.Enter(prior, FrameHitch::Clock::now());
    }

  private:
    bool timed;
    FrameHitch::Part prior{};
};
} // namespace snan::skse
