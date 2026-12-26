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
    uint32_t windowInstances{};
    uint32_t lampInstances{};
    uint32_t uniqueTextures{};
    uint32_t skippedSubmeshes{};
};

// Parse geometry and textures while the city replacements are still being cooked.
// Appends every accessed NIF and DDS path into outSourcePaths for world.ssrc binding.
world::FxCatalog ExtractWorldFxAssets(const world::ScannedWorldspace& world,
                                      const world::VirtualFileSystem& vfs,
                                      uint32_t threads,
                                      std::vector<std::string>* outSourcePaths = nullptr,
                                      const world::VirtualFileSystem* fallback = nullptr,
                                      WorldFxExtractStats* outStats = nullptr);

// Bind only placements that survived the final city-building selection.
void BindWorldFxInstances(world::FxCatalog& catalog, const world::ScannedWorldspace& world,
                          WorldFxExtractStats& stats);

} // namespace snan::pipeline
