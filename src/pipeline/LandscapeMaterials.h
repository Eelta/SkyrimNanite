#pragma once
#include "pipeline/WorldCooker.h"
#include <map>
#include <set>
#include <type_traits>

namespace snan::pipeline
{
// SMTL v2 adds one optional packed snow RGB before the unchanged v1 rows.
// Key by winning STAT, never by mesh path alone. Each slot indexes
// the retained submeshes in the ordinary SNAN, not the unfiltered MODS array.
// Keep names instead of physical SATL indices so repacking cannot retarget a slot.
struct LandscapeBinding
{
    uint32_t baseFormId{}, meshIndex{};
    uint64_t sourceHash{};
    uint32_t slot{}, materialCount{};
    char diffuse[272]{}, normal[272]{};
    bool operator==(const LandscapeBinding &) const = default;
};
static_assert(sizeof(LandscapeBinding) == 568 && std::is_trivially_copyable_v<LandscapeBinding>);

using LandscapeBindings = std::vector<LandscapeBinding>;
// Scan-only outcome. "cutouts" holds new diffuse paths used by an alpha-tested slot.
struct LandscapeReport
{
    std::set<std::string> cutouts;
    std::map<std::string, size_t> rejected; // Reason and number of bases that kept their original materials.
};
LandscapeBindings PrepareLandscapeTextures(const SwldWorldData &world, const world::VirtualFileSystem &vfs,
                                           LandscapeReport *report = nullptr);
void AppendLandscapePaths(std::vector<std::string> &ordered, const LandscapeBindings &bindings, bool diffuse);
// Count only original consumers. A binding never overrides the fit of a pre-existing cutout.
std::vector<std::string> OpaqueLandscapeUses(const LandscapeBindings &bindings, const SwldWorldData &world,
                                              const WorldCookManifest &manifest,
                                              const std::set<std::string> &cutouts = {});
// All-or-none per base, after both atlases are finalized.
size_t ResolveLandscapeTextures(LandscapeBindings &bindings, const SwldWorldData &world,
                                const WorldCookManifest &manifest, const SnanTextureAtlas &diffuse,
                                const SnanTextureAtlas &normal);
void SaveLandscapeTextures(const std::filesystem::path &file, const LandscapeBindings &bindings,
                           const SwldWorldData &world, const WorldCookManifest &manifest, uint32_t snowColor = 0);
LandscapeBindings LoadLandscapeTextures(const std::filesystem::path &file, const SwldWorldData &world,
                                         const WorldCookManifest &manifest, uint32_t *snowColor = nullptr);
} // namespace snan::pipeline
