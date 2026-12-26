#pragma once

#include "core/SnanFormat.h"
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace snan::viewer
{
    // DagBuilder appends one independent contiguous group range per submesh.
    // For exactly two materials the global boundary and bark side fit in one
    // word. Zero keeps the original cut. No vertices or page reads are needed.
    // The caller additionally requires an actual tree placement in a world cell.
    [[nodiscard]] inline std::uint32_t TreeSupportSplit(const SnanAsset& a, std::uint32_t groupBase,
                                                        float localHeight) noexcept
    {
        if (a.materials.size() != 2 || a.submeshes.size() != 2 ||
            !std::isfinite(localHeight) || localHeight < 512.0f) {
            return 0;
        }
        const auto& first = a.submeshes[0];
        const auto& second = a.submeshes[1];
        if (first.materialIndex > 1 || second.materialIndex > 1 || first.materialIndex == second.materialIndex ||
            !first.groupCount || !second.groupCount || first.groupOffset || first.clusterOffset ||
            first.groupCount != second.groupOffset || first.clusterCount != second.clusterOffset ||
            std::size_t(second.groupOffset) + second.groupCount != a.groups.size() ||
            std::size_t(second.clusterOffset) + second.clusterCount != a.clusters.size() ||
            std::uint64_t(groupBase) + a.groups.size() > 0x7FFFFFFFu) {
            return 0;
        }

        constexpr std::uint32_t leaf = kMaterialFlagFoliage | kMaterialFlagAlphaTest | kMaterialFlagDoubleSided;
        const auto f0 = a.materials[first.materialIndex].flags;
        const auto f1 = a.materials[second.materialIndex].flags;
        const bool firstIsLeaf = (f0 & leaf) == leaf;
        if (((f0 | f1) & kMaterialFlagAlphaBlend) != 0 ||
            !((firstIsLeaf && !(f1 & kMaterialFlagFoliage)) ||
              ((f1 & leaf) == leaf && !(f0 & kMaterialFlagFoliage)))) {
            return 0;
        }

        // A tighter owner must never disagree with a coarser cluster testing
        // that group for refinement. Fall back on unusual topology, including
        // a mixed-material group or a refinement crossing the split.
        for (const auto& sub : a.submeshes) {
            const bool foliage = (a.materials[sub.materialIndex].flags & kMaterialFlagFoliage) != 0;
            const auto groupEnd = std::size_t(sub.groupOffset) + sub.groupCount;
            const auto clusterEnd = std::size_t(sub.clusterOffset) + sub.clusterCount;
            std::size_t next = sub.clusterOffset;
            for (std::size_t i = sub.groupOffset; i < groupEnd; ++i) {
                const auto& group = a.groups[i];
                const auto end = std::size_t(group.clusterOffset) + group.clusterCount;
                if (!group.clusterCount || group.clusterOffset != next || end > clusterEnd ||
                    !std::isfinite(group.error) || group.error < 0.0f) {
                    return 0;
                }
                for (; next < end; ++next) {
                    const auto& c = a.clusters[next];
                    if (c.parentGroup != i || UnpackClusterMaterial(c.packedMeta) != sub.materialIndex ||
                        ((UnpackClusterFlags(c.packedMeta) & kClusterFlagFoliage) != 0) != foliage ||
                        c.refinedGroup < -1) {
                        return 0;
                    }
                    if (c.refinedGroup >= 0) {
                        const auto child = static_cast<std::size_t>(c.refinedGroup);
                        if (child < sub.groupOffset || child >= i || a.groups[child].error > group.error) {
                            return 0;
                        }
                    }
                }
            }
            if (next != clusterEnd) {
                return 0;
            }
        }
        // A leaf in the first range means the upper range is support.
        return ((groupBase + second.groupOffset) << 1u) | (firstIsLeaf ? 1u : 0u);
    }
}
