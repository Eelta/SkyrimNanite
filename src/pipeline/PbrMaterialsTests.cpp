#include "pipeline/PbrMaterials.h"
#include "pipeline/WorldCooker.h"
#include "world/BsaReader.h"

#pragma warning(push, 0)
#include <NifFile.hpp>
#pragma warning(pop)

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

using namespace snan;
using namespace snan::pipeline;
namespace fs = std::filesystem;

namespace
{
class Scratch
{
  public:
    fs::path path = fs::current_path() / ("pbr-test-" + std::to_string(std::random_device{}()));
    Scratch() { fs::create_directories(path); }
    ~Scratch()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void writeFile(const fs::path &path, std::string_view bytes = "x")
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    REQUIRE(out.good());
}

void touch(const fs::path &root, std::initializer_list<const char *> rels)
{
    for (const char *rel : rels)
        writeFile(root / fs::path(rel));
}

RawSubmeshInput shape(std::string diffuse, std::string normal, std::string mask = {}, std::string env = {})
{
    RawSubmeshInput s;
    s.material.diffusePath = std::move(diffuse);
    s.material.normalPath = std::move(normal);
    s.material.maskOrGlowPath = std::move(mask);
    s.material.envMapPath = std::move(env);
    s.material.textureSlots[0] = s.material.diffusePath;
    s.material.textureSlots[1] = s.material.normalPath;
    s.material.textureSlots[2] = s.material.maskOrGlowPath;
    s.material.textureSlots[4] = s.material.envMapPath;
    return s;
}
} // namespace

TEST_CASE("PBR rules replace diffuse and normal paths with validated PBR twins", "[synthetic][pbr]")
{
    Scratch temp;
    const auto mod = temp.path / "pbr-mod";
    const auto stock = temp.path / "stock";
    fs::create_directories(stock);
    touch(mod, {"SKSE/Plugins/PGLite.dll", "PBRNifPatcher/landscape/rock.json", "textures/pbr/landscape/rock.dds",
                "textures/pbr/landscape/rock_n.dds", "textures/pbr/landscape/rock_p.dds",
                "textures/pbr/landscape/rock_rmaos.dds"});
    writeFile(mod / "PBRNifPatcher/landscape/rock.json",
              R"([{"texture":"landscape\\rock","emissive":false,"parallax":true,"roughness_scale":1}])");
    writeFile(mod / "SKSE/Plugins/PGLite/settings.json",
              R"({"params":{"shaderpatcher":{"truepbr":true},"modmanager":{"mo2useloosefileorder":true},"processing":{"blocklist":["*\\lod\\*"],"allowlist":[]}}})");

    world::VirtualFileSystem vfs;
    vfs.MountLooseRoot(mod);
    vfs.MountLooseRoot(stock);
    const std::array<PbrModRoot, 2> roots{{{.name = "pbr-mod", .path = mod}, {.name = "", .path = stock}}};
    std::string error, report;
    auto rules = PbrMaterialRules::Create(vfs, roots, PbrMaterialRules::Mode::Auto, &error, &report);
    INFO(error);
    INFO(report);
    REQUIRE(rules);
    CHECK(rules->active());
    CHECK(rules->key() != 0);
    CHECK(rules->stats().entries == 1);

    auto sh = shape("textures\\landscape\\rock.dds", "textures\\landscape\\rock_n.dds", "textures\\landscape\\rock_g.dds");
    CHECK(rules->Apply("meshes\\landscape\\rock.nif", std::span(&sh, 1)) == 1);
    CHECK(sh.material.diffusePath == "textures\\pbr\\landscape\\rock.dds");
    CHECK(sh.material.normalPath == "textures\\pbr\\landscape\\rock_n.dds");
    CHECK(sh.material.maskOrGlowPath.empty());
    CHECK(sh.material.envMapPath.empty());
    CHECK(sh.material.textureSlots[3] == "textures\\pbr\\landscape\\rock_p.dds");
    CHECK(sh.material.textureSlots[5] == "textures\\pbr\\landscape\\rock_rmaos.dds");
    CHECK(rules->stats().diffuseChanged == 1);
    CHECK(rules->stats().normalChanged == 1);

    auto blocked = shape("textures\\landscape\\rock.dds", "textures\\landscape\\rock_n.dds");
    CHECK(rules->Apply("meshes\\lod\\rock_lod.nif", std::span(&blocked, 1)) == 0);
    CHECK(blocked.material.diffusePath == "textures\\landscape\\rock.dds");
    CHECK(rules->stats().skippedBlockedPath == 1);
}

TEST_CASE("PBR rules honor slots, locks, rename, nif_filter, missing textures and mod priority", "[synthetic][pbr]")
{
    Scratch temp;
    const auto high = temp.path / "high-pbr";
    const auto low = temp.path / "low-pbr";
    const auto stock = temp.path / "stock";
    fs::create_directories(stock);
    touch(high, {"SKSE/Plugins/PGLite.dll",
                 // high config: slot1 override + lock_normal, and a rename rule
                 "textures/pbr/custom/special.dds", "textures/pbr/landscape/tree_high.dds",
                 "textures/pbr/landscape/tree_high_rmaos.dds", "textures/pbr/landscape/tree_high_n.dds",
                 "textures/pbr/landscape/tree_rmaos.dds", "textures/landscape/tree_n.dds",
                 "textures/landscape/old_n.dds",
                 "textures/pbr/landscape/new.dds", "textures/pbr/landscape/new_n.dds",
                 "textures/pbr/landscape/new_rmaos.dds",
                 // low config target
                 "textures/pbr/landscape/tree_low.dds", "textures/pbr/landscape/tree_low_n.dds",
                 "textures/pbr/landscape/tree_low_rmaos.dds"});
    writeFile(high / "PBRNifPatcher/a_special.json",
              R"([
                {"match_diffuse":"\\landscape\\tree","lock_normal":true,"slot1":"textures\\pbr\\custom\\special.dds","emissive":false},
                {"match_diffuse":"\\landscape\\old","rename":"\\landscape\\new","emissive":false,"lock_normal":true,"nif_filter":"\\ruins\\"},
                {"match_diffuse":"\\landscape\\missing","emissive":false}
              ])");
    writeFile(low / "PBRNifPatcher/z_low.json",
              R"([{"texture":"landscape\\tree","emissive":false}])");

    world::VirtualFileSystem vfs;
    vfs.MountLooseRoot(high); // higher priority root must be mounted first
    vfs.MountLooseRoot(low);
    vfs.MountLooseRoot(stock);
    const std::array<PbrModRoot, 3> roots{{{.name = "high-pbr", .path = high},
                                           {.name = "low-pbr", .path = low},
                                           {.name = "", .path = stock}}};
    auto rules = PbrMaterialRules::Create(vfs, roots, PbrMaterialRules::Mode::Auto);
    REQUIRE(rules);

    // Higher-priority config wins over the lower-priority config. The locked
    // normal survives; the slot1 override replaces the diffuse.
    auto tree = shape("textures\\landscape\\tree.dds", "textures\\landscape\\tree_n.dds", "textures\\landscape\\tree_g.dds");
    CHECK(rules->Apply("meshes\\landscape\\tree.nif", std::span(&tree, 1)) == 1);
    CHECK(tree.material.diffusePath == "textures\\pbr\\custom\\special.dds");
    CHECK(tree.material.normalPath == "textures\\landscape\\tree_n.dds");
    CHECK(tree.material.maskOrGlowPath.empty());
    CHECK(rules->stats().diffuseChanged == 1);
    CHECK(rules->stats().normalChanged == 0);

    // rename matches old -> new and requires nif_filter to match the mesh path.
    auto old = shape("textures\\landscape\\old.dds", "textures\\landscape\\old_n.dds");
    CHECK(rules->Apply("meshes\\ruins\\wall.nif", std::span(&old, 1)) == 1);
    CHECK(old.material.diffusePath == "textures\\pbr\\landscape\\new.dds");
    CHECK(old.material.normalPath == "textures\\landscape\\old_n.dds");
    auto notRuins = shape("textures\\landscape\\old.dds", "textures\\landscape\\old_n.dds");
    CHECK(rules->Apply("meshes\\landscape\\wall.nif", std::span(&notRuins, 1)) == 0);
    CHECK(notRuins.material.diffusePath == "textures\\landscape\\old.dds");

    // The candidate names a missing normal; the whole candidate is rejected
    // and the original material remains untouched.
    auto missing = shape("textures\\landscape\\missing.dds", "textures\\landscape\\missing_n.dds");
    writeFile(high / "textures/pbr/landscape/missing.dds");
    writeFile(high / "textures/pbr/landscape/missing_rmaos.dds");
    CHECK(rules->Apply("meshes\\landscape\\missing.nif", std::span(&missing, 1)) == 0);
    CHECK(missing.material.diffusePath == "textures\\landscape\\missing.dds");
    CHECK(rules->stats().skippedMissingTexture >= 1);
}

TEST_CASE("PBR rules keep the shape's own higher-priority texture owner when modrules enable it", "[synthetic][pbr]")
{
    Scratch temp;
    const auto textureOwner = temp.path / "texture-owner";
    const auto pbrMod = temp.path / "pbr-mod";
    const auto stock = temp.path / "stock";
    fs::create_directories(stock);
    touch(textureOwner, {"textures/landscape/rock.dds", "textures/landscape/rock_n.dds"});
    touch(pbrMod, {"SKSE/Plugins/PGLite.dll", "PBRNifPatcher/landscape/rock.json",
                   "textures/pbr/landscape/rock.dds", "textures/pbr/landscape/rock_n.dds",
                   "textures/pbr/landscape/rock_rmaos.dds"});
    writeFile(pbrMod / "PBRNifPatcher/landscape/rock.json", R"([{"texture":"landscape\\rock","emissive":false}])");
    writeFile(pbrMod / "SKSE/Plugins/PGLite/modrules.json",
              R"({"texture-owner":{"enabled":true,"priority":10},"pbr-mod":{"enabled":true,"priority":0}})");

    world::VirtualFileSystem vfs;
    vfs.MountLooseRoot(textureOwner);
    vfs.MountLooseRoot(pbrMod);
    vfs.MountLooseRoot(stock);
    const std::array<PbrModRoot, 3> roots{{{.name = "texture-owner", .path = textureOwner},
                                           {.name = "pbr-mod", .path = pbrMod},
                                           {.name = "", .path = stock}}};
    auto rules = PbrMaterialRules::Create(vfs, roots, PbrMaterialRules::Mode::Auto);
    REQUIRE(rules);
    auto rock = shape("textures\\landscape\\rock.dds", "textures\\landscape\\rock_n.dds");
    CHECK(rules->Apply("meshes\\landscape\\rock.nif", std::span(&rock, 1)) == 0);
    CHECK(rock.material.diffusePath == "textures\\landscape\\rock.dds");
}

TEST_CASE("World cook recomputes PBR material paths instead of silently reusing an old cache", "[synthetic][pbr]")
{
    Scratch temp;
    const auto data = temp.path / "data";
    const auto mod = temp.path / "pbr-mod";
    const auto out = temp.path / "out";
    fs::create_directories(data);
    touch(mod, {"SKSE/Plugins/PGLite.dll", "PBRNifPatcher/landscape/rock.json",
                "textures/pbr/landscape/rock.dds", "textures/pbr/landscape/rock_n.dds",
                "textures/pbr/landscape/rock_rmaos.dds", "textures/landscape/rock.dds",
                "textures/landscape/rock_n.dds"});
    writeFile(mod / "PBRNifPatcher/landscape/rock.json", R"([{"texture":"landscape\\rock","emissive":false}])");

    // A single tri with the original vanilla texture paths.
    nifly::NifFile nif;
    nif.Create(nifly::NiVersion::getSSE());
    const std::vector<nifly::Vector3> positions{{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    const std::vector<nifly::Vector2> uvs{{0, 0}, {1, 0}, {0, 1}};
    const std::vector<nifly::Triangle> tris{{0, 1, 2}};
    auto *s = nif.CreateShapeFromData("Rock", &positions, &tris, &uvs);
    REQUIRE(s);
    std::string diffuse = "textures\\landscape\\rock.dds", normal = "textures\\landscape\\rock_n.dds";
    nif.SetTextureSlot(s, diffuse, 0);
    nif.SetTextureSlot(s, normal, 1);
    const auto meshPath = data / "meshes" / "landscape" / "rock.nif";
    fs::create_directories(meshPath.parent_path());
    REQUIRE(nif.Save(meshPath, {.optimize = false, .sortBlocks = false}) == 0);

    world::VirtualFileSystem vfs;
    vfs.MountLooseRoot(mod);
    vfs.MountLooseRoot(data);
    const std::array<PbrModRoot, 2> roots{{{.name = "pbr-mod", .path = mod}, {.name = "", .path = data}}};
    auto rules = PbrMaterialRules::Create(vfs, roots, PbrMaterialRules::Mode::Auto);
    REQUIRE(rules);

    world::ScannedWorldspace world;
    world.meshes = {{"meshes\\landscape\\rock.nif"}};
    CookWorldOptions opts;
    opts.threads = 1;
    WorldCookManifest first;
    auto stats = CookWorld(world, vfs, out, opts, first);
    REQUIRE(stats.cooked == 1);
    REQUIRE(first.meshes.size() == 1);
    const auto vanillaRecipe = first.meshes[0].recipe;
    CHECK(first.meshes[0].diffusePaths == std::vector<std::string>{"textures\\landscape\\rock.dds"});

    opts.pbr = rules.get();
    WorldCookManifest second;
    stats = CookWorld(world, vfs, out, opts, second);
    CHECK(stats.cooked == 1); // old recipe must be rebuilt, not reused
    CHECK(stats.cacheHits == 0);
    REQUIRE(second.meshes.size() == 1);
    CHECK(second.meshes[0].recipe != vanillaRecipe);
    CHECK(second.meshes[0].diffusePaths == std::vector<std::string>{"textures\\pbr\\landscape\\rock.dds"});
    CHECK(second.meshes[0].normalPaths == std::vector<std::string>{"textures\\pbr\\landscape\\rock_n.dds"});
    SnanAsset asset;
    REQUIRE(LoadSnanFile(out / second.meshes[0].snanRelPath, asset));
    REQUIRE(asset.materials.size() == 1);
    CHECK(asset.materials[0].diffusePath == "textures\\pbr\\landscape\\rock.dds");
    CHECK(asset.materials[0].normalPath == "textures\\pbr\\landscape\\rock_n.dds");

    WorldCookManifest third;
    stats = CookWorld(world, vfs, out, opts, third);
    CHECK(stats.cooked == 0);
    CHECK(stats.cacheHits == 1);
    CHECK(third.meshes[0].diffusePaths == std::vector<std::string>{"textures\\pbr\\landscape\\rock.dds"});
}
