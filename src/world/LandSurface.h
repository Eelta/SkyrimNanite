#pragma once
#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace snan::world {
// Full TES5 LAND grid, in contrast with the decimated terrain shadow horizon.
// Shared edges are repeated. Each 17x17 quadrant has an independent palette.
struct LandSample {
    uint16_t height{}; // Same encoding as STHF, zero is invalid.
    std::array<int8_t, 3> normal{};
    std::array<uint8_t, 3> color{255, 255, 255};
    bool operator==(const LandSample&) const = default;
};
struct LandQuadrant {
    // BTXT followed by ATXT layers. Scan holds resolved LTEX form IDs,
    // packed pages hold validated land.satl array indices. Zero means absent.
    std::array<uint32_t, 8> layers{};
    std::array<std::array<uint8_t, 8>, 17 * 17> weights{};
    bool operator==(const LandQuadrant&) const = default;
};
struct LandTile {
    std::array<LandSample, 33 * 33> samples{};
    std::array<LandQuadrant, 4> quads{};
    bool operator==(const LandTile&) const = default;
};
using LandCoord = std::pair<int32_t, int32_t>;
// Additional inputs for the virtual terrain cooker. Legacy LAND and STHF
// readers do not need to resolve these records or change their cache ABI.
struct LandDefaults {
    // Half-open WRLD bounds in CELL coordinates. The cooker clips these
    // limits to exterior blocks occupied by the authored LAND footprint.
    LandCoord minimum{}, maximum{};
    uint16_t height{};
};
struct LandMaterialSources {
    std::map<uint32_t, std::string> normal;
    std::map<LandCoord, float> water;
    // Original VHGT on the native side of a shared edge. Only disagreements
    // touched by last-writer reconciliation need storage.
    std::map<LandCoord, std::map<uint16_t, uint16_t>> nativeEdges;
    std::optional<LandDefaults> defaults;
};
struct LandSurface {
    std::map<LandCoord, LandTile> tiles;
    std::map<uint32_t, std::string> diffuse;
    std::optional<LandMaterialSources> materials;
};
// Decode individual pages only on a change to the visible window. No disk
// reads during traversal. The catalog is bound to the complete diffuse SATL.
struct LandPages {
    std::map<LandCoord, std::vector<char>> pages;
    bool Decode(LandCoord cell, LandTile& tile) const noexcept;
};
struct LandAtlasData {
    std::span<const std::string> paths;
    std::span<const uint8_t> pixels;
};
// Save one new file. Returns the number of textured quadrants retained.
size_t SaveLandSurface(const std::filesystem::path& path, const LandSurface& surface,
                       LandAtlasData atlas, uint32_t world, uint64_t order);
LandPages LoadLandSurface(const std::filesystem::path& path, LandAtlasData atlas, uint32_t world, uint64_t order);
} // namespace snan::world
