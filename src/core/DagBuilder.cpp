#include "core/DagBuilder.h"
#include "core/Quantization.h"

#include <cassert>
#include <cfloat>
#include <limits>
#include <span>
#include <stdexcept>
#include <meshoptimizer.h>
#define CLUSTERLOD_IMPLEMENTATION
#include <clusterlod.h>

namespace snan
{
namespace
{
using V3 = std::array<float, 3>;
V3 sub(V3 a, V3 b)
{
    return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
}
V3 mul(V3 a, float s)
{
    return {a[0] * s, a[1] * s, a[2] * s};
}
float dot(V3 a, V3 b)
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}
V3 cross(V3 a, V3 b)
{
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}
V3 unit(V3 a, V3 fallback)
{
    float len = std::sqrt(dot(a, a));
    return len > 0 && std::isfinite(len) ? mul(a, 1.f / len) : fallback;
}

template <class T> T narrow(size_t n)
{
    if (n > static_cast<size_t>(std::numeric_limits<T>::max()))
        throw std::length_error("Geometry exceeds SNAN index range");
    return static_cast<T>(n);
}

struct Box
{
    V3 lo{FLT_MAX, FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    void include(const float *p)
    {
        for (int k = 0; k < 3; ++k)
        {
            lo[k] = std::min(lo[k], p[k]);
            hi[k] = std::max(hi[k], p[k]);
        }
    }
    void store(float *minCorner, float *maxCorner) const
    {
        std::copy(lo.begin(), lo.end(), minCorner);
        std::copy(hi.begin(), hi.end(), maxCorner);
    }
};

void prepare(const RawSubmeshInput &input, std::vector<RawVertex> &vertices, std::vector<unsigned> &indices)
{
    if (input.indices.empty() || input.indices.size() % 3 || input.vertices.empty())
        throw std::invalid_argument("Expected indexed triangles in " + input.name);
    narrow<unsigned>(input.vertices.size());
    narrow<unsigned>(input.indices.size());
    for (auto i : input.indices)
        if (i >= input.vertices.size())
            throw std::invalid_argument("Triangle index outside vertex array");
    for (const auto &v : input.vertices)
    {
        auto finite = [](auto &a) { return std::ranges::all_of(a, [](float f) { return std::isfinite(f); }); };
        if (!finite(v.position) || !finite(v.normal) || !finite(v.tangent) || !finite(v.uv) ||
            !std::isfinite(v.tangentSign))
            throw std::invalid_argument("Non-finite vertex");
    }

    const bool missingNormals =
        std::ranges::any_of(input.vertices, [](const auto &v) { return v.normal == V3{}; });
    const bool missingTangents =
        std::ranges::any_of(input.vertices, [](const auto &v) { return v.tangent == V3{}; });
    std::vector<RawVertex> wedges;
    const unsigned *sourceIndices = input.indices.data();
    if (missingNormals || missingTangents)
    {
        // Mirrored UVs may need opposite signs at corners that formerly shared an index.
        if (input.indices.size() >= (3ull << 30))
            throw std::length_error("Too many corners for tangent generation");
        wedges.reserve(input.indices.size());
        for (auto i : input.indices)
            wedges.push_back(input.vertices[i]);
        sourceIndices = nullptr;
    }
    else
    {
        wedges = input.vertices;
    }
    std::vector<V3> generatedNormals;
    if (missingNormals)
    {
        generatedNormals.resize(wedges.size());
        meshopt_generateNormals(generatedNormals.front().data(), input.indices.data(), input.indices.size(),
                                input.vertices.front().position.data(), input.vertices.size(), sizeof(RawVertex),
                                1.04719755f, 0);
    }
    for (size_t i = 0; i < wedges.size(); ++i)
    {
        auto &v = wedges[i];
        if (missingNormals && v.normal == V3{})
            v.normal = generatedNormals[i];
        v.normal = unit(v.normal, {0, 0, 1});
    }
    std::vector<std::array<float, 4>> generatedTangents;
    if (missingTangents)
    {
        generatedTangents.resize(wedges.size());
        const auto &v = wedges.front();
        meshopt_generateTangents(generatedTangents.front().data(), nullptr, wedges.size(), v.position.data(),
                                 wedges.size(), sizeof(RawVertex), v.normal.data(), sizeof(RawVertex), v.uv.data(),
                                 sizeof(RawVertex), meshopt_TangentCompatible);
    }
    for (size_t i = 0; i < wedges.size(); ++i)
    {
        auto &v = wedges[i];
        if (missingTangents && v.tangent == V3{})
        {
            std::copy_n(generatedTangents[i].data(), 3, v.tangent.data());
            v.tangentSign = generatedTangents[i][3];
        }
        V3 axis = std::abs(v.normal[0]) < 0.9f ? V3{1, 0, 0} : V3{0, 1, 0};
        v.tangent =
            unit(sub(v.tangent, mul(v.normal, dot(v.normal, v.tangent))), unit(cross(axis, v.normal), {0, 1, 0}));
    }
    // Compare complete wedges, including handedness and color, to retain seams.
    static_assert(sizeof(RawVertex) == 12 * sizeof(float) + sizeof(uint32_t));
    std::vector<unsigned> remap(wedges.size());
    auto count = meshopt_generateVertexRemap(remap.data(), sourceIndices, input.indices.size(), wedges.data(),
                                             wedges.size(), sizeof(RawVertex));
    vertices.resize(count);
    indices.resize(input.indices.size());
    meshopt_remapVertexBuffer(vertices.data(), wedges.data(), wedges.size(), sizeof(RawVertex), remap.data());
    meshopt_remapIndexBuffer(indices.data(), sourceIndices, indices.size(), remap.data());
}

SnanGpuVertex pack(const RawVertex &v)
{
    SnanGpuVertex result{};
    std::copy_n(v.position.data(), 3, result.pos);
    result.octNormal = EncodeOctahedralSnorm16(v.normal[0], v.normal[1], v.normal[2]);
    result.octTangent = EncodeOctahedralSnorm16(v.tangent[0], v.tangent[1], v.tangent[2]);
    result.uvHalf = PackHalf2(v.uv[0], v.uv[1]);
    result.colorRgba8 = v.color;
    result.aux = (255u << 8) | unsigned(v.tangentSign < 0);
    return result;
}

// Material boundaries never enter the same simplification group. Lock shared
// positions on both sides so independently selected cuts meet along the seam.
// Remap a position to its first occurrence, treating +0 and -0 alike. If the
// first occurrence predates this submesh, the position belongs to both.
std::vector<unsigned char> sharedPositions(const std::vector<RawSubmeshInput> &submeshes, size_t count)
{
    if (submeshes.size() < 2 || !count)
        return {};
    narrow<unsigned>(count);
    std::vector<V3> positions;
    positions.reserve(count);
    for (const auto &input : submeshes)
        for (const auto &v : input.vertices)
            positions.push_back(v.position);
    std::vector<unsigned> first(count);
    meshopt_generatePositionRemap(first.data(), positions.front().data(), count, sizeof(V3));

    std::vector<unsigned char> locks(count);
    size_t start = 0;
    for (const auto &input : submeshes)
    {
        for (auto index : std::span(first).subspan(start, input.vertices.size()))
            if (index < start)
                locks[index] = meshopt_SimplifyVertex_Lock;
        start += input.vertices.size();
    }
    for (size_t i = 0; i < count; ++i)
        locks[i] = locks[first[i]];
    return locks;
}

void appendSubmesh(SnanAsset &asset, const RawSubmeshInput &input, const DagBuildConfig &config,
                   std::span<const unsigned char> shared)
{
    std::vector<RawVertex> vertices;
    std::vector<unsigned> indices;
    prepare(input, vertices, indices);
    std::vector<std::array<float, 5>> attributes;
    attributes.reserve(vertices.size());
    // Every level uses the same attributes. Only positions can change during dilation.
    std::vector<SnanGpuVertex> packed;
    packed.reserve(vertices.size());
    for (const auto &v : vertices)
    {
        attributes.push_back({v.normal[0], v.normal[1], v.normal[2], v.uv[0], v.uv[1]});
        packed.push_back(pack(v));
    }

    const auto flags = input.material.flags;
    std::vector<unsigned char> locks;
    // Collapsing disconnected panes can remove entire lit windows at subpixel
    // geometric error. Keep small sets intact without pinning a whole facade.
    if ((flags & kMaterialFlagExternalGlow) && indices.size() <= 3 * 2 * kMaxClusterTriangles)
        locks.assign(vertices.size(), meshopt_SimplifyVertex_Lock);
    else if (!shared.empty())
    {
        // Preparation may split a corner for generated tangents, or weld wedges
        // together. Each resulting vertex has the position of its input corner.
        locks.resize(vertices.size());
        for (size_t i = 0; i < indices.size(); ++i)
            locks[indices[i]] = shared[input.indices[i]];
    }
    float weights[]{config.normalWeight, config.normalWeight, config.normalWeight, config.uvWeight,
                    config.uvWeight};
    clodMesh mesh{indices.data(),
                  indices.size(),
                  vertices.size(),
                  vertices.front().position.data(),
                  sizeof(RawVertex),
                  attributes.front().data(),
                  sizeof(attributes.front()),
                  locks.data(),
                  weights,
                  5,
                  0x1f};
    auto opts = clodDefaultConfig(config.maxTriangles);
    // Keep stalled partitions as terminal groups to preserve edge-collapse topology.
    opts.simplify_fallback_sloppy = false;
    opts.max_vertices = config.maxVertices;
    opts.partition_size = config.partitionSize;
    opts.simplify_ratio = config.simplifyRatio;
    opts.simplify_dilate_borders = config.foliageBorderDilation || (flags & kMaterialFlagFoliage);

    uint8_t clusterFlags = 0;
    if (flags & kMaterialFlagAlphaTest)
        clusterFlags |= kClusterFlagAlphaTest;
    if (flags & kMaterialFlagDoubleSided)
        clusterFlags |= kClusterFlagDoubleSided;
    if (flags & kMaterialFlagFoliage)
    {
        clusterFlags |= kClusterFlagFoliage;
        asset.flags |= kAssetFlagFoliage;
    }
    if (input.hasVertexColors || (flags & kMaterialFlagVertexColor))
        asset.flags |= kAssetFlagHasVertexColors;
    asset.flags |= kAssetFlagHasTangents;
    SnanSubmeshRecord record;
    record.materialIndex = narrow<uint16_t>(asset.materials.size());
    record.groupOffset = narrow<unsigned>(asset.groups.size());
    record.clusterOffset = narrow<unsigned>(asset.clusters.size());
    record.bvhNodeOffset = narrow<unsigned>(asset.bvhNodes.size());
    std::vector<clodGroup> hierarchyGroups;
    Box submeshBox;
    clodBuild(opts, mesh, [&](clodGroup g, const clodCluster *first, size_t count) {
        const int globalId = narrow<int>(asset.groups.size());
        SnanGpuGroup group{};
        std::copy_n(g.simplified.center, 3, group.center);
        group.radius = g.simplified.radius;
        group.error = g.simplified.error;
        group.clusterOffset = narrow<unsigned>(asset.clusters.size());
        group.clusterCount = narrow<unsigned>(count);
        group.depth = narrow<uint8_t>(g.depth);
        record.levelCount = std::max(record.levelCount, group.depth + 1);
        for (const auto &c : std::span(first, count))
        {
            SnanGpuCluster dst{};
            dst.parentGroup = globalId;
            dst.refinedGroup = c.refined; // callback returns global ids directly
            if (c.refined >= 0)
                group.error = std::max(group.error, asset.groups[c.refined].error);
            dst.vertexOffset = narrow<unsigned>(asset.vertices.size());
            dst.triangleOffset = narrow<unsigned>(asset.packedTriangles.size());
            unsigned localVerts[kMaxClusterVertices];
            unsigned char localIndices[kMaxClusterTriangles * 3];
            auto vc = clodLocalIndices(localVerts, localIndices, c.indices, c.index_count);
            dst.packedCounts = PackClusterCounts(narrow<uint16_t>(vc), narrow<uint16_t>(c.index_count / 3));
            auto metaFlags = clusterFlags;
            if (g.simplified.error == FLT_MAX)
                metaFlags |= kClusterFlagTerminalRoot;
            dst.packedMeta = PackClusterMeta(static_cast<uint16_t>(record.materialIndex),
                                             static_cast<uint8_t>(group.depth), metaFlags);
            // Dilation changes mesh positions after this callback. Snapshot this level now.
            Box box;
            for (auto index : std::span(localVerts, vc))
            {
                const auto &v = vertices[index];
                asset.vertices.push_back(packed[index]);
                if (opts.simplify_dilate_borders)
                    std::copy_n(v.position.data(), 3, asset.vertices.back().pos);
                box.include(v.position.data());
            }
            box.store(dst.aabbMin, dst.aabbMax);
            submeshBox.include(dst.aabbMin);
            submeshBox.include(dst.aabbMax);
            for (size_t i = 0; i < c.index_count; i += 3)
                asset.packedTriangles.push_back(
                    PackTriangle(localIndices[i], localIndices[i + 1], localIndices[i + 2]));
            auto bounds = meshopt_computeClusterBounds(c.indices, c.index_count, mesh.vertex_positions,
                                                       mesh.vertex_count, mesh.vertex_positions_stride);
            auto sphere = meshopt_computeSphereBounds(asset.vertices[dst.vertexOffset].pos, vc,
                                                      sizeof(SnanGpuVertex), nullptr, 0);
            std::copy_n(sphere.center, 3, dst.center);
            dst.radius = sphere.radius;
            std::copy_n(bounds.cone_apex, 3, dst.coneApex);
            dst.packedCone = PackConeSnorm8(
                bounds.cone_axis_s8[0], bounds.cone_axis_s8[1], bounds.cone_axis_s8[2],
                flags & (kMaterialFlagDoubleSided | kMaterialFlagFoliage) ? 127 : bounds.cone_cutoff_s8);
            asset.clusters.push_back(dst);
        }
        g.simplified.error = group.error;
        hierarchyGroups.push_back(g);
        asset.groups.push_back(group);
        return globalId;
    });

    record.groupCount = narrow<unsigned>(hierarchyGroups.size());
    record.clusterCount = narrow<unsigned>(asset.clusters.size() - record.clusterOffset);
    if (!record.groupCount)
        throw std::runtime_error("No meshlets produced for " + input.name);
    constexpr size_t width = 4;
    std::vector<clodNode> nodes(clodBuildHierarchyBound(record.groupCount, width, record.levelCount));
    nodes.resize(
        clodBuildHierarchy(nodes.data(), hierarchyGroups.data(), record.groupCount, width, record.levelCount));
    record.bvhNodeCount = narrow<unsigned>(nodes.size());
    for (const auto &node : nodes)
    {
        SnanGpuBvhNode dst{};
        std::copy_n(node.bounds.center, 3, dst.center);
        dst.radius = node.bounds.radius;
        dst.error = node.bounds.error;
        dst.groupIndex = node.group < 0 ? -1 : narrow<int>(size_t(record.groupOffset) + node.group);
        dst.childCount = node.child_count;
        if (dst.childCount)
            dst.childOffset = narrow<unsigned>(size_t(record.bvhNodeOffset) + node.child_offset);
        asset.bvhNodes.push_back(dst);
    }
    submeshBox.store(record.aabbMin, record.aabbMax);
    asset.submeshes.push_back(record);
    asset.materials.push_back(input.material);
}
} // namespace

bool BuildSnanAsset(const std::vector<RawSubmeshInput> &submeshes, const DagBuildConfig &config,
                    SnanAsset &outAsset, std::string *outError)
{
    try
    {
        if (submeshes.empty())
            throw std::invalid_argument("Asset has no submeshes");
        if (config.maxVertices < 3 || config.maxVertices > kMaxClusterVertices || config.maxTriangles < 4 ||
            config.maxTriangles > kMaxClusterTriangles || !config.partitionSize ||
            !(config.simplifyRatio > 0 && config.simplifyRatio < 1) || !std::isfinite(config.normalWeight) ||
            !std::isfinite(config.uvWeight) || config.normalWeight < 0 || config.uvWeight < 0)
            throw std::invalid_argument("Invalid DAG build configuration");
        SnanAsset result;
        Box box;
        size_t vertexCount = 0, triangleCount = 0;
        for (const auto &input : submeshes)
        {
            vertexCount += input.vertices.size();
            triangleCount += input.indices.size() / 3;
        }
        // At the default simplification ratio the coarser levels add roughly one
        // more copy of the source geometry. The actual count depends on the cuts.
        result.vertices.reserve(std::min(vertexCount, triangleCount * 3) * 2);
        result.packedTriangles.reserve(triangleCount * 2);
        const auto locks = sharedPositions(submeshes, vertexCount);
        std::span shared(locks);
        for (const auto &input : submeshes)
        {
            const auto count = shared.empty() ? 0 : input.vertices.size();
            appendSubmesh(result, input, config, shared.first(count));
            shared = shared.subspan(count);
            box.include(result.submeshes.back().aabbMin);
            box.include(result.submeshes.back().aabbMax);
        }
        box.store(result.aabbMin, result.aabbMax);
        auto bounds = meshopt_computeSphereBounds(result.vertices.front().pos, result.vertices.size(),
                                                  sizeof(SnanGpuVertex), nullptr, 0);
        std::copy_n(bounds.center, 3, result.boundingSphere);
        result.boundingSphere[3] = bounds.radius;
        auto validation = ValidateSnanAsset(result);
        if (!validation.ok)
            throw std::runtime_error(validation.error);
        outAsset = std::move(result);
        return true;
    }
    catch (const std::exception &e)
    {
        if (outError)
            *outError = e.what();
        return false;
    }
}
} // namespace snan
