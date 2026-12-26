#pragma once
#include "pipeline/WorldCooker.h"

namespace snan::pipeline
{
// Runs after all ordinary proxy decisions. Only validated additions are retained.
// No model registration, material reordering, change to the original instance list or live engine access.
std::string ApplyStandaloneHouses(SwldWorldData &world, const WorldCookManifest &manifest,
                                  const SnanTextureAtlas &diffuse, const SnanTextureAtlas *normal);
}
