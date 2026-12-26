#pragma once
#include "Config.h"
#include "FrameBenchmark.h"

namespace snan::skse {
// Render-thread state. Decisions are made before traversal and remain fixed
// even if a second accumulator or a reflection runs after a private main draw.
struct DistantHandoff {
    enum class Mode { Inactive, Warming, Visible };
    Mode mode{Mode::Inactive};
    std::uint64_t frame{};
    std::uint32_t world{};
    BenchmarkPose pose{};
    float error{}, scale{};
    bool hiZ{}, tracked{}, warmed{}, nativeDetail{}, wideDetail{};

    bool Matches(std::uint64_t number, std::uint32_t id) const noexcept {
        return mode != Mode::Inactive && frame == number && world == id;
    }
    bool Visible() const noexcept { return mode == Mode::Visible; }

    // Return true when the renderer must discard private feedback/history.
    // Never switch a visible view back to native just because streaming is busy.
    bool Begin(std::uint64_t number, std::uint32_t id, const Config& cfg, const BenchmarkPose& camera,
               bool drewMain, bool feedbackReady) noexcept {
        if (!id || !cfg.UsesPrewarm() || !Usable(camera)) {
            const bool reset = mode != Mode::Inactive;
            *this = {};
            return reset;
        }
        const bool continuous = world == id && number > frame && number - frame == 1 &&
                                error == cfg.errorThresholdPx && scale == cfg.distantRenderScale &&
                                hiZ == cfg.enableHiZ && tracked == cfg.trackEnableParents &&
                                nativeDetail == cfg.nativeDetail && wideDetail == cfg.wideDetail && Nearby(camera);
        // A new angle needs fresh occlusion history. A visible world still
        // has resident roots for the new view, even during a fast turn.
        const bool similar = continuous && SimilarView(camera);
        const bool hold = continuous && Visible() && drewMain;
        const bool progress = similar && mode == Mode::Warming && warmed;
        const bool transfer = progress && feedbackReady;
        mode = hold || transfer ? Mode::Visible : Mode::Warming;
        frame = number;
        world = id;
        pose = camera;
        error = cfg.errorThresholdPx;
        scale = cfg.distantRenderScale;
        hiZ = cfg.enableHiZ;
        tracked = cfg.trackEnableParents;
        nativeDetail = cfg.nativeDetail;
        wideDetail = cfg.wideDetail;
        warmed = false;
        return transfer || !similar || (!hold && !progress);
    }

  private:
    static float Dot(const float* a, const float* b) noexcept {
        return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    }
    static bool Usable(const BenchmarkPose& camera) noexcept {
        // A missing or corrupt rotation is not evidence of a camera turn.
        if (!camera.Valid()) return false;
        const auto* forward = camera.values.data() + 3;
        const auto* up = camera.values.data() + 6;
        return std::abs(Dot(forward, forward) - 1.f) < .01f && std::abs(Dot(up, up) - 1.f) < .01f &&
               std::abs(Dot(forward, up)) < .01f;
    }
    bool Nearby(const BenchmarkPose& next) const noexcept {
        float distance2 = 0;
        for (unsigned i = 0; i < 3; ++i) {
            const float d = pose.values[i] - next.values[i];
            distance2 += d * d;
        }
        return distance2 < 4096.f * 4096.f;
    }
    bool SimilarView(const BenchmarkPose& next) const noexcept {
        // Do not promote feedback from a different view while still warming.
        return Dot(pose.values.data() + 3, next.values.data() + 3) > .7071f &&
               Dot(pose.values.data() + 6, next.values.data() + 6) > .7071f &&
               std::abs(pose.fov - next.fov) < 10.f;
    }
};
} // namespace snan::skse
