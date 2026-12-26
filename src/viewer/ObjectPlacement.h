#pragma once

#include <compare>
#include <cstdint>

namespace snan::viewer {
// Whether the committed scene can replace this reference in a forced
// handoff. A mismatched or disabled placement must keep its native owner.
enum class PlacementCoverage { Missing, Unavailable, Eligible };

// One row for each piece of an ordinary placed object. The index is local
// to the committed scene. No game pointers or runtime state enter the cook.
struct ObjectPlacement {
    std::uint32_t cell, form, instance;
    auto operator<=>(const ObjectPlacement&) const = default;
};
} // namespace snan::viewer
