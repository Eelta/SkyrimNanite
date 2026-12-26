#pragma once
#include <array>
#include <cstdint>

namespace snan::skse {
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
