#include "core/DagBuilder.h"
#include "core/NifLoader.h"
#include "core/Quantization.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>
#include <algorithm>
#include <bit>
#include <cfloat>
#include <chrono>
#include <cwctype>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <numbers>
#include <random>
#include <set>
#include <span>
#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include <NifFile.hpp>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace fs = std::filesystem;
using namespace snan;
namespace
{
using V3 = std::array<float, 3>;
using Point = std::array<uint32_t, 3>;
constexpr float pi = std::numbers::pi_v<float>;
RawSubmeshInput terrain(unsigned n = 64)
{
    RawSubmeshInput mesh;
    for (unsigned y = 0; y <= n; ++y)
        for (unsigned x = 0; x <= n; ++x)
        {
            float u = float(x) / float(n), v = float(y) / float(n);
            RawVertex p;
            p.position = {u * 128 - 64, v * 128 - 64, 8 * std::sin(7 * u) * std::cos(11 * v)};
            p.uv = {u, v};
            mesh.vertices.push_back(p);
            if (x < n && y < n)
            {
                unsigned a = y * (n + 1) + x, b = a + n + 1;
                mesh.indices.insert(mesh.indices.end(), {a, a + 1, b, a + 1, b + 1, b});
            }
        }
    return mesh;
}
RawSubmeshInput sphere()
{
    constexpr unsigned slices = 96, stacks = 48;
    RawSubmeshInput mesh;
    mesh.vertices.push_back({{0, 0, 64}});
    for (unsigned j = 1; j < stacks; ++j)
        for (unsigned i = 0; i < slices; ++i)
        {
            float lat = pi * float(j) / stacks, ang = 2 * pi * float(i) / slices;
            RawVertex v;
            v.normal = {std::sin(lat) * std::cos(ang), std::sin(lat) * std::sin(ang), std::cos(lat)};
            for (int k = 0; k < 3; ++k)
                v.position[k] = 64 * v.normal[k];
            mesh.vertices.push_back(v);
        }
    unsigned south = static_cast<unsigned>(mesh.vertices.size());
    mesh.vertices.push_back({{0, 0, -64}});
    for (unsigned i = 0; i < slices; ++i)
    {
        unsigned next = (i + 1) % slices;
        mesh.indices.insert(mesh.indices.end(), {0, 1 + i, 1 + next});
        for (unsigned j = 1; j < stacks - 1; ++j)
        {
            unsigned a = 1 + (j - 1) * slices + i, b = a - i + next;
            mesh.indices.insert(mesh.indices.end(), {a, a + slices, b, b, a + slices, b + slices});
        }
        mesh.indices.insert(mesh.indices.end(), {south - slices + i, south, south - slices + next});
    }
    return mesh;
}
SnanAsset build(const std::vector<RawSubmeshInput> &meshes, DagBuildConfig cfg = {})
{
    SnanAsset asset;
    std::string err;
    bool success = BuildSnanAsset(meshes, cfg, asset, &err);
    INFO(err);
    REQUIRE(success);
    REQUIRE(ValidateSnanAsset(asset).ok);
    return asset;
}

struct TempDir
{
    fs::path path;
    TempDir()
    {
        do
        {
            path = fs::temp_directory_path() / ("snan-test-" + std::to_string(std::random_device{}()));
        } while (!fs::create_directory(path));
    }
    ~TempDir()
    {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};
std::vector<char> bytes(const fs::path &p)
{
    std::ifstream file(p, std::ios::binary | std::ios::ate);
    REQUIRE(file.good());
    auto len = file.tellg();
    std::vector<char> data(static_cast<size_t>(len));
    file.seekg(0);
    REQUIRE(file.read(data.data(), len).good());
    return data;
}
uintmax_t roundTrip(const SnanAsset &asset, const fs::path &dir)
{
    auto a = dir / "original.snan", b = dir / "loaded.snan";
    REQUIRE(SaveSnanFile(a, asset));
    SnanAsset loaded;
    REQUIRE(LoadSnanFile(a, loaded));
    REQUIRE(SaveSnanFile(b, loaded));
    bool identical = bytes(a) == bytes(b);
    REQUIRE(identical);
    return fs::file_size(a);
}

template <class Fn> void triangles(const SnanAsset &asset, const SnanGpuCluster &c, Fn fn)
{
    for (auto packed :
         std::span(asset.packedTriangles).subspan(c.triangleOffset, UnpackClusterTriangleCount(c.packedCounts)))
    {
        std::array<V3, 3> p{};
        for (unsigned j = 0; j < 3; ++j)
        {
            unsigned vertex = c.vertexOffset + ((packed >> (j * 8)) & 255);
            std::copy_n(asset.vertices[vertex].pos, 3, p[j].data());
        }
        fn(p);
    }
}

bool selected(const SnanAsset &asset, const SnanGpuCluster &c, float distance)
{
    auto over = [&](const SnanGpuGroup &g) {
        float z = 64 + distance - g.center[2];
        float d = std::sqrt(g.center[0] * g.center[0] + g.center[1] * g.center[1] + z * z);
        return g.error / std::max(0.1f, d - g.radius) * 0.5f > 1.f / 1080;
    };
    return over(asset.groups[c.parentGroup]) && (c.refinedGroup < 0 || !over(asset.groups[c.refinedGroup]));
}

void verifyCuts(const SnanAsset &asset, bool openTerrain)
{
    // Directed edge incidence identifies cracks and T-junctions without epsilon welding.
    // Only the original four sides of the terrain can have an unpaired edge.
    size_t previous = SIZE_MAX, decreases = 0;
    bool sawMixedDepth = false;
    for (unsigned step = 0; step < 20; ++step)
    {
        float distance = 10.f * std::pow(20000.f, float(step) / 19.f);
        CAPTURE(step, distance);
        struct Incidence
        {
            unsigned count{};
            int balance{};
        };
        std::map<std::pair<Point, Point>, Incidence> edges;
        size_t count = 0;
        std::set<unsigned> depths;
        for (const auto &c : asset.clusters)
        {
            if (!selected(asset, c, distance))
                continue;
            depths.insert(UnpackClusterLodLevel(c.packedMeta));
            triangles(asset, c, [&](const auto &p) {
                ++count;
                for (unsigned e = 0; e < 3; ++e)
                {
                    auto a = std::bit_cast<Point>(p[e]), b = std::bit_cast<Point>(p[(e + 1) % 3]);
                    auto &incidence = edges[std::minmax(a, b)];
                    ++incidence.count;
                    incidence.balance += a < b ? 1 : -1;
                }
            });
        }
        size_t cracks = 0;
        for (const auto &[edge, incidence] : edges)
        {
            if (incidence.count == 2 && incidence.balance == 0)
                continue;
            auto a = std::bit_cast<V3>(edge.first), b = std::bit_cast<V3>(edge.second);
            bool exterior = (a[0] == b[0] && std::abs(a[0]) == 64) || (a[1] == b[1] && std::abs(a[1]) == 64);
            if (!(openTerrain && exterior && incidence.count == 1))
            {
                std::cerr << "Unmatched edge " << a[0] << "," << a[1] << " to " << b[0] << "," << b[1]
                          << " incidence " << incidence.count << "/" << incidence.balance << '\n';
                ++cracks;
            }
        }
        REQUIRE(cracks == 0);
        REQUIRE(count > 0);
        REQUIRE(count <= previous);
        if (step && count < previous)
            ++decreases;
        sawMixedDepth |= depths.size() > 1;
        previous = count;
    }
    REQUIRE(decreases >= 2);
    REQUIRE(sawMixedDepth);
}

RawSubmeshInput cards()
{
    RawSubmeshInput mesh;
    mesh.material.flags = kMaterialFlagAlphaTest | kMaterialFlagFoliage | kMaterialFlagDoubleSided;
    for (unsigned card = 0; card < 12; ++card)
    {
        unsigned base = static_cast<unsigned>(mesh.vertices.size());
        float x = float(card % 4) * 3, y = float(card / 4) * 3;
        mesh.vertices.push_back({{x, y, 0}});
        constexpr unsigned rim = 64;
        for (unsigned i = 0; i < rim; ++i)
        {
            float angle = 2 * pi * float(i) / rim;
            mesh.vertices.push_back({{x + std::cos(angle), y + std::sin(angle), 0}});
            mesh.indices.insert(mesh.indices.end(), {base, base + 1 + i, base + 1 + (i + 1) % rim});
        }
    }
    return mesh;
}
float areaAtLevel(const SnanAsset &asset, unsigned depth)
{
    float area = 0;
    for (const auto &c : asset.clusters)
    {
        if (UnpackClusterLodLevel(c.packedMeta) != depth)
            continue;
        triangles(asset, c, [&](const auto &p) {
            area += 0.5f * std::abs((p[1][0] - p[0][0]) * (p[2][1] - p[0][1]) -
                                    (p[1][1] - p[0][1]) * (p[2][0] - p[0][0]));
        });
    }
    return area;
}
} // namespace

TEST_CASE("GPU attribute quantization round trips")
{
    for (unsigned h = 0; h <= 0xffff; ++h)
    {
        if ((h & 0x7c00) == 0x7c00 && (h & 0x03ff))
            continue;
        if (FloatToHalf(HalfToFloat(static_cast<uint16_t>(h))) != h)
            FAIL("Half pattern " << h);
    }
    REQUIRE(std::isnan(HalfToFloat(FloatToHalf(NAN))));
    for (const auto &v :
         std::vector<V3>{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {0, 0, -1}, {-.6f, 0, -.8f}, {-.48f, .64f, .6f}})
    {
        auto r = DecodeOctahedralSnorm16(EncodeOctahedralSnorm16(v[0], v[1], v[2]));
        for (int j = 0; j < 3; ++j)
            REQUIRE(std::abs(r[j] - v[j]) < 0.0001f);
    }
    REQUIRE(PackTriangle(63, 7, 31) == 0x1f073fu);
    REQUIRE(PackConeSnorm8(-127, 0, 45, 127) == 0x7f2d0081u);
}

TEST_CASE("Terrain and sphere remain watertight through mixed-resolution cuts")
{
    bool openTerrain = false;
    SECTION("terrain")
    {
        openTerrain = true;
    }
    SECTION("sphere")
    {
    }
    DagBuildConfig cfg;
    cfg.partitionSize = 6;
    auto asset = build({openTerrain ? terrain() : sphere()}, cfg);
    REQUIRE(asset.submeshes.front().levelCount >= 2);
    REQUIRE(asset.groups.back().error == FLT_MAX);
    bool monotonic = true;
    for (const auto &c : asset.clusters)
        if (c.refinedGroup >= 0)
            monotonic &= asset.groups[c.parentGroup].error >= asset.groups[c.refinedGroup].error;
    REQUIRE(monotonic);
    verifyCuts(asset, openTerrain);
    TempDir temp;
    roundTrip(asset, temp.path);
}

TEST_CASE("One-cluster roots and global references survive submesh concatenation")
{
    auto asset = build({terrain(1), terrain(36)});
    const auto &first = asset.submeshes[0];
    REQUIRE(first.clusterCount == 1);
    REQUIRE(first.bvhNodeCount == 1);
    REQUIRE(asset.groups[0].error == FLT_MAX);
    REQUIRE(asset.clusters[0].refinedGroup == -1);
    REQUIRE(asset.bvhNodes[0].groupIndex == 0);
    for (const auto &s : asset.submeshes)
    {
        std::set<int> leaves;
        std::set<unsigned> nodes;
        auto traverse = [&](auto &&self, unsigned idx) -> void {
            REQUIRE(idx >= s.bvhNodeOffset);
            REQUIRE(idx < s.bvhNodeOffset + s.bvhNodeCount);
            REQUIRE(nodes.insert(idx).second);
            auto n = asset.bvhNodes[idx];
            if (n.groupIndex >= 0)
            {
                unsigned g = static_cast<unsigned>(n.groupIndex);
                REQUIRE(g >= s.groupOffset);
                REQUIRE(g < s.groupOffset + s.groupCount);
                REQUIRE(leaves.insert(n.groupIndex).second);
                auto group = asset.groups[g];
                REQUIRE(group.clusterOffset >= s.clusterOffset);
                REQUIRE(group.clusterOffset + group.clusterCount <= s.clusterOffset + s.clusterCount);
                for (auto &c : std::span(asset.clusters).subspan(group.clusterOffset, group.clusterCount))
                {
                    REQUIRE(c.parentGroup == g);
                    if (c.refinedGroup >= 0)
                    {
                        REQUIRE(static_cast<unsigned>(c.refinedGroup) >= s.groupOffset);
                        REQUIRE(static_cast<unsigned>(c.refinedGroup) < g);
                    }
                }
            }
            else
                for (unsigned i = 0; i < n.childCount; ++i)
                    self(self, n.childOffset + i);
        };
        for (unsigned level = 0; level < s.levelCount; ++level)
            traverse(traverse, s.bvhNodeOffset + level);
        REQUIRE(leaves.size() == s.groupCount);
        REQUIRE(nodes.size() == s.bvhNodeCount);
    }
}

TEST_CASE("Dilation preserves the silhouette area of alpha-tested foliage cards")
{
    auto input = cards();
    auto asset = build({input});
    auto levels = asset.submeshes[0].levelCount;
    REQUIRE(levels >= 2);
    for (const auto &c : asset.clusters)
        REQUIRE((c.packedCone >> 24) == 127);
    float original = areaAtLevel(asset, 0);
    REQUIRE(original == Catch::Approx(12 * 32.f * std::sin(2 * pi / 64)).epsilon(1e-5));
    input.material.flags = kMaterialFlagAlphaTest | kMaterialFlagDoubleSided;
    auto plain = build({input});
    float coarse = areaAtLevel(asset, 1), plainCoarse = areaAtLevel(plain, 1);
    REQUIRE(coarse > 0.97f * original);
    REQUIRE(coarse > plainCoarse);
}

TEST_CASE("Mirrored UVs split generated tangent frames at shared corners")
{
    RawSubmeshInput mesh;
    mesh.vertices = {{{0, 0, 0}}, {{1, 0, 0}}, {{0, 1, 0}}, {{0, -1, 0}}};
    mesh.vertices[1].uv = {1, 0};
    mesh.vertices[2].uv = {0, 1};
    mesh.vertices[3].uv = {0, 1};
    mesh.indices = {0, 1, 2, 1, 0, 3};
    auto asset = build({mesh});
    std::set<unsigned> signs;
    for (const auto &v : asset.vertices)
        if (v.pos[0] == 0 && v.pos[1] == 0)
        {
            signs.insert(v.aux & 1u);
            auto normal = DecodeOctahedralSnorm16(v.octNormal);
            REQUIRE(normal[2] > 0.999f);
        }
    REQUIRE(signs.size() == 2);
}

TEST_CASE("Material boundaries meet at bit-identical edges across independent DAGs")
{
    auto surface = terrain();
    RawSubmeshInput left, right;
    for (size_t i = 0; i < surface.indices.size(); i += 3)
    {
        float sumX = 0;
        for (size_t j = 0; j < 3; ++j)
            sumX += surface.vertices[surface.indices[i + j]].position[0];
        auto &part = sumX < 0 ? left : right;
        for (size_t j = 0; j < 3; ++j)
        {
            part.indices.push_back(static_cast<unsigned>(part.vertices.size()));
            part.vertices.push_back(surface.vertices[surface.indices[i + j]]);
        }
    }
    DagBuildConfig config;
    config.partitionSize = 6;
    auto asset = build({left, right}, config);
    // A signed zero from a mirrored transform must still lock every copy of
    // the same position, including corners split by tangent generation.
    for (auto &v : right.vertices)
        if (v.position[0] == 0)
            v.position[0] = -0.f;
    const auto mirrored = build({left, right}, config);
    REQUIRE(mirrored.packedTriangles == asset.packedTriangles);
    REQUIRE(mirrored.vertices.size() == asset.vertices.size());
    for (size_t i = 0; i < asset.vertices.size(); ++i)
        REQUIRE(std::ranges::equal(mirrored.vertices[i].pos, asset.vertices[i].pos));
    using Edge = std::pair<Point, Point>;
    std::set<Edge> original;
    for (unsigned y = 0; y < 64; ++y)
    {
        Point a = std::bit_cast<Point>(surface.vertices[y * 65 + 32].position);
        Point b = std::bit_cast<Point>(surface.vertices[(y + 1) * 65 + 32].position);
        original.insert(std::minmax(a, b));
    }
    for (unsigned step = 0; step < 20; ++step)
    {
        float distance = 10.f * std::pow(20000.f, float(step) / 19.f);
        for (const auto &submesh : asset.submeshes)
        {
            std::map<Edge, int> incidence;
            for (const auto &c : std::span(asset.clusters).subspan(submesh.clusterOffset, submesh.clusterCount))
            {
                if (!selected(asset, c, distance))
                    continue;
                triangles(asset, c, [&](const auto &p) {
                    for (unsigned i = 0; i < 3; ++i)
                    {
                        const auto &a = p[i];
                        const auto &b = p[(i + 1) % 3];
                        if (a[0] != 0 || b[0] != 0)
                            continue;
                        auto x = std::bit_cast<Point>(a), y = std::bit_cast<Point>(b);
                        incidence[std::minmax(x, y)] += x < y ? 1 : -1;
                    }
                });
            }
            std::set<Edge> boundary;
            for (const auto &[e, n] : incidence)
                if (n)
                    boundary.insert(e);
            bool lockedEdgesPreserved = boundary == original;
            CAPTURE(step, submesh.materialIndex);
            REQUIRE(lockedEdgesPreserved);
        }
    }
}

TEST_CASE("A non-finite SSE bitangent regenerates only its own frame", "[tangents]")
{
    nifly::NifFile file;
    file.Create(nifly::NiVersion::getSSE());
    const std::vector<nifly::Vector3> p{{0,0,0}, {1,0,0}, {0,1,0}}, n(3, {0,0,1});
    const std::vector<nifly::Vector2> uv{{0,0}, {1,0}, {0,1}};
    const std::vector<nifly::Triangle> indices{{0,1,2}};
    auto *shape = dynamic_cast<nifly::BSTriShape *>(file.CreateShapeFromData("Guard", &p, &indices, &uv, &n));
    REQUIRE(shape);
    file.CalcTangentsForShape(shape);
    REQUIRE(shape->vertData.size() == 3);
    shape->vertData[1].bitangentX = std::numeric_limits<float>::quiet_NaN();
    TempDir temp;
    const auto path = temp.path / "bad-bitangent.nif";
    REQUIRE(file.Save(path) == 0);
    std::vector<RawSubmeshInput> input;
    uint64_t hash{};
    REQUIRE(LoadNif(path, {}, input, hash));
    REQUIRE(input.size() == 1);
    REQUIRE(input.front().vertices.size() == 3);
    CHECK(input.front().vertices[0].tangent[0] > .999f);
    CHECK(input.front().vertices[1].tangent == V3{});
    CHECK(input.front().vertices[2].tangent[0] > .999f);
    const auto asset = build(input);
    REQUIRE_FALSE(asset.vertices.empty());
    for (const auto &v : asset.vertices)
        CHECK(DecodeOctahedralSnorm16(v.octTangent)[0] > .999f);
}

TEST_CASE("Authored Skyrim and generated tangent frames follow the same DDS axes", "[tangents]")
{
    // Rotated UVs. Increasing U runs along Y, increasing V runs along +/-X.
    for (bool legacy : {false, true})
    for (bool mirrored : {false, true})
    for (bool authored : {false, true})
    for (bool reflected : {false, true})
    {
        CAPTURE(legacy, mirrored, authored, reflected);
        nifly::NifFile file;
        file.Create(legacy ? nifly::NiVersion::getSK() : nifly::NiVersion::getSSE());
        const float x = mirrored ? -1.f : 1.f;
        const std::vector<nifly::Vector3> positions{{0,0,0}, {1,0,0}, {0,1,0}}, normals(3, {0,0,1});
        const std::vector<nifly::Vector2> uv{{0,0}, {0,x}, {1,0}};
        const std::vector<nifly::Triangle> tris{{0,1,2}};
        auto shape = file.CreateShapeFromData("Frame", &positions, &tris, &uv, &normals);
        REQUIRE(shape);
        // Nonuniform 90-degree rotation followed by a possible reflection.
        shape->transform.rotation = {0,-2,0, 3,0,0, 0,0,1};
        shape->transform.scale = reflected ? -2.f : 2.f;
        auto shader = dynamic_cast<nifly::BSLightingShaderProperty *>(file.GetShader(shape));
        REQUIRE(shader);
        shader->uvScale = {3.f, .5f};
        shader->uvOffset = {.125f, -.25f};
        if (authored)
            file.CalcTangentsForShape(shape);
        else
            shape->SetTangents(false);
        TempDir temp;
        auto path = temp.path / "frame.nif";
        REQUIRE(file.Save(path) == 0);
        std::vector<RawSubmeshInput> input;
        uint64_t hash{};
        REQUIRE(LoadNif(path, {}, input, hash));
        REQUIRE(input.size() == 1);
        REQUIRE(input[0].vertices.size() == 3);
        const float sign = reflected ? -1.f : 1.f;
        const auto &first = input[0].vertices[0];
        REQUIRE(first.uv == std::array<float, 2>{.125f, -.25f});
        if (authored)
            CHECK(first.tangent[0] * -sign > .999f);
        else
            CHECK(first.tangent == V3{});
        const auto asset = build(input);
        REQUIRE_FALSE(asset.vertices.empty());
        for (const auto &v : asset.vertices)
        {
            const auto t = DecodeOctahedralSnorm16(v.octTangent);
            const auto n = DecodeOctahedralSnorm16(v.octNormal);
            const float bY = (n[2] * t[0] - n[0] * t[2]) * ((v.aux & 1u) ? -1.f : 1.f);
            CHECK(n[2] * sign > .999f);
            CHECK(t[0] * -sign > .999f);
            CHECK(bY * x * sign > .999f);
        }
    }
}

TEST_CASE("NIF scene transforms, inherited visibility and lighting material survive import")
{
    nifly::NifFile file;
    file.Create(nifly::NiVersion::getSSE());
    auto root = file.GetRootNode();
    // Creation Engine overwrites the root NiNode transform with the REFR placement,
    // so non-identity root transforms must be ignored while child NiNodes compose.
    root->transform.translation = {100, 200, 300};
    root->transform.rotation = {-1, 0, 0, 0, -1, 0, 0, 0, 1};
    nifly::MatTransform parentXform;
    parentXform.translation = {10, 20, 30};
    parentXform.rotation = {0, -1, 0, 1, 0, 0, 0, 0, 1};
    auto parent = file.AddNode("Parent", parentXform, root);
    nifly::MatTransform branch;
    branch.translation = {2, 0, 0};
    branch.scale = -2;
    auto node = file.AddNode("Branch", branch, parent);
    std::vector<nifly::Vector3> pos{{0, 0, 0}, {1, 0, 0}, {0, 1, 0}}, normals(3, {0, 0, 1});
    std::vector<nifly::Triangle> tris{{0, 1, 2}};
    std::vector<nifly::Vector2> uv{{0, 0}, {1, 0}, {0, 1}};
    auto shape = file.CreateShapeFromData("Leaves", &pos, &tris, &uv, &normals);
    file.SetParentNode(shape, node);
    shape->transform.translation = {0, 1, 0};
    auto shader = dynamic_cast<nifly::BSLightingShaderProperty *>(file.GetShader(shape));
    REQUIRE(shader);
    shader->shaderFlags2 |= nifly::SLSF2_DOUBLE_SIDED | nifly::SLSF2_TREE_ANIM;
    auto alpha = std::make_unique<nifly::NiAlphaProperty>();
    alpha->flags = 513;
    alpha->threshold = 51;
    file.AssignAlphaProperty(shape, std::move(alpha));
    std::string diffuse = "textures\\plants\\leaf.dds";
    file.SetTextureSlot(shape, diffuse);
    auto hidden = file.AddNode("Hidden", {}, root);
    hidden->flags |= 1;
    file.SetParentNode(file.CreateShapeFromData("Invisible", &pos, &tris, &uv), hidden);
    TempDir temp;
    auto path = temp.path / "fixture.nif";
    REQUIRE(file.Save(path) == 0);
    std::vector<RawSubmeshInput> meshes;
    uint64_t hash{};
    REQUIRE(LoadNif(path, {}, meshes, hash));
    REQUIRE(meshes.size() == 1);
    auto &m = meshes.front();
    REQUIRE(m.vertices[0].position == V3{12, 22, 30});
    REQUIRE(m.vertices[1].position == V3{12, 20, 30});
    REQUIRE(m.vertices[0].normal[2] < -0.999f);
    REQUIRE(m.indices == std::vector<unsigned>{0, 2, 1});
    REQUIRE(m.material.diffusePath.ends_with("leaf.dds"));
    REQUIRE(m.material.alphaThreshold == Catch::Approx(0.2f));
    auto expected = kMaterialFlagAlphaTest | kMaterialFlagAlphaBlend | kMaterialFlagDoubleSided |
                    kMaterialFlagFoliage | kMaterialFlagSnow;
    REQUIRE((m.material.flags & expected) == expected);
    snan::NifLoadOptions opts;
    opts.skipHidden = false;
    REQUIRE(LoadNif(path, opts, meshes, hash));
    REQUIRE(meshes.size() == 2);
}

TEST_CASE("Cook and round-trip the LoreRim static NIF corpus", "[corpus]")
{
    fs::path root = L"D:/Lorerim/mods";
    if (!fs::is_directory(root))
        SKIP("LoreRim mods directory unavailable");
    // Stratify by Skyrim mesh category so one large architecture mod cannot fill the sample.
    std::vector<fs::path> mods, paths;
    for (auto &entry : fs::directory_iterator(root))
        if (entry.is_directory())
            mods.push_back(entry.path());
    std::sort(mods.begin(), mods.end());
    size_t target = 0;
    for (auto category : {"architecture", "landscape/rocks", "plants"})
    {
        target = std::min(target + 17, size_t(50));
        for (const auto &mod : mods)
        {
            auto dir = mod / "meshes" / category;
            if (!fs::is_directory(dir))
                continue;
            for (auto &entry :
                 fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied))
            {
                auto ext = entry.path().extension().wstring();
                std::ranges::transform(ext, ext.begin(),
                                       [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
                if (entry.is_regular_file() && ext == L".nif")
                    paths.push_back(entry.path());
                if (paths.size() == target)
                    break;
            }
            if (paths.size() == target)
                break;
        }
    }
    REQUIRE_FALSE(paths.empty());
    TempDir temp;
    size_t trianglesIn = 0, clusters = 0, groups = 0, levels = 0, maxLevels = 0;
    uintmax_t nifBytes = 0, snanBytes = 0;
    double ms = 0;
    const auto corpusStart = std::chrono::steady_clock::now();
    for (const auto &path : paths)
    {
        INFO(path);
        std::vector<RawSubmeshInput> meshes;
        std::string error;
        uint64_t hash;
        auto start = std::chrono::steady_clock::now();
        bool ok = LoadNif(path, {}, meshes, hash, &error);
        INFO(error);
        REQUIRE(ok);
        auto asset = build(meshes);
        asset.sourceHash = hash;
        ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        auto source = bytes(path);
        REQUIRE(hash == ComputeFnv1a64(source.data(), source.size()));
        for (auto &m : meshes)
            trianglesIn += m.indices.size() / 3;
        for (auto &s : asset.submeshes)
        {
            levels += s.levelCount;
            maxLevels = std::max(maxLevels, size_t(s.levelCount));
        }
        clusters += asset.clusters.size();
        groups += asset.groups.size();
        nifBytes += source.size();
        snanBytes += roundTrip(asset, temp.path);
    }
    auto totalMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - corpusStart).count();
    std::cout << "LoreRim files=" << paths.size() << " load_build_ms=" << ms << " with_round_trip_ms=" << totalMs
              << " triangles=" << trianglesIn
              << " clusters=" << clusters << " groups=" << groups << " submesh_levels=" << levels
              << " max_levels=" << maxLevels << " nif_bytes=" << nifBytes << " snan_bytes=" << snanBytes
              << " snan/nif=" << double(snanBytes) / double(nifBytes) << '\n';
    REQUIRE(totalMs < 5000);
}
