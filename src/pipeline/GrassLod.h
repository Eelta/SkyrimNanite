#pragma once

#include "core/SgrsFormat.h"
#include <span>

namespace snan::pipeline
{
struct SnanTextureAtlas;

// Optional, private SLOD v1. The original SGRS and SATL remain authoritative.
struct GrassLod
{
    static constexpr uint32_t maxSlices = 16;
    static constexpr uint32_t size = 256;
    static constexpr uint32_t mipCount = 4; // 8x8 tiles, each from 32x32 through 4x4
    static constexpr uint32_t sliceBytes = 4 * (256 * 256 + 128 * 128 + 64 * 64 + 32 * 32);
    struct Entry
    {
        uint32_t mesh;
        uint32_t diffuse;
        float radius; // half of the unit-scale square used for one tile
        float zCenter;
        float halfHeight;
    };
    std::vector<Entry> entries;
    std::vector<uint8_t> rgba;
    uint32_t layerCount = 4; // recipe 1 uses all four slots, recipe 2 uses the center pair
    static uint32_t DiffuseSlice(const SnanTextureAtlas &atlas, const SgrsMeshRecord &mesh);
    bool valid(std::span<const uint32_t> slices) const noexcept;
};

// Decoding requires an exact match to both loaded input datasets. No disk re-read on the render thread.
GrassLod LoadGrassLod(const std::filesystem::path &path, const SgrsGrassCache &grass, const SnanTextureAtlas &atlas,
                      std::span<const uint32_t> slices);
void SaveGrassLod(const std::filesystem::path &path, const SgrsGrassCache &grass, const SnanTextureAtlas &atlas,
                  const GrassLod &lod);
// Only publish a previous set of cards if it passes the runtime checks against both new inputs.
bool ReuseGrassLod(const std::filesystem::path &previous, const std::filesystem::path &path,
                   const SgrsGrassCache &grass, const SnanTextureAtlas &atlas, bool link, uint32_t layerCount = 4);
GrassLod BakeGrassLod(const SgrsGrassCache &grass, const SnanTextureAtlas &atlas, uint32_t layerCount = 4);
} // namespace snan::pipeline
