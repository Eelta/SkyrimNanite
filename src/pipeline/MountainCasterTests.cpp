#include "pipeline/MountainCasters.h"
#include <catch2/catch_test_macros.hpp>
#include <limits>

namespace
{
using namespace snan;
using namespace snan::pipeline;
using namespace snan::pipeline::mountain;

RawSubmeshInput slope()
{
    RawSubmeshInput m;
    m.material.diffusePath = "textures\\test.dds";
    m.vertices.resize(3);
    m.vertices[0].position = {256, 256, -63};
    m.vertices[1].position = {1280, 256, 193};
    m.vertices[2].position = {256, 1280, -63};
    m.indices = {0, 1, 2};
    return m;
}

TEST_CASE("A mountain proof is explicit, rigid and per placement", "[synthetic][terrain][mountain]")
{
    constexpr auto path = "meshes\\landscape\\mountains\\mountainpeak07.nif";
    CHECK(PeakPath(path));
    CHECK_FALSE(PeakPath("meshes\\landscape\\mountains\\mountainpeak07lod.nif"));
    CHECK_FALSE(PeakPath("meshes\\landscape\\mountains\\mountainpeakA7.nif"));
    CHECK_FALSE(PeakPath("meshes\\landscape\\mountains\\cliff07.nif"));
    CHECK_FALSE(PeakPath("meshes\\lod\\mountainpeak07.nif"));

    SwldWorldData scene;
    scene.worldspaceFormId = 42;
    scene.meshes.push_back({path, world::FormType::Static});
    world::BaseModel b;
    b.formId = 17;
    b.recordFlags = 0x38800; // Static flags differ from REFR flags.
    b.path = path;
    scene.bases.push_back(b);
    world::WorldInstance r;
    r.formId = 18;
    r.baseFormId = 17;
    r.worldspaceFormId = 42;
    r.flags = 0x8000;
    CHECK_FALSE(Eligible(scene, r));
    scene.terrainStatics = {18};
    REQUIRE(Eligible(scene, r));
    auto bad = [&](auto change) {
        auto q = r;
        change(q);
        CHECK_FALSE(Eligible(scene, q));
    };
    bad([](auto &q) { q.worldspaceFormId = 44; });
    bad([](auto &q) { q.baseFormId = 19; });
    bad([](auto &q) { q.formId = 19; });
    bad([](auto &q) { q.type = world::FormType::MovableStatic; });
    bad([](auto &q) { q.scale = 0; });
    bad([](auto &q) { q.cellX = 1; });
    bad([](auto &q) { q.enableParentFormId = 27; });
    bad([](auto &q) { q.enableParentFlags = 1; });
    bad([](auto &q) { q.hasXlod = 1; });
    bad([](auto &q) { q.flags |= 0x400; });
    bad([](auto &q) { q.flags |= 0x800; });
    bad([](auto &q) { q.flags |= 0x20; });
    bad([](auto &q) { q.rot[1] = std::numeric_limits<float>::quiet_NaN(); });
    scene.bases[0].customAppearance = true;
    CHECK_FALSE(Eligible(scene, r));
}

TEST_CASE("Uncertain mountain materials cannot contribute", "[synthetic][terrain][mountain]")
{
    auto m = slope();
    REQUIRE(Opaque(m));
    for (auto flag : {kMaterialFlagAlphaBlend, kMaterialFlagAlphaTest, kMaterialFlagFoliage})
    {
        auto t = m;
        t.material.flags |= flag;
        CHECK_FALSE(Opaque(t));
    }
    m.material.baseColor[3] = .5f;
    CHECK_FALSE(Opaque(m));
    m = slope();
    m.vertices[1].color &= 0x00ffffffu;
    CHECK_FALSE(Opaque(m));
    m = slope();
    m.indices[1] = 4;
    CHECK_FALSE(Opaque(m));
}

TEST_CASE("Caster rays use Skyrim rotation order, signed coordinates and scale", "[synthetic][terrain][mountain]")
{
    world::TerrainHeightfield land{-4096, 8192, 9, 7, std::vector<uint16_t>(63, 32768)};
    world::WorldInstance r;
    r.pos = {-4096, 8192, -100};
    r.rot = {.7853982f, -.5235988f, 2.0943952f};
    r.scale = 1.75f;
    RawVertex v;
    v.position = {256, -512, 128};
    auto p = Projection(r, land)(v);
    CHECK(std::abs(p.x + 2.94527218) < 1e-5);
    CHECK(std::abs(p.y - 2.08262219) < 1e-5);
    CHECK(std::abs(p.z - 32942.13460158) < .001);
}

TEST_CASE("Caster field respects triangle interiors and leaves LAND untouched", "[synthetic][terrain][mountain]")
{
    const world::TerrainHeightfield land{0, 0, 9, 7, std::vector<uint16_t>(63, 32768)};
    auto field = land;
    MountainCasterStats stats;
    world::WorldInstance r;
    auto m = slope();
    REQUIRE(Raster(m, r, land, field, stats));
    CHECK(stats.raisedSamples == 6);
    CHECK(field.samples[2 * 9 + 3] == 32800); // +65 is rounded down to +64.
    CHECK(field.samples[1 * 9 + 5] == 32864);
    CHECK(field.samples[4 * 9 + 4] == 32768); // Inside AABB, outside triangle.
    CHECK(field.samples[1 * 9 + 1] == 32768); // Never lower the base.
    CHECK(std::ranges::count(land.samples, 32768) == 63);
    const auto first = field;
    std::swap(m.indices[1], m.indices[2]);
    CHECK(Raster(m, r, land, field, stats));
    CHECK(field == first);
    CHECK(stats.raisedSamples == 6); // Count unique sites across overlaps.
    m.vertices[0].position[2] += 256;
    m.vertices[1].position[2] += 256;
    m.vertices[2].position[2] += 256;
    CHECK_FALSE(Raster(m, r, land, field, stats));
    CHECK(field == first);
    m = slope();
    r.scale = 1000;
    CHECK_FALSE(Raster(m, r, land, field, stats));
    CHECK(field == first);
}

TEST_CASE("A hole separates a floating component from the buried face", "[synthetic][terrain][mountain]")
{
    world::TerrainHeightfield land{0, 0, 9, 7, std::vector<uint16_t>(63, 32768)};
    for (int y = 0; y < 7; ++y) land.samples[9 * y + 3] = 0;
    auto field = land;
    MountainCasterStats stats;
    world::WorldInstance r;
    CHECK_FALSE(Raster(slope(), r, land, field, stats));
    CHECK(field == land);
    CHECK(stats.raisedSamples == 0);
    world::VirtualFileSystem vfs;
    CHECK_FALSE(BuildMountainCasters({}, vfs, {}, land, stats).has_value());
}
}
