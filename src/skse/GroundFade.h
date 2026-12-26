#pragma once
#include <algorithm>
#include <cmath>

namespace snan::skse {
// The game blends its ground toward the coarse distant ground by the distance from the middle of
// the player's cell. That point jumps a whole cell at a time. Move it there over a few seconds.
class GroundFade {
  public:
    struct Point {
        float x, y;
    };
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
} // namespace snan::skse
