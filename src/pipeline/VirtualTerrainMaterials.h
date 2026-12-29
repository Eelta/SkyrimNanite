#pragma once
#include "pipeline/DistantTextureAtlas.h"
#include "world/VirtualTerrain.h"

namespace snan::pipeline {
// One uint per layer, low 12 bits diffuse, next 12 normal, bit 24 snow.
// The GPU reads a quadrant as four palette uint2s then 289 weight uint2s.
struct TerrainPaint {
    struct Quadrant {
        std::array<uint32_t, 8> palette{};
        std::array<std::array<uint8_t, 8>, 17 * 17> weights{};
    };
    std::array<Quadrant, 4> quads;
    bool Decode(std::span<const char> detail) noexcept;
};
static_assert(sizeof(TerrainPaint) == 4 * (4 + 289) * 8);
inline constexpr float NoTerrainWater = -131072.f;
struct TerrainMaterialPage {
    std::array<uint32_t, 17 * 17> color{}; // RGBA8, tinted RGB and snow coverage.
    float water = NoTerrainWater;
    std::vector<char> detail; // LZ4-compressed TerrainPaint, validated before use.
    bool Decode(TerrainPaint& paint) const noexcept { return paint.Decode(detail); }
    bool operator==(const TerrainMaterialPage&) const = default;
};
struct TerrainMaterials {
    SnanTextureAtlas diffuse, normal;
    uint32_t noise{};
    float noiseMean{};
    std::vector<TerrainMaterialPage> pages; // Same order as world.svt.
    std::vector<world::NativeTerrainHeight> nativeEdges; // Sorted by page, sample.
};
struct TerrainMaterialStats {
    size_t bases{}, painted{}, normals{}, snow{}, water{}, missing{};
};
TerrainMaterials BuildTerrainMaterials(const world::LandSurface& land, const world::VirtualTerrain& terrain,
    SnanTextureAtlas diffuse, SnanTextureAtlas normal, TerrainMaterialStats& stats, unsigned threads = 1);
TerrainMaterials BakeTerrainMaterials(const world::VirtualFileSystem& vfs, const world::VirtualFileSystem* fallback,
    const world::LandSurface& land, const world::VirtualTerrain& terrain, unsigned side, unsigned threads,
    std::vector<std::string>& sources, TerrainMaterialStats& stats);
// All three files are required together. The sidecar binds atlas bytes,
// paths, page order and all of the actual geometry to the same input scan.
void SaveTerrainMaterials(const std::filesystem::path& folder, const world::VirtualTerrain& terrain,
                          const TerrainMaterials& materials);
// Derived from every validated quadrant. No cache format or order change.
struct TerrainPaintUsage {
    unsigned layers = 1; // Highest possible slot plus one, including gaps.
    bool pairedMaps = true; // Every reachable layer has diffuse and normal maps.
};
TerrainMaterials LoadTerrainMaterials(const std::filesystem::path& folder, const world::VirtualTerrain& terrain,
                                      TerrainPaintUsage* usage = nullptr);
} // namespace snan::pipeline
