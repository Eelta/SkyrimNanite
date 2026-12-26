#pragma once

#include "core/SnanFormat.h"
#include <cstdint>
#include <filesystem>
#include <vector>

namespace snan::world {

inline constexpr uint32_t kAnimPartWholeMesh = 1u << 0u;

// One rigid-spinning part belonging to a cooked SWLD meshIndex.
// submeshMask marks which SnanSubmeshRecord indices (bits 0..63) spin around (pivot, axis) at omega rad/s.
struct AnimatedMeshPart {
    uint32_t meshIndex{};
    uint32_t flags{};       // kAnimPartWholeMesh when every submesh in the mesh shares this spin
    uint64_t submeshMask{}; // Bitmask over SnanAsset::submeshes (at most 64 submeshes)
    RigidSpin spin{};
    bool operator==(const AnimatedMeshPart&) const = default;
};

// Optional sidecar file `world.sani` (SANI v1), saved beside world.swld.
// Keeps world.swld, world.sman, world.ssrc, and .snan formats 100% unchanged.
struct AnimationCatalog {
    uint64_t loadOrderHash{};
    uint32_t worldspaceFormId{};
    std::vector<AnimatedMeshPart> parts; // Sorted by (meshIndex, submeshMask)
    bool operator==(const AnimationCatalog&) const = default;
};

void SaveAnimationCatalog(const std::filesystem::path& file, const AnimationCatalog& catalog);
AnimationCatalog LoadAnimationCatalog(const std::filesystem::path& file, uint64_t expectedHash,
                                      uint32_t expectedWorld);

} // namespace snan::world
