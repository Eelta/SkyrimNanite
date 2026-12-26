#pragma once

#include "world/BsaReader.h"
#include "world/EsmWorldScanner.h"
#include "world/FxCatalog.h"
#include <cstdint>
#include <string>
#include <vector>

namespace snan::pipeline {

struct WorldFxExtractStats {
    uint32_t candidateMeshes{};
    uint32_t extractedAssets{};
    uint32_t waterfallInstances{};
    uint32_t rapidsInstances{};
    uint32_t fireInstances{};
    uint32_t uniqueTextures{};
    uint32_t skippedSubmeshes{};
};

// Extract distant waterfalls, rapids, and fire/ember FX from eligible worldspace NIFs into a
// self-contained world.sfx catalog (including smooth 128x128 RGBA8 textures).
// Appends every accessed NIF and DDS path into outSourcePaths for world.ssrc binding.
world::FxCatalog ExtractWorldFx(const world::ScannedWorldspace& world,
                                const world::VirtualFileSystem& vfs,
                                uint32_t threads,
                                std::vector<std::string>* outSourcePaths = nullptr,
                                const world::VirtualFileSystem* fallback = nullptr,
                                WorldFxExtractStats* outStats = nullptr);

} // namespace snan::pipeline
