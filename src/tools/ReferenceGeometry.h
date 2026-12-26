#pragma once

// Offline only. The game, cooker and on-disk meshes never enter this path.
#include "viewer/SceneBuilder.h"
#include <algorithm>
#include <limits>
#include <stdexcept>

namespace snan::reference {

// The original clusters are those with no refinement link. A zero screen
// error threshold is insufficient (a planar simplification can cost zero).
// Keep original vertex and triangle offsets, including their UVs and colors.
// The GPU uses group lists, so no spatial BVH is needed for this single cut.
inline void KeepOriginalClusters(SnanAsset& a) {
    const auto valid = ValidateSnanAsset(a);
    if (!valid.ok) throw std::runtime_error("Invalid reference asset: " + valid.error);
    std::vector<SnanGpuGroup> groups;
    std::vector<SnanGpuCluster> clusters;
    std::size_t next = 0;
    for (auto& sub : a.submeshes) {
        if (sub.clusterOffset != next)
            throw std::runtime_error("Reference requires disjoint contiguous submesh ranges");
        const auto end = next + sub.clusterCount;
        sub.clusterOffset = static_cast<std::uint32_t>(clusters.size());
        sub.groupOffset = static_cast<std::uint32_t>(groups.size());
        sub.bvhNodeOffset = sub.bvhNodeCount = 0;
        sub.levelCount = 1;
        for (; next < end; ++next) {
            auto c = a.clusters[next];
            if (c.refinedGroup >= 0) continue;
            if (c.refinedGroup != -1 || UnpackClusterMaterial(c.packedMeta) != sub.materialIndex)
                throw std::runtime_error("Inconsistent source cluster in reference");
            if ((clusters.size() - sub.clusterOffset) % 32 == 0) {
                SnanGpuGroup g{};
                std::copy_n(a.boundingSphere, 3, g.center);
                g.radius = a.boundingSphere[3];
                g.error = std::numeric_limits<float>::max();
                g.clusterOffset = static_cast<std::uint32_t>(clusters.size());
                groups.push_back(g);
            }
            c.parentGroup = static_cast<std::uint32_t>(groups.size() - 1);
            ++groups.back().clusterCount;
            clusters.push_back(c);
        }
        sub.clusterCount = static_cast<std::uint32_t>(clusters.size()) - sub.clusterOffset;
        sub.groupCount = static_cast<std::uint32_t>(groups.size()) - sub.groupOffset;
        if (!sub.clusterCount) throw std::runtime_error("Reference submesh has no original clusters");
    }
    if (next != a.clusters.size() || clusters.empty())
        throw std::runtime_error("Reference cannot account for all cluster ranges");
    a.bvhNodes.clear();
    a.groups = std::move(groups);
    a.clusters = std::move(clusters);
}

struct Cost {
    std::uint64_t triangles{}, clusters{};
};

// Reserve space against the sum of *all* levels, even for the adaptive
// control. This gives both passes identical batch boundaries, independently
// of frustum, camera jitter, occlusion, the selected cut or cell ownership.
// The original cell mask stays intact. Replace each authored condition by
// a one-based batch bit only after resolving it against the source catalog.
inline std::uint32_t PlanBatches(viewer::Scene& scene, std::span<const std::uint32_t> conditions,
                                 Cost limit = {16u << 20, 1u << 19}) {
    if (scene.diskStore) throw std::runtime_error("Reference requires complete geometry");
    std::vector<Cost> costs;
    for (const auto& asset : scene.assets) {
        Cost cost{0, asset.clusters.size()};
        for (const auto& c : asset.clusters) cost.triangles += UnpackClusterTriangleCount(c.packedCounts);
        costs.push_back(cost);
    }
    std::erase_if(scene.instances, [&](const auto& i) {
        if (!i.condition) return false;
        const auto bit = i.condition - 1;
        if (bit / 32 >= conditions.size()) throw std::runtime_error("Reference condition has no source bit");
        return (conditions[bit / 32] & (1u << (bit % 32))) == 0;
    });
    if (scene.instances.empty()) throw std::runtime_error("No visible reference placements");
    Cost used{};
    std::uint32_t batch = 1;
    for (auto& i : scene.instances) {
        const auto cost = costs.at(i.assetIndex);
        if (!cost.triangles || cost.triangles > limit.triangles || cost.clusters > limit.clusters)
            throw std::runtime_error("Reference placement exceeds batch limits");
        if (used.triangles + cost.triangles > limit.triangles || used.clusters + cost.clusters > limit.clusters) {
            used = {};
            ++batch;
        }
        i.condition = batch;
        used.triangles += cost.triangles;
        used.clusters += cost.clusters;
    }
    return batch;
}
} // namespace snan::reference
