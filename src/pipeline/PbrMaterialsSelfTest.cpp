// Dependency-free smoke test for the PBR material MVP. The regular Catch2
// suite is kept in PbrMaterialsTests.cpp for repositories that have Catch2
// installed; this executable lets the isolated cache verify the same features
// with only the project's existing dependencies.
#include "pipeline/PbrMaterials.h"
#include "pipeline/DistantTextureAtlas.h"
#include "pipeline/WorldCooker.h"
#include "autocook/AutoCook.h"
#include "core/NifLoader.h"
#include "core/SnanFormat.h"
#include "viewer/SceneBuilder.h"
#include "world/BsaReader.h"
#include "world/Mo2Profile.h"

#pragma warning(push, 0)
#include <NifFile.hpp>
#pragma warning(pop)

#include <array>
#include <cstdio>
#include <cstring>
#include <Windows.h>
#include <d3dcompiler.h>
#include <filesystem>
#include <fstream>
#include <format>
#include <initializer_list>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

using namespace snan;
using namespace snan::pipeline;
namespace fs = std::filesystem;

namespace
{
int failures = 0;
int checks = 0;

void check(bool condition, const char *what, int line)
{
    ++checks;
    if (!condition)
    {
        ++failures;
        std::printf("FAIL line %d: %s\n", line, what);
    }
}
#define CHECK(expr) check(bool(expr), #expr, __LINE__)

fs::path scratchRoot()
{
    return fs::current_path() / ("pbr-selftest-" + std::to_string(std::random_device{}()));
}

fs::path utf8Path(const char *text)
{
    return fs::path(std::u8string(reinterpret_cast<const char8_t *>(text), std::char_traits<char>::length(text)));
}

int writeBuilderRecord(const fs::path &ini, const fs::path &keyViewRoot, const fs::path &folder,
                       const std::string &buildName, std::uint64_t bytes, std::uint32_t seconds,
                       std::uint32_t missingMeshes, std::uint32_t missingPlacements)
{
    snan::autocook::Game game;
    game.data = keyViewRoot / "Data";
    game.pluginLists = keyViewRoot / "pluginLists";
    // Empty prefs mirrors FindGame when Documents\My Games\Skyrim Special Edition\SkyrimPrefs.ini is absent.
    const auto settings = snan::autocook::Settings::Load(ini, {});
    const auto plan = snan::autocook::MakePlan(game, settings);
    const auto key = snan::autocook::InputKey(game, plan);
    snan::autocook::Record record;
    record.build = buildName;
    record.key = key;
    record.detail = snan::autocook::Detail::High;
    record.bytes = bytes;
    record.seconds = seconds;
    record.failedMeshes = missingMeshes;
    record.failedPlacements = missingPlacements;
    SYSTEMTIME now{};
    GetLocalTime(&now);
    record.finished = std::format("{:04}-{:02}-{:02} {:02}:{:02}", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute);
    snan::autocook::SaveRecord(folder, record);
    std::printf("Builder-equivalent record: build=%s key=%016llx detail=high worlds=%zu seasons=%zu discover=%d visited=%d snow=%d bytes=%llu\n",
                buildName.c_str(), static_cast<unsigned long long>(key), plan.worlds.size(), plan.seasons.size(),
                int(plan.discover), int(plan.visited), int(plan.snow), static_cast<unsigned long long>(bytes));
    for (const auto &w : plan.worlds)
        std::printf("  world=%s\n", w.c_str());
    return 0;
}

int verifyCandidateWorld(const fs::path &worldDir, const fs::path &liveDir)
{
    try
    {
        const auto manifest = LoadWorldCookManifest(worldDir / "world.sman");
        const auto pbrAtlas = SnanTextureAtlas::Load(worldDir / "pbr.satl");
        const auto diffuseAtlas = SnanTextureAtlas::Load(worldDir / "diffuse.satl");
        const auto normalAtlas = SnanTextureAtlas::Load(worldDir / "normal.satl");
        std::unordered_map<std::uint64_t, std::uint64_t> liveRecipes;
        if (!liveDir.empty())
        {
            const auto live = LoadWorldCookManifest(liveDir / "world.sman");
            for (const auto &m : live.meshes)
                liveRecipes.emplace(m.sourceHash, m.recipe);
        }
        size_t ready = 0, version2 = 0, badVersion = 0, missingSnan = 0, materials = 0, pbrMaterials = 0;
        size_t missingPbrSlices = 0, recipeCompared = 0, recipeDifferent = 0;
        std::unordered_set<std::string> pbrPathsUsed;
        for (const auto &mesh : manifest.meshes)
        {
            if (mesh.status != CookStatus::Cooked && mesh.status != CookStatus::CacheHit)
                continue;
            ++ready;
            if (const auto it = liveRecipes.find(mesh.sourceHash); it != liveRecipes.end())
            {
                ++recipeCompared;
                if (it->second != mesh.recipe)
                    ++recipeDifferent;
            }
            const auto path = worldDir / mesh.snanRelPath;
            std::ifstream in(path, std::ios::binary);
            std::array<std::uint32_t, 2> head{};
            if (!in.read(reinterpret_cast<char *>(head.data()), sizeof(head)) || head[0] != kSnanMagic)
            {
                ++missingSnan;
                continue;
            }
            if (head[1] == kSnanVersion)
                ++version2;
            else
                ++badVersion;
            SnanAsset asset;
            if (!LoadSnanFile(path, asset))
            {
                ++missingSnan;
                continue;
            }
            for (const auto &m : asset.materials)
            {
                ++materials;
                if (!m.pbrMaskPath.empty())
                {
                    ++pbrMaterials;
                    pbrPathsUsed.insert(m.pbrMaskPath);
                    if (!pbrAtlas.FindSlice(m.pbrMaskPath))
                        ++missingPbrSlices;
                }
            }
        }
        std::printf("Verify %s: meshes=%zu ready=%zu cooked=%zu cacheHits=%zu failed=%zu skipped=%zu\n",
                    worldDir.filename().string().c_str(), manifest.meshes.size(), ready,
                    std::ranges::count(manifest.meshes, CookStatus::Cooked, &CookedMesh::status),
                    std::ranges::count(manifest.meshes, CookStatus::CacheHit, &CookedMesh::status),
                    std::ranges::count(manifest.meshes, CookStatus::Failed, &CookedMesh::status),
                    std::ranges::count(manifest.meshes, CookStatus::SkippedNonRenderable, &CookedMesh::status));
        std::printf("  SMAN v2 tables: diffusePaths=%zu normalPaths=%zu pbrPaths=%zu; atlases kinds=%u/%u/%u sizes=%u/%u/%u paths=%zu/%zu/%zu\n",
                    manifest.diffusePaths.size(), manifest.normalPaths.size(), manifest.pbrPaths.size(),
                    unsigned(diffuseAtlas.kind), unsigned(normalAtlas.kind), unsigned(pbrAtlas.kind),
                    diffuseAtlas.sliceSize, normalAtlas.sliceSize, pbrAtlas.sliceSize,
                    diffuseAtlas.paths.size(), normalAtlas.paths.size(), pbrAtlas.paths.size());
        std::printf("  SNAN v2=%zu badVersion=%zu missingOrBad=%zu; materials=%zu pbrMaterials=%zu uniquePbrPaths=%zu missingPbrSlices=%zu\n",
                    version2, badVersion, missingSnan, materials, pbrMaterials, pbrPathsUsed.size(), missingPbrSlices);
        if (!liveRecipes.empty())
            std::printf("  recipes compared against live=%zu different=%zu\n", recipeCompared, recipeDifferent);
        const auto ok = ready > 0 && badVersion == 0 && missingSnan == 0 && !manifest.pbrPaths.empty() &&
                        pbrAtlas.kind == AtlasKind::PbrMask && diffuseAtlas.kind == AtlasKind::Diffuse &&
                        normalAtlas.kind == AtlasKind::Normal && pbrMaterials > 0 && missingPbrSlices == 0;
        return ok ? 0 : 1;
    }
    catch (const std::exception &e)
    {
        std::printf("Verify failed: %s\n", e.what());
        return 1;
    }
}

void writeFile(const fs::path &path, std::string_view bytes = "x")
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    CHECK(out.good());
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

void testBasic()
{
    const auto temp = scratchRoot();
    const auto mod = temp / "pbr-mod";
    const auto stock = temp / "stock";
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
    auto rules = PbrMaterialRules::Create(vfs, roots, PbrMaterialRules::Mode::Auto);
    CHECK(rules != nullptr);
    if (!rules)
        return;
    CHECK(rules->active());
    CHECK(rules->key() != 0);
    auto rock = shape("textures\\landscape\\rock.dds", "textures\\landscape\\rock_n.dds", "textures\\landscape\\rock_g.dds");
    CHECK(rules->Apply("meshes\\landscape\\rock.nif", std::span(&rock, 1)) == 1);
    CHECK(rock.material.diffusePath == "textures\\pbr\\landscape\\rock.dds");
    CHECK(rock.material.normalPath == "textures\\pbr\\landscape\\rock_n.dds");
    CHECK(rock.material.maskOrGlowPath.empty());
    CHECK(rock.material.envMapPath.empty());
    CHECK(rock.material.textureSlots[3] == "textures\\pbr\\landscape\\rock_p.dds");
    CHECK(rock.material.textureSlots[5] == "textures\\pbr\\landscape\\rock_rmaos.dds");
    CHECK(rules->stats().diffuseChanged == 1 && rules->stats().normalChanged == 1);
    CHECK(rock.material.pbrMaskPath == "textures\\pbr\\landscape\\rock_rmaos.dds");
    CHECK(rock.material.pbrRoughnessScale == 1.0f);
    CHECK(rock.material.pbrSpecularLevel == 0.04f);
    auto blocked = shape("textures\\landscape\\rock.dds", "textures\\landscape\\rock_n.dds");
    CHECK(rules->Apply("meshes\\lod\\rock_lod.nif", std::span(&blocked, 1)) == 0);
    CHECK(blocked.material.diffusePath == "textures\\landscape\\rock.dds");
    std::error_code ec;
    fs::remove_all(temp, ec);
}

void testMatcherEdges()
{
    const auto temp = scratchRoot();
    const auto high = temp / "high-pbr", low = temp / "low-pbr", stock = temp / "stock";
    fs::create_directories(stock);
    touch(high, {"SKSE/Plugins/PGLite.dll", "textures/pbr/custom/special.dds",
                 "textures/pbr/landscape/tree_high.dds", "textures/pbr/landscape/tree_high_rmaos.dds",
                 "textures/pbr/landscape/tree_rmaos.dds", "textures/landscape/tree_n.dds",
                 "textures/landscape/old_n.dds", "textures/pbr/landscape/new.dds",
                 "textures/pbr/landscape/new_rmaos.dds"});
    touch(low, {"textures/pbr/landscape/tree_low.dds", "textures/pbr/landscape/tree_low_n.dds",
                "textures/pbr/landscape/tree_low_rmaos.dds"});
    writeFile(high / "PBRNifPatcher/a_special.json",
              R"([
                {"match_diffuse":"\\landscape\\tree","lock_normal":true,"slot1":"textures\\pbr\\custom\\special.dds","emissive":false},
                {"match_diffuse":"\\landscape\\old","rename":"\\landscape\\new","emissive":false,"lock_normal":true,"nif_filter":"\\ruins\\"},
                {"match_diffuse":"\\landscape\\missing","emissive":false}
              ])");
    writeFile(low / "PBRNifPatcher/z_low.json", R"([{"texture":"landscape\\tree","emissive":false}])");
    world::VirtualFileSystem vfs;
    vfs.MountLooseRoot(high);
    vfs.MountLooseRoot(low);
    vfs.MountLooseRoot(stock);
    const std::array<PbrModRoot, 3> roots{{{.name = "high-pbr", .path = high},
                                           {.name = "low-pbr", .path = low},
                                           {.name = "", .path = stock}}};
    auto rules = PbrMaterialRules::Create(vfs, roots, PbrMaterialRules::Mode::Auto);
    CHECK(rules != nullptr);
    if (!rules)
        return;
    auto tree = shape("textures\\landscape\\tree.dds", "textures\\landscape\\tree_n.dds", "textures\\landscape\\tree_g.dds");
    CHECK(rules->Apply("meshes\\landscape\\tree.nif", std::span(&tree, 1)) == 1);
    CHECK(tree.material.diffusePath == "textures\\pbr\\custom\\special.dds");
    CHECK(tree.material.normalPath == "textures\\landscape\\tree_n.dds");
    CHECK(tree.material.maskOrGlowPath.empty());
    CHECK(rules->stats().diffuseChanged == 1 && rules->stats().normalChanged == 0);
    auto old = shape("textures\\landscape\\old.dds", "textures\\landscape\\old_n.dds");
    CHECK(rules->Apply("meshes\\ruins\\wall.nif", std::span(&old, 1)) == 1);
    CHECK(old.material.diffusePath == "textures\\pbr\\landscape\\new.dds");
    CHECK(old.material.normalPath == "textures\\landscape\\old_n.dds");
    auto notRuins = shape("textures\\landscape\\old.dds", "textures\\landscape\\old_n.dds");
    CHECK(rules->Apply("meshes\\landscape\\wall.nif", std::span(&notRuins, 1)) == 0);
    CHECK(notRuins.material.diffusePath == "textures\\landscape\\old.dds");
    writeFile(high / "textures/pbr/landscape/missing.dds");
    writeFile(high / "textures/pbr/landscape/missing_rmaos.dds");
    auto missing = shape("textures\\landscape\\missing.dds", "textures\\landscape\\missing_n.dds");
    CHECK(rules->Apply("meshes\\landscape\\missing.nif", std::span(&missing, 1)) == 0);
    CHECK(missing.material.diffusePath == "textures\\landscape\\missing.dds");
    std::error_code ec;
    fs::remove_all(temp, ec);
}

void testPriorityOwner()
{
    const auto temp = scratchRoot();
    const auto owner = temp / "texture-owner", pbr = temp / "pbr-mod", stock = temp / "stock";
    fs::create_directories(stock);
    touch(owner, {"textures/landscape/rock.dds", "textures/landscape/rock_n.dds"});
    touch(pbr, {"SKSE/Plugins/PGLite.dll", "PBRNifPatcher/landscape/rock.json", "textures/pbr/landscape/rock.dds",
                "textures/pbr/landscape/rock_n.dds", "textures/pbr/landscape/rock_rmaos.dds"});
    writeFile(pbr / "PBRNifPatcher/landscape/rock.json", R"([{"texture":"landscape\\rock","emissive":false}])");
    writeFile(pbr / "SKSE/Plugins/PGLite/modrules.json",
              R"({"texture-owner":{"enabled":true,"priority":10},"pbr-mod":{"enabled":true,"priority":0}})");
    world::VirtualFileSystem vfs;
    vfs.MountLooseRoot(owner);
    vfs.MountLooseRoot(pbr);
    vfs.MountLooseRoot(stock);
    const std::array<PbrModRoot, 3> roots{{{.name = "texture-owner", .path = owner},
                                           {.name = "pbr-mod", .path = pbr},
                                           {.name = "", .path = stock}}};
    auto rules = PbrMaterialRules::Create(vfs, roots, PbrMaterialRules::Mode::Auto);
    CHECK(rules != nullptr);
    if (!rules)
        return;
    auto rock = shape("textures\\landscape\\rock.dds", "textures\\landscape\\rock_n.dds");
    CHECK(rules->Apply("meshes\\landscape\\rock.nif", std::span(&rock, 1)) == 0);
    CHECK(rock.material.diffusePath == "textures\\landscape\\rock.dds");
    std::error_code ec;
    fs::remove_all(temp, ec);
}

void testCookWorld()
{
    const auto temp = scratchRoot();
    const auto data = temp / "data", mod = temp / "pbr-mod", out = temp / "out";
    fs::create_directories(data);
    touch(mod, {"SKSE/Plugins/PGLite.dll", "PBRNifPatcher/landscape/rock.json",
                "textures/pbr/landscape/rock.dds", "textures/pbr/landscape/rock_n.dds",
                "textures/pbr/landscape/rock_rmaos.dds", "textures/landscape/rock.dds",
                "textures/landscape/rock_n.dds"});
    writeFile(mod / "PBRNifPatcher/landscape/rock.json",
              R"([{"texture":"landscape\\rock","emissive":false,"roughness_scale":1.25,"specular_level":0.06}])");
    nifly::NifFile nif;
    nif.Create(nifly::NiVersion::getSSE());
    const std::vector<nifly::Vector3> positions{{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    const std::vector<nifly::Vector2> uvs{{0, 0}, {1, 0}, {0, 1}};
    const std::vector<nifly::Triangle> tris{{0, 1, 2}};
    auto *s = nif.CreateShapeFromData("Rock", &positions, &tris, &uvs);
    CHECK(s != nullptr);
    std::string diffuse = "textures\\landscape\\rock.dds", normal = "textures\\landscape\\rock_n.dds";
    nif.SetTextureSlot(s, diffuse, 0);
    nif.SetTextureSlot(s, normal, 1);
    const auto meshPath = data / "meshes" / "landscape" / "rock.nif";
    fs::create_directories(meshPath.parent_path());
    CHECK(nif.Save(meshPath, {.optimize = false, .sortBlocks = false}) == 0);
    world::VirtualFileSystem vfs;
    vfs.MountLooseRoot(mod);
    vfs.MountLooseRoot(data);
    const std::array<PbrModRoot, 2> roots{{{.name = "pbr-mod", .path = mod}, {.name = "", .path = data}}};
    auto rules = PbrMaterialRules::Create(vfs, roots, PbrMaterialRules::Mode::Auto);
    CHECK(rules != nullptr);
    if (!rules)
        return;
    world::ScannedWorldspace world;
    world.meshes = {{"meshes\\landscape\\rock.nif"}};
    CookWorldOptions opts;
    opts.threads = 1;
    WorldCookManifest first;
    auto stats = CookWorld(world, vfs, out, opts, first);
    CHECK(stats.cooked == 1);
    if (!first.meshes.empty())
    {
        const auto vanillaRecipe = first.meshes[0].recipe;
        CHECK(first.meshes[0].diffusePaths == std::vector<std::string>{"textures\\landscape\\rock.dds"});
        opts.pbr = rules.get();
        WorldCookManifest second;
        stats = CookWorld(world, vfs, out, opts, second);
        CHECK(stats.cooked == 1);
        CHECK(stats.cacheHits == 0);
        CHECK(second.meshes.size() == 1);
        if (second.meshes.size() == 1)
        {
            CHECK(second.meshes[0].recipe != vanillaRecipe);
            CHECK(second.meshes[0].diffusePaths == std::vector<std::string>{"textures\\pbr\\landscape\\rock.dds"});
            CHECK(second.meshes[0].normalPaths == std::vector<std::string>{"textures\\pbr\\landscape\\rock_n.dds"});
            SnanAsset asset;
            CHECK(LoadSnanFile(out / second.meshes[0].snanRelPath, asset));
            SnanAsset streamed;
            viewer::SnanDiskSource disk;
            std::string streamError;
            CHECK(viewer::LoadSnanMetadataAndRoots(out / second.meshes[0].snanRelPath, 0, false, streamed, disk, nullptr, &streamError));
            CHECK(streamed.materials.size() == 1);
            if (streamed.materials.size() == 1)
            {
                CHECK(streamed.materials[0].pbrMaskPath == "textures\\pbr\\landscape\\rock_rmaos.dds");
                CHECK(streamed.materials[0].pbrRoughnessScale == 1.25f);
                CHECK(streamed.materials[0].pbrSpecularLevel == 0.06f);
            }
            CHECK(asset.materials.size() == 1);
            if (asset.materials.size() == 1)
            {
                CHECK(asset.materials[0].diffusePath == "textures\\pbr\\landscape\\rock.dds");
                CHECK(asset.materials[0].normalPath == "textures\\pbr\\landscape\\rock_n.dds");
                CHECK(asset.materials[0].pbrMaskPath == "textures\\pbr\\landscape\\rock_rmaos.dds");
                CHECK(asset.materials[0].pbrRoughnessScale == 1.25f);
                CHECK(asset.materials[0].pbrSpecularLevel == 0.06f);
            }
        }
        WorldCookManifest third;
        stats = CookWorld(world, vfs, out, opts, third);
        CHECK(stats.cooked == 0);
        CHECK(stats.cacheHits == 1);
        CHECK(third.meshes[0].diffusePaths == std::vector<std::string>{"textures\\pbr\\landscape\\rock.dds"});
    }
    std::error_code ec;
    fs::remove_all(temp, ec);
}

void testSnanCompat()
{
    struct DiskMaterialEntryV1
    {
        std::uint32_t flags;
        float alphaThreshold;
        float baseColor[4];
        float specularStrength;
        float glossiness;
        float emissiveMultiple;
        std::uint32_t diffuseOffset, diffuseLength, normalOffset, normalLength;
        std::uint32_t maskOffset, maskLength, envOffset, envLength;
    };
    static_assert(sizeof(DiskMaterialEntryV1) == 68);
    constexpr std::uint64_t sourceHash = 0x1122334455667788ull;
    SnanFileHeader hdr{};
    hdr.version = 1u;
    hdr.materialCount = 1u;
    hdr.sourceHash = sourceHash;
    DiskMaterialEntryV1 dm{};
    dm.baseColor[0] = dm.baseColor[1] = dm.baseColor[2] = dm.baseColor[3] = 1.0f;
    dm.specularStrength = 1.0f;
    dm.glossiness = 32.0f;
    std::vector<std::uint8_t> bytes(sizeof(hdr) + sizeof(dm));
    std::memcpy(bytes.data(), &hdr, sizeof(hdr));
    std::memcpy(bytes.data() + sizeof(hdr), &dm, sizeof(dm));
    const auto temp = scratchRoot();
    fs::create_directories(temp);
    const auto path = temp / "legacy-v1.snan";
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char *>(bytes.data()), std::streamsize(bytes.size()));
    }
    SnanAsset asset;
    std::string error;
    const bool loaded = LoadSnanFile(path, asset, &error);
    if (!loaded)
        std::printf("v1 load error: %s\n", error.c_str());
    CHECK(loaded);
    SnanAsset streamed;
    viewer::SnanDiskSource disk;
    std::string streamError;
    CHECK(viewer::LoadSnanMetadataAndRoots(path, 0, false, streamed, disk, nullptr, &streamError));
    CHECK(streamed.materials.size() == 1);
    if (streamed.materials.size() == 1)
    {
        CHECK(streamed.materials[0].pbrMaskPath.empty());
        CHECK(streamed.materials[0].pbrRoughnessScale == 1.0f);
        CHECK(streamed.materials[0].pbrSpecularLevel == 0.04f);
    }
    CHECK(asset.materials.size() == 1);
    if (asset.materials.size() == 1)
    {
        CHECK(asset.materials[0].pbrMaskPath.empty());
        CHECK(asset.materials[0].pbrRoughnessScale == 1.0f);
        CHECK(asset.materials[0].pbrSpecularLevel == 0.04f);
        CHECK((asset.materials[0].flags & kMaterialFlagPbr) == 0u);
    }
    std::istringstream stream(std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size()), std::ios::binary);
    std::vector<SnanMaterialRecord> materials;
    CHECK(ReadSnanDiffuseMaterials(stream, bytes.size(), sourceHash, materials));
    CHECK(materials.size() == 1);
    if (materials.size() == 1)
    {
        CHECK(materials[0].pbrMaskPath.empty());
        CHECK(materials[0].pbrSpecularLevel == 0.04f);
    }
    std::error_code ec;
    fs::remove_all(temp, ec);
}

void testPbrMaskAtlas()
{
    const auto temp = scratchRoot();
    fs::create_directories(temp);
    SnanTextureAtlas atlas;
    atlas.sliceSize = 4;
    atlas.kind = AtlasKind::PbrMask;
    atlas.format = AtlasFormat::RGBA8;
    atlas.paths = {"", "textures\\pbr\\landscape\\rock_rmaos.dds"};
    const size_t sliceBytes = (16u + 4u + 1u) * 4u;
    atlas.pixels.assign(sliceBytes * atlas.paths.size(), 0);
    for (size_t i = 0; i < atlas.pixels.size(); ++i)
        atlas.pixels[i] = static_cast<std::uint8_t>((i * 37u + 11u) & 0xFFu);
    const auto path = temp / "pbr.satl";
    atlas.Save(path);
    auto loaded = SnanTextureAtlas::Load(path);
    CHECK(loaded.kind == AtlasKind::PbrMask);
    CHECK(loaded.paths == atlas.paths);
    CHECK(loaded.pixels == atlas.pixels);
    CHECK(loaded.FindSlice("textures\\pbr\\landscape\\rock_rmaos.dds") == 1u);
    auto resolveAtlas = SnanTextureAtlas::Load(path);
    viewer::Scene scene;
    scene.assets.resize(1);
    scene.assets[0].materials.resize(3);
    scene.assets[0].materials[0].pbrMaskPath = "textures\\pbr\\landscape\\rock_rmaos.dds";
    scene.assets[0].materials[1].flags = kMaterialFlagAlphaTest;
    scene.assets[0].materials[1].pbrMaskPath = "textures\\pbr\\landscape\\rock_rmaos.dds";
    scene.assets[0].materials[2].pbrMaskPath = "textures\\pbr\\landscape\\missing_rmaos.dds";
    viewer::ResolveRmaosAtlas(scene, resolveAtlas);
    CHECK(scene.pbrMaterials == 1u);
    CHECK(scene.assetRmaosSlices.size() == 1);
    if (scene.assetRmaosSlices.size() == 1)
    {
        CHECK(scene.assetRmaosSlices[0].size() == 3);
        if (scene.assetRmaosSlices[0].size() == 3)
        {
            CHECK(scene.assetRmaosSlices[0][0] == 1u);
            CHECK(scene.assetRmaosSlices[0][1] == 0u); // alpha-tested keeps legacy shading
            CHECK(scene.assetRmaosSlices[0][2] == 0u); // missing slice falls back
        }
    }
    viewer::ClearRmaosAtlas(scene);
    CHECK(scene.assetRmaosSlices.empty());
    CHECK(scene.pbrMaterials == 0u);

    pipeline::AtlasUpload upload(std::move(loaded));
    CHECK(upload.Paths() == atlas.paths);
    CHECK(!upload.Remapped());
    std::error_code ec;
    fs::remove_all(temp, ec);
}

void testPbrAtlasBake()
{
    const auto temp = scratchRoot();
    fs::create_directories(temp);
    const auto ddsPath = temp / "textures" / "pbr" / "test_rmaos.dds";
    fs::create_directories(ddsPath.parent_path());
    // Legacy DX9 header with A8B8G8R8 masks, one 4x4 mip. All 16 texels hold R=64, G=200, B=128, A=160.
    std::uint32_t h[32]{};
    h[0] = 0x20534444;
    h[1] = 124;
    h[2] = 0x1007 | 8; // CAPS | HEIGHT | WIDTH | PIXELFORMAT | PITCH
    h[3] = 4;
    h[4] = 4;
    h[5] = 16;
    h[19] = 32;
    h[20] = 0x41;
    h[22] = 32;
    h[23] = 0x000000FFu;
    h[24] = 0x0000FF00u;
    h[25] = 0x00FF0000u;
    h[26] = 0xFF000000u;
    h[27] = 0x1000;
    {
        std::ofstream out(ddsPath, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char *>(h), sizeof(h));
        for (int i = 0; i < 16; ++i)
        {
            const std::uint8_t px[4]{64, 200, 128, 160};
            out.write(reinterpret_cast<const char *>(px), 4);
        }
    }
    world::VirtualFileSystem vfs;
    vfs.MountLooseRoot(temp);
    const std::string path = "textures\\pbr\\test_rmaos.dds";
    const auto atlas = BakeDistantTextureAtlas(vfs, std::span(&path, 1),
        AtlasOptions{.sliceSize = 4, .maxSlices = 4, .kind = AtlasKind::PbrMask, .format = AtlasFormat::RGBA8});
    CHECK(atlas.kind == AtlasKind::PbrMask);
    CHECK(atlas.format == AtlasFormat::RGBA8);
    CHECK(atlas.paths.size() == 2);
    CHECK(atlas.FindSlice(path) == 1u);
    const size_t sliceBytes = (16u + 4u + 1u) * 4u;
    if (atlas.pixels.size() == sliceBytes * 2)
    {
        CHECK(atlas.pixels[0] == 255 && atlas.pixels[1] == 0 && atlas.pixels[2] == 255 && atlas.pixels[3] == 255);
        const auto *base = atlas.pixels.data() + sliceBytes;
        CHECK(base[0] == 64 && base[1] == 200 && base[2] == 128 && base[3] == 160);
    }
    else
        CHECK(false);
    std::error_code ec;
    fs::remove_all(temp, ec);
}

bool compilePbrShader(const fs::path &shader, const char *entry, std::initializer_list<D3D_SHADER_MACRO> macros)
{
    std::vector<D3D_SHADER_MACRO> list(macros);
    list.push_back({nullptr, nullptr});
    ID3DBlob *code = nullptr, *errors = nullptr;
    const HRESULT hr = D3DCompileFromFile(shader.c_str(), list.data(), D3D_COMPILE_STANDARD_FILE_INCLUDE, entry, "ps_5_0",
                                          D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &code, &errors);
    if (FAILED(hr))
    {
        std::printf("shader compile failed (%s / %s): %.*s\n", shader.string().c_str(), entry,
                    errors ? int(errors->GetBufferSize()) : 0, errors ? static_cast<const char *>(errors->GetBufferPointer()) : "");
    }
    if (errors)
        errors->Release();
    if (code)
        code->Release();
    return SUCCEEDED(hr);
}

void testPbrShaders()
{
    const fs::path dir = SNAN_SHADER_DIR;
    const auto draw = dir / "NaniteDraw.hlsl";
    CHECK(compilePbrShader(draw, "PSMain", {{"NANITE_GBUFFER", "1"}, {"NANITE_LIT_MAIN", "1"}, {"NANITE_MATERIAL", "1"},
                                             {"NANITE_INDEXED", "1"}, {"NANITE_ALPHA_TEST", "0"}}));
    CHECK(compilePbrShader(draw, "PSMain", {{"NANITE_GBUFFER", "1"}, {"NANITE_LIT_MAIN", "1"}, {"NANITE_MATERIAL", "1"},
                                             {"NANITE_INDEXED", "1"}, {"NANITE_ALPHA_TEST", "1"}}));
    CHECK(compilePbrShader(draw, "PSMain", {{"NANITE_GBUFFER", "1"}, {"NANITE_LIT_MAIN", "1"},
                                             {"NANITE_INDEXED", "1"}, {"NANITE_ALPHA_TEST", "0"}}));
    CHECK(compilePbrShader(draw, "PSMain", {{"NANITE_GBUFFER", "1"}, {"NANITE_LIT_MAIN", "1"}, {"NANITE_MATERIAL", "1"},
                                             {"NANITE_INDEXED", "0"}, {"NANITE_ALPHA_TEST", "0"}}));
    CHECK(compilePbrShader(draw, "PSMain", {{"NANITE_GBUFFER", "1"}, {"NANITE_LIT_MAIN", "1"},
                                             {"NANITE_INDEXED", "0"}, {"NANITE_ALPHA_TEST", "0"}}));
    CHECK(compilePbrShader(dir / "NaniteVisResolve.hlsl", "VisResolvePS",
                           {{"NANITE_GBUFFER", "1"}, {"NANITE_MATERIAL", "1"}, {"NANITE_INDEXED", "1"}}));
}

void testMo2AutoMaster()
{
    const auto temp = scratchRoot();
    const auto overwrite = temp / "overwrite";
    const auto mod = temp / "mods" / "AutoMasterMod";
    const auto stock = temp / "stock";
    const auto profile = temp / "profiles" / "AutoProfile";
    fs::create_directories(overwrite);
    fs::create_directories(mod);
    fs::create_directories(stock);
    fs::create_directories(profile);
    writeFile(stock / "Skyrim.esm", "esm");
    auto writeEsp = [&](const fs::path &path, bool esmFlag) {
        std::array<std::uint32_t, 3> header{0x34534554u, 0u, esmFlag ? 1u : 0u};
        writeFile(path, std::string_view(reinterpret_cast<const char *>(header.data()), sizeof(header)));
    };
    writeEsp(mod / "AutoMaster.esp", true);
    writeEsp(mod / "ActiveMaster.esp", true);
    writeEsp(mod / "Plain.esp", false);
    writeFile(profile / "modlist.txt", "+AutoMasterMod\n");
    writeFile(profile / "plugins.txt", "# test\r\n*Skyrim.esm\r\n*ActiveMaster.esp\r\n");
    writeFile(profile / "loadorder.txt", "Skyrim.esm\r\nAutoMaster.esp\r\nActiveMaster.esp\r\nPlain.esp\r\n");
    world::VirtualFileSystem vfs;
    world::Mo2Options options;
    options.directory = temp;
    options.profile = "AutoProfile";
    options.stockData = stock;
    const auto mounted = world::MountMo2Profile(vfs, options);
    bool hasAuto = false, hasPlain = false;
    int activeMasterCount = 0;
    for (const auto &plugin : mounted.plugins) {
        const auto lower = [](std::string s) {
            for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return s;
        }(plugin.filename().string());
        if (lower == "automaster.esp") hasAuto = true;
        if (lower == "plain.esp") hasPlain = true;
        if (lower == "activemaster.esp") ++activeMasterCount;
    }
    CHECK(hasAuto);  // ESM-flagged .esp in loadorder.txt is auto-loaded despite missing from plugins.txt
    CHECK(!hasPlain); // unflagged .esp missing from plugins.txt stays inactive
    CHECK(activeMasterCount == 1); // listed ESM-flagged .esp must not be emitted twice by the auto-master path
    std::error_code ec;
    fs::remove_all(temp, ec);
}
std::vector<PbrModRoot> collectProfileRoots(const fs::path &root, const std::string &profile,
                                            const fs::path &stockData = {}, world::VirtualFileSystem *mountTo = nullptr)
{
    const auto mods = root / "mods";
    const auto modlist = root / "profiles" / fs::path(std::u8string(reinterpret_cast<const char8_t *>(profile.data()), profile.size())) /
                         "modlist.txt";
    std::ifstream in(modlist, std::ios::binary);
    if (!in)
    {
        return {};
    }
    std::vector<PbrModRoot> roots;
    const auto addRoot = [&](std::string name, const fs::path &path) {
        std::error_code ec;
        if (!fs::is_directory(path, ec))
            return;
        if (mountTo)
            mountTo->MountLooseRoot(path);
        roots.push_back({std::move(name), path});
    };
    addRoot("overwrite", root / "overwrite");
    for (std::string line; std::getline(in, line);)
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.size() < 2 || line[0] != '+')
            continue;
        const std::string name = line.substr(1);
        if (name.ends_with("_separator"))
            continue;
        const fs::path rel(std::u8string(reinterpret_cast<const char8_t *>(name.data()), name.size()));
        if (rel.has_parent_path() || rel == "." || rel == "..")
            continue;
        addRoot(name, mods / rel);
    }
    if (!stockData.empty())
        addRoot("", stockData);
    return roots;
}

int scanRealProfile(const fs::path &root, const std::string &profile)
{
    world::VirtualFileSystem vfs;
    const auto roots = collectProfileRoots(root, profile, {}, &vfs);
    if (roots.empty())
    {
        std::printf("Cannot open profile modlist\n");
        return 2;
    }
    std::string error, report;
    auto rules = PbrMaterialRules::Create(vfs, roots, PbrMaterialRules::Mode::Auto, &error, &report);
    if (!rules)
    {
        std::printf("Real profile PBR scan: inactive\n%s%s\n", error.c_str(), report.c_str());
        return 1;
    }
    const auto s = rules->stats();
    std::printf("Real profile PBR scan: roots=%zu, configFiles=%zu, configs=%zu, entries=%zu, key=%016llx\n",
                roots.size(), s.configFiles, s.configs, s.entries, static_cast<unsigned long long>(rules->key()));
    std::printf("%s", report.c_str());
    if (!error.empty())
        std::printf("errors: %s\n", error.c_str());
    return s.configs && s.entries ? 0 : 1;
}

int stockProfileSample(const fs::path &root, const std::string &profile, const fs::path &stockData,
                       const std::string &meshCsv)
{
    world::VirtualFileSystem vfs;
    const auto roots = collectProfileRoots(root, profile, stockData, &vfs);
    if (roots.empty())
    {
        std::printf("Cannot open profile modlist\n");
        return 2;
    }
    std::error_code ec;
    vfs.MountLooseRoot(stockData);
    for (const char *name : {"Skyrim - Meshes0.bsa", "Skyrim - Meshes1.bsa"})
        if (fs::exists(stockData / name, ec))
            vfs.MountArchive(stockData / name);
    std::string error, report;
    auto rules = PbrMaterialRules::Create(vfs, roots, PbrMaterialRules::Mode::Auto, &error, &report);
    if (!rules)
    {
        std::printf("Stock PBR rules unavailable: %s%s\n", error.c_str(), report.c_str());
        return 1;
    }
    std::printf("%s", report.c_str());
    size_t totalShapes = 0, totalPatched = 0, totalPbrDiffuse = 0, totalPbrNormal = 0, totalPbrMasks = 0, totalMissing = 0;
    size_t offset = 0;
    while (offset <= meshCsv.size())
    {
        const size_t comma = meshCsv.find(',', offset);
        const auto raw = meshCsv.substr(offset, comma == std::string::npos ? std::string::npos : comma - offset);
        offset = comma == std::string::npos ? meshCsv.size() + 1 : comma + 1;
        if (raw.empty())
            continue;
        const auto meshPath = world::NormalizeVirtualPath(raw);
        std::vector<uint8_t> bytes;
        if (meshPath.empty() || !vfs.ReadFile(meshPath, bytes))
        {
            std::printf("  %s: not found in VFS\n", raw.c_str());
            continue;
        }
        std::vector<RawSubmeshInput> shapes;
        std::uint64_t hash = 0;
        if (!LoadNifFromMemory(bytes, meshPath, {}, shapes, hash, &error))
        {
            std::printf("  %s: load failed %s\n", raw.c_str(), error.c_str());
            continue;
        }
        const auto patched = rules->Apply(meshPath, shapes);
        size_t pbrD = 0, pbrN = 0, pbrM = 0, missing = 0, shown = 0;
        for (const auto &shape : shapes)
        {
            const auto &m = shape.material;
            if (m.diffusePath.starts_with("textures\\pbr\\"))
            {
                ++pbrD;
                if (!vfs.Exists(m.diffusePath))
                    ++missing;
            }
            if (m.normalPath.starts_with("textures\\pbr\\"))
            {
                ++pbrN;
                if (!vfs.Exists(m.normalPath))
                    ++missing;
            }
            if (!m.pbrMaskPath.empty())
            {
                ++pbrM;
                if (!vfs.Exists(m.pbrMaskPath))
                    ++missing;
            }
            if (shown < 2 && m.diffusePath.starts_with("textures\\pbr\\"))
            {
                ++shown;
                std::printf("    %s -> %s | %s | mask %s (rough %.2f spec %.3f)\n", shape.name.c_str(), m.diffusePath.c_str(),
                            m.normalPath.c_str(), m.pbrMaskPath.c_str(), m.pbrRoughnessScale, m.pbrSpecularLevel);
            }
        }
        std::printf("  %s: shapes=%zu patched=%zu pbrDiffuse=%zu pbrNormal=%zu pbrMasks=%zu missingTargets=%zu\n", meshPath.c_str(),
                    shapes.size(), patched, pbrD, pbrN, pbrM, missing);
        totalShapes += shapes.size();
        totalPatched += patched;
        totalPbrDiffuse += pbrD;
        totalPbrNormal += pbrN;
        totalPbrMasks += pbrM;
        totalMissing += missing;
    }
    std::printf("Stock sample total: shapes=%zu patched=%zu pbrDiffuse=%zu pbrNormal=%zu pbrMasks=%zu missingTargets=%zu\n",
                totalShapes, totalPatched, totalPbrDiffuse, totalPbrNormal, totalPbrMasks, totalMissing);
    return totalPbrMasks && !totalMissing ? 0 : 1;
}

int sampleRealMesh(const fs::path &modRoot, const std::string &meshRel)
{
    const fs::path rel(std::u8string(reinterpret_cast<const char8_t *>(meshRel.data()), meshRel.size()));
    const auto nifPath = modRoot / rel;
    world::VirtualFileSystem vfs;
    vfs.MountLooseRoot(modRoot);
    const std::array<PbrModRoot, 1> roots{{{.name = "sample-pbr-mod", .path = modRoot}}};
    std::string error, report;
    auto rules = PbrMaterialRules::Create(vfs, roots, PbrMaterialRules::Mode::On, &error, &report);
    if (!rules)
    {
        std::printf("Sample PBR rules unavailable: %s%s\n", error.c_str(), report.c_str());
        return 1;
    }
    std::vector<RawSubmeshInput> shapes;
    std::uint64_t hash = 0;
    if (!LoadNif(nifPath, {}, shapes, hash, &error))
    {
        std::printf("Cannot load sample NIF: %s\n", error.c_str());
        return 1;
    }
    const auto virtualMesh = world::NormalizeVirtualPath(meshRel);
    const auto patched = rules->Apply(virtualMesh, shapes);
    size_t missingDiffuse = 0, missingNormal = 0, pbrDiffuse = 0, pbrNormal = 0;
    size_t shown = 0;
    for (const auto &shape : shapes)
    {
        const auto &m = shape.material;
        if (m.diffusePath.starts_with("textures\\pbr\\"))
        {
            ++pbrDiffuse;
            if (!vfs.Exists(m.diffusePath))
            {
                ++missingDiffuse;
                std::printf("Missing PBR diffuse: %s\n", m.diffusePath.c_str());
            }
        }
        if (m.normalPath.starts_with("textures\\pbr\\"))
        {
            ++pbrNormal;
            if (!vfs.Exists(m.normalPath))
            {
                ++missingNormal;
                std::printf("Missing PBR normal: %s\n", m.normalPath.c_str());
            }
        }
        if (shown < 4 && m.diffusePath.starts_with("textures\\pbr\\"))
        {
            ++shown;
            std::printf("  %s -> %s | %s\n", shape.name.c_str(), m.diffusePath.c_str(), m.normalPath.c_str());
        }
    }
    std::printf("Sample PBR apply: shapes=%zu patched=%zu pbrDiffuse=%zu pbrNormal=%zu missingDiffuse=%zu missingNormal=%zu\n",
                shapes.size(), patched, pbrDiffuse, pbrNormal, missingDiffuse, missingNormal);
    std::printf("%s", report.c_str());
    return pbrDiffuse && pbrNormal && !missingDiffuse && !missingNormal ? 0 : 1;
}
} // namespace

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc == 4 && std::string_view(argv[1]) == "--list-bsa")
    {
        try
        {
            world::BsaReader reader(fs::path(std::u8string(reinterpret_cast<const char8_t *>(argv[2]), std::char_traits<char>::length(argv[2]))));
            for (const auto &name : reader.FilesIn(argv[3]))
                std::printf("%s\n", name.c_str());
            return 0;
        }
        catch (const std::exception &e)
        {
            std::printf("BSA list failed: %s\n", e.what());
            return 1;
        }
    }
    if (argc == 4 && std::string_view(argv[1]) == "--profile")
        return scanRealProfile(fs::path(std::u8string(reinterpret_cast<const char8_t *>(argv[2]), std::char_traits<char>::length(argv[2]))),
                               argv[3]);
    if (argc == 4 && std::string_view(argv[1]) == "--sample")
        return sampleRealMesh(fs::path(std::u8string(reinterpret_cast<const char8_t *>(argv[2]), std::char_traits<char>::length(argv[2]))),
                              argv[3]);
    if (argc == 6 && std::string_view(argv[1]) == "--stock-sample")
        return stockProfileSample(
            fs::path(std::u8string(reinterpret_cast<const char8_t *>(argv[2]), std::char_traits<char>::length(argv[2]))),
            argv[3],
            fs::path(std::u8string(reinterpret_cast<const char8_t *>(argv[4]), std::char_traits<char>::length(argv[4]))),
            argv[5]);
    if (argc == 10 && std::string_view(argv[1]) == "--builder-record")
        return writeBuilderRecord(utf8Path(argv[2]), utf8Path(argv[3]), utf8Path(argv[4]), argv[5],
                                  std::stoull(argv[6]), static_cast<std::uint32_t>(std::stoul(argv[7])),
                                  static_cast<std::uint32_t>(std::stoul(argv[8])),
                                  static_cast<std::uint32_t>(std::stoul(argv[9])));
    if ((argc == 3 || argc == 4) && std::string_view(argv[1]) == "--verify-cache")
        return verifyCandidateWorld(utf8Path(argv[2]), argc == 4 ? utf8Path(argv[3]) : fs::path{});
    std::printf("selftest: basic\n");
    testBasic();
    std::printf("selftest: matcher edges\n");
    testMatcherEdges();
    std::printf("selftest: priority owner\n");
    testPriorityOwner();
    std::printf("selftest: cook world\n");
    testCookWorld();
    std::printf("selftest: snan v1/v2 compatibility\n");
    testSnanCompat();
    std::printf("selftest: pbr mask atlas and scene resolve\n");
    testPbrMaskAtlas();
    std::printf("selftest: pbr atlas bake\n");
    testPbrAtlasBake();
    std::printf("selftest: shader compile\n");
    testPbrShaders();
    std::printf("selftest: MO2 ESM-flagged ESP auto master\n");
    testMo2AutoMaster();
    std::printf("PBR selftest: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
