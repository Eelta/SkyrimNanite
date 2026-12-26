#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <vector>

namespace snan::world {
// STHF v1. A sample represents world Z = (code - 32768) * 2. Code zero
// means missing terrain or open sky. Positive X goes right, positive Y down
// the row-major array. originX/Y are the first sample's world coordinates.
inline constexpr int32_t TerrainSpacing = 256;
inline constexpr uint32_t TerrainMaxDimension = 4097;
struct TerrainHeightfield {
    int32_t originX{}, originY{};
    uint32_t width{}, height{};
    std::vector<uint16_t> samples;
    bool operator==(const TerrainHeightfield&) const = default;
};

void SaveTerrain(const std::filesystem::path& path, const TerrainHeightfield& terrain,
                 uint32_t worldspaceFormId, uint64_t loadOrderHash);
TerrainHeightfield LoadTerrain(const std::filesystem::path& path, uint32_t worldspaceFormId, uint64_t loadOrderHash);

// An optional shadow-only horizon bound to the exact LAND checksum. Terrain
// height queries, including those for grass, always use the original grid.
void SaveTerrainCasters(const std::filesystem::path& path, const TerrainHeightfield& land,
                        const TerrainHeightfield& casters, uint32_t worldspaceFormId, uint64_t loadOrderHash);
TerrainHeightfield LoadTerrainCasters(const std::filesystem::path& path, const TerrainHeightfield& land,
                                      uint32_t worldspaceFormId, uint64_t loadOrderHash);

// Sweep toward the shadow, starting at the sun-facing edge. The output has the
// same layout as the input. Compare the actual receiver Z against this height,
// not against the terrain height at the receiver. Output must not alias input.
bool BuildTerrainSunMask(const TerrainHeightfield& terrain, std::array<float, 3> towardSun,
                         std::vector<uint16_t>& shadowHeight);
}
