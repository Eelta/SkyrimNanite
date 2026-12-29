#pragma once
#include <array>
#include <cmath>
#include <cstdint>

namespace snan::skse::activecell {
// Values only. Never dereference an address retained from a previous pass.
// Attachment holds value snapshots only and is dropped on a grid epoch change.
struct IdentityStamp {
    std::uintptr_t reference{}, base{}, root{}, cell{}, renderer{}, vertex{}, index{};
    std::uintptr_t property{}, material{}, diffuse{}, normal{};
    std::uint64_t descriptor{}, epoch{};
    std::uint32_t technique{}, triangles{}, vertices{};
    std::array<float, 13> transform{};
    bool operator==(const IdentityStamp&) const = default;

    bool Valid() const noexcept {
        if (!reference || !base || !root || !cell || !renderer || !vertex || !index ||
            !property || !material || !diffuse || !normal || !descriptor || !epoch ||
            !triangles || !vertices || transform.back() <= 0) return false;
        for (float x : transform) if (!std::isfinite(x)) return false;
        return true;
    }
};

struct Stability {
    IdentityStamp previous{};
    std::uint64_t frame{};
    bool recorded{};
    // Diagnostic ordinal only. Never export a shape or resource address.
    unsigned series{};

    void Invalidate() noexcept { recorded = false; }

    // Recheck before the API draw. After a gap or any change, render natively
    // until the next frame sees the same attached shape with identical inputs.
    bool Admit(std::uint64_t now, const IdentityStamp& live) noexcept {
        if (!live.Valid() || (recorded && now <= frame)) {
            Invalidate();
            return false;
        }
        const bool stable = recorded && now - frame == 1 && live == previous;
        previous = live;
        frame = now;
        recorded = true;
        return stable;
    }
};
} // namespace snan::skse::activecell
