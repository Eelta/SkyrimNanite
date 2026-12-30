#pragma once
#include <algorithm>
#include <cmath>
#include <utility>

namespace snan::skse {
// The game blends its ground toward the coarse distant ground by the distance from the middle of
// the player's cell. That point jumps a whole cell at a time. Move it there over a few seconds.
class GroundFade {
  public:
    struct Point {
        float x, y;
        bool operator==(const Point&) const = default;
    };
    void Reset() {
        from_ = {};
        to_ = {};
        start_ = {};
        set_ = false;
    }
    Point Update(float x, float y, double now, float seconds) {
        if (!set_ || x != to_.x || y != to_.y) {
            auto from = At(now, seconds);
            // Further than a corner crossing during a fade: a teleport, with nothing to fade from.
            if (!set_ || std::hypot(x - from.x, y - from.y) > 10000.f) from = {x, y};
            from_ = from, to_ = {x, y}, start_ = now, set_ = true;
        }
        return At(now, seconds);
    }

  private:
    Point At(double now, float seconds) const {
        const float t = seconds > 0.f ? std::clamp(static_cast<float>((now - start_) / seconds), 0.f, 1.f) : 1.f;
        const float s = t * t * (3.f - 2.f * t);
        return t < 1.f ? Point{from_.x + (to_.x - from_.x) * s, from_.y + (to_.y - from_.y) * s} : to_;
    }
    Point from_{}, to_{};
    double start_{};
    bool set_{};
};

// Coordinates GroundFade with BSShaderManager::State so we never fight an external continuous
// grid-center controller (such as Community Shaders / Bottled Shaders' LODBlendRingFix) and
// cleanly restore the real cell center when fading stops.
class GroundFadeSession {
  public:
    struct State {
        GroundFade::Point oldCenter{};
        GroundFade::Point center{};
        float lerpStart{};
    };
    enum class Outcome { Inactive, Fading, Restored, Yielded };

    // Vanilla Skyrim places gridArrayCenter only at cell centers (4096 * k + 2048) or (0, 0),
    // which are exact multiples of 2048 in IEEE-754 float32. Continuous controllers write
    // off-grid coordinates.
    static bool IsGridAligned(GroundFade::Point p) {
        const auto axis = [](float v) {
            return std::isfinite(v) && std::fabs(v) <= 4194304.f &&
                   std::fabs(v - std::round(v / 2048.f) * 2048.f) <= 1e-2f;
        };
        return axis(p.x) && axis(p.y);
    }

    // LODBlendRingFix pins gridArrayLerpStart to FLT_MAX every exterior frame (including on
    // uGridsToLoad=3 where lean is 0 and resting centers stay grid-aligned).
    static bool IsExternalLerpLocked(float lerpStart) {
        return !std::isfinite(lerpStart) || std::fabs(lerpStart) > 1e30f;
    }

    bool Active() const { return ours_; }
    bool NeedsInactiveStep() const { return ours_ || waiting_; }

    Outcome Step(State& s, bool active, double now, float seconds, bool externalHost = false) {
        if (!active || !(seconds > 0.f)) {
            waiting_ = false;
            if (!std::exchange(ours_, false)) return Outcome::Inactive;
            fade_.Reset();
            if (s.center == shown_) {
                s.oldCenter = s.center = target_;
                return Outcome::Restored;
            }
            return Outcome::Inactive;
        }
        if (externalHost && IsExternalLerpLocked(s.lerpStart)) {
            ours_ = false;
            external_ = true;
            waiting_ = false;
            fade_.Reset();
            return Outcome::Yielded;
        }
        if (!ours_ || s.center != shown_) {
            if (!IsGridAligned(s.center)) {
                ours_ = false;
                external_ = true;
                waiting_ = false;
                fade_.Reset();
                return Outcome::Yielded;
            }
            if (external_) {
                // An external controller that updates after Present consumes the engine's raw
                // old/new cell pair on the crossing frame. Leave both centers untouched for one
                // frame so we do not cancel its slide; reclaim only if the value stays aligned.
                if (!waiting_ || s.center != candidate_) {
                    waiting_ = true;
                    candidate_ = s.center;
                    return Outcome::Yielded;
                }
                external_ = waiting_ = false;
            }
            target_ = s.center;
        }
        const auto at = fade_.Update(target_.x, target_.y, now, seconds);
        s.oldCenter = s.center = shown_ = at;
        ours_ = true;
        return Outcome::Fading;
    }

  private:
    GroundFade fade_;
    GroundFade::Point target_{}, shown_{}, candidate_{};
    bool ours_{}, external_{}, waiting_{};
};
} // namespace snan::skse
