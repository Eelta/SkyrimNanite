#pragma once
#include "ActiveCellMask.h"
#include <array>
#include <cstdint>

namespace snan::skse {
// DynDOLOD can put temporary references in a square of otherwise empty
// WhiterunWorld cells, including the mountains south of the city. They do
// not replace Tamriel's terrain or statics. Use the city's authored land
// and navigation footprint (including the same one-cell wall margin) when
// it covers both the entrance and Dragonsreach and the generated fringe
// is larger than the city itself. The live grid is always added later.
inline void ResolveWhiterunFootprint(ActiveCellMask& footprint, const ActiveCellMask& city,
                                     std::uint32_t world, std::uint32_t generatedMask) {
    if (world == 0x1a26f && footprint.worldspaceFormId == 0x3c && city.worldspaceFormId == 0x3c &&
        (generatedMask & 3u) && !city.IsVisible(6, 0) && !city.IsVisible(5, -3) &&
        footprint.excludedCount > 2 * city.excludedCount)
        footprint = city;
}

// Markarth has its own terrain. Its stock PNAM is 0x44 and some paper
// maps remove WNAM and PNAM entirely. ONAM affects the map projection only.
constexpr bool UsesMarkarthExterior(std::uint32_t id, std::uint32_t parent,
                                    std::uint16_t flags, bool smallWorld) {
    return id == 0x16d71 && smallWorld &&
           ((parent == 0x3c && flags == 0x44) || (!parent && !flags));
}

// Prefer the closest cooked world. A broken chain or a missing parent cache
// leaves the original world on its normal native fallback.
template<class World, class Parent, class Cooked>
const World* LodDataset(const World* world, Parent parent, Cooked cooked) {
    std::array<const World*, 16> visited{};
    auto* candidate = world;
    for (auto& slot : visited) {
        for (const auto* seen : visited) {
            if (!seen) break;
            if (seen == candidate) return world;
        }
        slot = candidate;
        if (cooked(candidate->GetFormID())) return candidate;
        candidate = parent(*candidate);
        if (!candidate) break;
    }
    return world;
}
} // namespace snan::skse
