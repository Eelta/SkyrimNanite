#include "pipeline/CityHouse.h"
#include "pipeline/DistantTextureAtlas.h"
#include <catch2/catch_test_macros.hpp>
#include <format>
#include <fstream>
#include <random>

namespace
{
namespace fs = std::filesystem;
using namespace snan;
using namespace snan::pipeline;

struct HouseFixture
{
    SwldWorldData scene;
    WorldCookManifest manifest;
    SnanTextureAtlas diffuse, normal;
    fs::path root;

    HouseFixture()
    {
        do
        {
            root = fs::current_path() / ("standalone-house-" + std::to_string(std::random_device{}()));
        } while (!fs::create_directory(root));
        fs::create_directories(root / "meshes");
        manifest.geometryRoot = root;
        normal.kind = AtlasKind::Normal;
        diffuse.paths = {"", "textures\\board.dds"};
        normal.paths = {"", "textures\\board_n.dds"};
        scene.worldspaceFormId = 60;
        scene.meshes = {{"meshes\\architecture\\whiterun\\wrbuildings\\wrhouseexample01.nif"},
                        {"meshes\\ground.nif"}};
        scene.instances = {{0x901, 0x820, 0, 60}, {0x902, 0x821, 1, 60}};
        auto &witness = scene.instances.front();
        witness.pos = {7900, 20, 100};
        witness.cellX = 1;
        world::WorldInstance r{0x911, 0x820, 0, 0x1a26f};
        r.pos = {4060, -128, 100};
        r.cellY = -1;
        r.rot[2] = .68f;
        scene.houseCandidates.push_back({r, 0, 101});
        scene.instances[1].pos = r.pos;
        scene.instances[1].cellY = r.cellY;
        scene.stats.statics = scene.instances.size();
        scene.stats.active = scene.instances.size();
    }
    ~HouseFixture()
    {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    void geometry(bool floor, uint32_t flags = 0)
    {
        RawSubmeshInput sub;
        sub.material.diffusePath = "board.dds";
        sub.material.normalPath = "board_n.dds";
        sub.material.flags = flags;
        auto point = [&](float x, float y, float z) {
            RawVertex v;
            v.position = {x, y, z};
            v.normal = {0, 0, 1};
            v.tangent = {1, 0, 0};
            sub.vertices.push_back(v);
        };
        const float x = floor ? 1024.f : 370.f, y = floor ? 1024.f : 250.f;
        point(-x, -y, 0);
        point(x, -y, 0);
        point(x, y, 0);
        point(-x, y, 0);
        sub.indices = {0, 1, 2, 0, 2, 3};
        if (!floor)
        {
            point(0, 0, 500);
            sub.indices.insert(sub.indices.end(), {0, 1, 4, 1, 2, 4, 2, 3, 4, 3, 0, 4});
        }
        SnanAsset asset;
        REQUIRE(BuildSnanAsset({sub}, {}, asset));
        auto &m = manifest.meshes.emplace_back();
        m.sourceHash = asset.sourceHash = floor ? 102 : 101;
        m.status = floor ? CookStatus::CacheHit : CookStatus::Cooked;
        m.clusterCount = uint32_t(asset.clusters.size());
        m.snanRelPath = std::format("meshes/{:016x}.snan", m.sourceHash);
        const auto file = root / m.snanRelPath;
        REQUIRE(SaveSnanFile(file, asset));
        m.diskBytes = fs::file_size(file);
        std::ifstream in(file, std::ios::binary);
        std::vector<SnanMaterialRecord> mats;
        SnanFileHeader h;
        REQUIRE(ReadSnanDiffuseMaterials(in, m.diskBytes, m.sourceHash, mats, &h));
        MeshExtents box;
        for (size_t i = 0; i < 3; ++i)
        {
            CHECK(h.aabbMin[i] == asset.aabbMin[i]);
            CHECK(h.aabbMax[i] == asset.aabbMax[i]);
            box.lo[i] = h.aabbMin[i];
            box.hi[i] = h.aabbMax[i];
        }
        m.extents = box;
    }
};
} // namespace

TEST_CASE("An independent city house requires a complete shell, clear volume and rigid support",
          "[synthetic][city-house]")
{
    HouseFixture fixture;
    auto &scene = fixture.scene;
    auto &manifest = fixture.manifest;
    bool accept = false;
    uint32_t shellFlags{}, groundFlags{};
    SECTION("complete support and a retained parent use") { accept = true; }
    SECTION("conditional ground") { scene.instances[1].enableParentFormId = 0x777; }
    SECTION("moveable ground") { scene.instances[1].type = world::FormType::MovableStatic; }
    SECTION("cutout ground") { groundFlags = kMaterialFlagAlphaTest; }
    SECTION("floating") { scene.instances[1].pos[2] -= 75; }
    SECTION("unsupported corner") { scene.instances[1].pos[0] -= 990; }
    SECTION("no opaque material") { shellFlags = kMaterialFlagAlphaTest; }
    SECTION("changed source") { scene.houseCandidates.front().sourceHash = 100; }
    SECTION("no preflight") { scene.houseCandidates.front().sourceHash = 0; }
    SECTION("missing diffuse") { fixture.diffuse.paths.resize(1); }
    SECTION("missing normal") { fixture.normal.paths.resize(1); }
    SECTION("incorrect owner") { scene.houseCandidates.front().child.cellY = 0; }
    SECTION("conditional placement") { scene.houseCandidates.front().child.enableParentFormId = 0x777; }
    SECTION("ambiguous child sites")
    {
        auto other = scene.houseCandidates.front();
        ++other.child.formId;
        other.child.pos[0] -= 170;
        scene.houseCandidates.push_back(other);
    }
    SECTION("different yaw and scale over cell boundary")
    {
        auto overlap = scene.instances.front();
        overlap.formId = 0x903;
        overlap.pos = {4199, -313, 60};
        overlap.rot[2] = 1.15f;
        overlap.scale = .95f;
        overlap.cellY = -1;
        scene.instances.push_back(overlap);
    }
    SECTION("different mesh elevated into the proposed house") { scene.instances[1].pos[2] += 225; }
    SECTION("unsupported partial cook") { manifest.geometryRoot.clear(); }
    fixture.geometry(false, shellFlags);
    fixture.geometry(true, groundFlags);
    SECTION("bad neighbor metadata") { manifest.meshes.back().extents.reset(); }
    SECTION("truncated neighbor geometry") { fs::resize_file(fixture.root / manifest.meshes.back().snanRelPath, 5); }
    const auto primary = scene.instances;
    const auto meshes = scene.meshes;
    const auto report = ApplyCityBuildings(scene, {}, manifest, fixture.diffuse, &fixture.normal);
    INFO(report);
    CHECK(scene.instances == primary);
    CHECK(scene.meshes == meshes);
    CHECK(scene.stats.active == primary.size() + (accept ? 1u : 0u));
    REQUIRE(scene.cityHouses.size() == (accept ? 1u : 0u));
    if (accept)
    {
        const auto &h = scene.cityHouses.front();
        CHECK(h.child == scene.houseCandidates.front().child);
        CHECK(h.exemplar == primary.front().formId);
        CHECK(h.sourceHash == manifest.meshes.front().sourceHash);
        CHECK(scene.stats.statics == 3);
        CHECK(ApplyCityBuildings(scene, {}, manifest, fixture.diffuse, nullptr).contains("Standalone houses skipped"));
        CHECK(scene.cityHouses.empty());
        CHECK(scene.stats.active == 2);
        CHECK(scene.stats.statics == 2);
    }
    else CHECK(report.contains("skipped"));
}

TEST_CASE("The integrated source preflight proves that a candidate NIF is rigid",
          "[synthetic][city-house]")
{
    HouseFixture fixture;
    auto &scene = fixture.scene;
    const auto original = scene.instances;
    const auto data = fixture.root / "source";
    const auto target = data / scene.meshes.front().path;
    fs::create_directories(target.parent_path());
    std::string model;
    bool accept = false;
    SECTION("complete rigid fixture")
    {
        model = "TestNifFile_Static_SE.nif";
        accept = true;
    }
    SECTION("skinned geometry") { model = "TestNifFile_Skinned_Dynamic_SE.nif"; }
    SECTION("missing source") {}
    if (!model.empty())
        fs::copy_file(fs::path(PROJECT_ROOT) / "third_party/nifly/tests/input" / model, target);
    world::VirtualFileSystem vfs;
    vfs.MountLooseRoot(data);
    PrepareCityBuildings(scene, {}, vfs);
    REQUIRE(scene.houseCandidates.size() == 1);
    CHECK((scene.houseCandidates.front().sourceHash != 0) == accept);
    CHECK(scene.cityHouses.empty());
    CHECK(scene.instances == original);
}
