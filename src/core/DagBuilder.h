#pragma once

#include "core/SnanFormat.h"
#include <array>

namespace snan
{
struct RawVertex
{
    std::array<float, 3> position{}, normal{}, tangent{};
    float tangentSign = 1;
    std::array<float, 2> uv{};
    std::uint32_t color = 0xffffffffu;
};

struct RawSubmeshInput
{
    std::vector<RawVertex> vertices;
    std::vector<std::uint32_t> indices;
    SnanMaterialRecord material;
    std::string name;
    bool hasVertexColors = false;
    bool sphereNormals = false; // grass only: effect lighting flag, keeps authored rounded normals
};

struct DagBuildConfig
{
    unsigned maxVertices = kMaxClusterVertices;
    unsigned maxTriangles = kMaxClusterTriangles;
    unsigned partitionSize = 16;
    float simplifyRatio = 0.5f;
    float normalWeight = 0.5f;
    float uvWeight = 1.f;
    bool foliageBorderDilation = false; // Force dilation even for untagged materials.
};

[[nodiscard]] bool BuildSnanAsset(const std::vector<RawSubmeshInput> &submeshes, const DagBuildConfig &config,
                                  SnanAsset &outAsset, std::string *outError = nullptr);
} // namespace snan
