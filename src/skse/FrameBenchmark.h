#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace snan::skse {
// Compare ordered engine slots across independent launches. Only the three
// explicitly measured plugins can differ. File content is checked separately.
struct BenchmarkPlugins {
    std::uint32_t generatedMask{};
    std::uint64_t commonOrder{};
    static BenchmarkPlugins FromSlots(const std::vector<std::string>& full,
                                      const std::vector<std::string>& light) {
        BenchmarkPlugins out;
        std::unordered_set<std::string_view> seen;
        std::uint64_t h = 14695981039346656037ull;
        auto byte = [&](unsigned char c) { h = (h ^ c) * 1099511628211ull; };
        bool valid = !full.empty();
        for (const auto* slots : {&full, &light}) {
            for (const auto& name : *slots) {
                if (name.empty() || !seen.insert(name).second) valid = false;
                if (name == "dyndolod.esm") out.generatedMask |= 1;
                else if (name == "dyndolod.esp") out.generatedMask |= 2;
                else if (name == "occlusion.esp") out.generatedMask |= 4;
                else {
                    for (unsigned char c : name) byte(c);
                    byte(0);
                }
            }
            byte(0); // Empty names are invalid, so this separates the two slot classes.
        }
        if (valid) out.commonOrder = h;
        return out;
    }
};

// Record pose ranges over the measured intervals. A camera returning to its
// starting point must not turn a moving shot into a valid fixed-camera pair.
struct BenchmarkPose {
    std::array<float, 9> values{}; // eye, forward, up
    float fov{};
    bool Valid() const {
        return fov > 0 && fov < 180 && std::ranges::all_of(values, [](float v) { return std::isfinite(v); });
    }
};

struct WindowAudit {
    BenchmarkPose low{}, high{};
    std::uint32_t poses{}, invalidPose{}, resets{}, skipped{};
    std::uint64_t peakLocal{}, budget{};
    std::uint64_t preset{};
    std::uint32_t changes{};
    bool observed{}, enabled{};
    void ObservePreset(std::uint64_t value, bool drawing) {
        if (observed && (value != preset || drawing != enabled)) ++changes;
        preset = value;
        enabled = drawing;
        observed = true;
    }
    void Add(const BenchmarkPose& pose) {
        if (!pose.Valid()) { ++invalidPose; return; }
        if (!poses++) low = high = pose;
        if (pose.fov != low.fov) ++invalidPose;
        for (size_t i = 0; i < pose.values.size(); ++i) {
            low.values[i] = std::min(low.values[i], pose.values[i]);
            high.values[i] = std::max(high.values[i], pose.values[i]);
        }
    }
    float Span(size_t begin, size_t end) const {
        float span = 0.f;
        for (auto i = begin; i < end; ++i) span = std::max(span, high.values[i] - low.values[i]);
        return span;
    }
    void ObserveMemory(std::uint64_t used, std::uint64_t limit) {
        peakLocal = std::max(peakLocal, used);
        if (limit && (!budget || limit < budget)) budget = limit;
    }
};

// One contiguous run per ID. Capture at frame begin so both renderers
// include Skyrim, driver and presentation work under the same clock.
struct FrameBenchmark {
    static constexpr unsigned warmup = 90;
    static constexpr unsigned samples = 500;
    struct Result {
        double meanMs, medianMs, p99Ms, lowFps;
    };
    std::uint32_t id{};
    unsigned count{};
    bool finished{};
    std::array<double, samples> intervals{};
    WindowAudit audit;
    void Interrupt() {
        if (id && !finished && count) ++audit.resets;
        count = 0;
    }

    std::optional<Result> Record(std::uint32_t run, bool eligible, double dt) {
        if (run != id) {
            count = 0;
            finished = false;
            id = run;
            audit = {};
        }
        if (!run || finished)
            return {};
        if (!eligible || !std::isfinite(dt) || dt <= 0) {
            ++audit.skipped;
            Interrupt();
            return {};
        }
        if (count++ < warmup)
            return {};
        intervals[count - warmup - 1] = dt;
        if (count != samples + warmup)
            return {};
        finished = true;
        std::sort(intervals.begin(), intervals.end());
        constexpr unsigned tail = samples / 100;
        return Result{std::accumulate(intervals.begin(), intervals.end(), 0.0) / samples,
                      (intervals[samples / 2 - 1] + intervals[samples / 2]) * 0.5,
                      intervals[samples - tail - 1],
                      1000.0 * tail / std::accumulate(intervals.end() - tail, intervals.end(), 0.0)};
    }
};

// Traversal keeps wall time across loading and exterior/interior handoffs.
// At most 32,768 intervals (~9 min at 60 fps), with explicit overflow.
struct TraversalBenchmark {
    static constexpr size_t maxFrames = 32768;
    std::uint32_t id{}, inactive{}, fallback{}, interiors{}, transitions{}, over50{}, over100{}, overflow{};
    std::uint32_t lastWorld{}, disabled{};
    std::vector<double> intervals;
    double elapsed{}, worst{}, distance{};
    WindowAudit audit;
    BenchmarkPose previous{};
    bool lastActive{}, lastInterior{}, lastDisabled{};
    void Start(std::uint32_t run, std::uint32_t world, const BenchmarkPose& pose,
               bool active = true, bool interior = false, bool off = false) {
        *this = {};
        id = run;
        lastWorld = world;
        lastActive = active;
        lastInterior = interior;
        lastDisabled = off;
        previous = pose;
        if (run) intervals.reserve(maxFrames);
    }
    void Record(double dt, std::uint32_t world, bool active, bool interior, bool missed,
                const BenchmarkPose& pose, bool off = false, bool exteriorRendered = true) {
        if (!id) return;
        if (!(dt > 0) || !std::isfinite(dt)) { ++overflow; return; }
        if (intervals.size() < maxFrames) intervals.push_back(dt);
        else ++overflow;
        elapsed += dt;
        worst = std::max(worst, dt);
        over50 += dt >= 50;
        over100 += dt >= 100;
        if (world != lastWorld) ++transitions;
        // At frame begin the mask describes the frame that just finished.
        // Attribute its interval to the previous scene, even across a load.
        // Frames where Skyrim skipped the exterior world pass (mid-frame LoadingMenu
        // entry or post-LoadingMenu loading-camera fade frames) stay timed in totalMs/p99
        // but count as inactive identically in passive and active modes.
        if (!lastActive) ++inactive;
        else if (lastInterior) ++interiors;
        else if (!exteriorRendered) ++inactive;
        else {
            if (missed) ++fallback;
            if (lastDisabled) ++disabled;
            audit.Add(previous);
            if (active && !interior && world && world == lastWorld && previous.Valid() && pose.Valid()) {
                double sum = 0;
                for (size_t i = 0; i < 3; ++i) {
                    const double delta = double(pose.values[i]) - previous.values[i];
                    sum += delta * delta;
                }
                distance += std::sqrt(sum);
            }
        }
        lastWorld = world;
        lastActive = active;
        lastInterior = interior;
        lastDisabled = off;
        previous = active && !interior ? pose : BenchmarkPose{};
    }
    double P99() {
        if (intervals.empty()) return 0.;
        std::sort(intervals.begin(), intervals.end());
        return intervals[intervals.size() - intervals.size() / 100 - 1];
    }
};
} // namespace snan::skse
