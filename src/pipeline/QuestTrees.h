#pragma once
#include "pipeline/WorldCooker.h"
#include "world/EnableParents.h"

namespace snan::pipeline
{
// Explicit private trial only. The ordinary placement arrays do not contain
// these trees, so a missing catalog cannot make any of them unconditional.
void PrepareQuestTrees(SwldWorldData &world, world::QuestTreePlan &plan, const world::VirtualFileSystem &vfs);
void VerifyQuestTrees(const SwldWorldData &world, const world::QuestTreePlan &plan,
                      const WorldCookManifest &manifest, const SnanTextureAtlas &diffuse,
                      const SnanTextureAtlas &normal);
}
