#pragma once
#include "core/DagBuilder.h"
#include "world/AnimationCatalog.h"
#include "world/BsaReader.h"
#include "world/WorldCacheFormat.h"
#include <functional>
#include <map>
#include <memory>
#include <unordered_map>
#include <thread>
#include <optional>
#include <utility>
namespace snan::pipeline
{
using SwldWorldData = world::ScannedWorldspace;
struct CookMemo;
struct CookedMesh;
class PbrMaterialRules;
class PreviousGeometry;
struct CookWorldOptions
{
    unsigned threads = std::thread::hardware_concurrency();
    bool forceRebuild = false;
    DagBuildConfig dagConfig;
    size_t maxMeshes = 0;
    // Read-only source of previously published MO2 geometry for a fresh output folder.
    std::filesystem::path reuseDirectory;
    PreviousGeometry *previous{}; // Optional: the same folder, opened earlier.
    bool writeReuseIndex = false;
    // The packager owns a new directory. Only the published reuse index survives.
    bool package = false;
    // Meshes done and in total. Called from the worker threads.
    std::function<void(size_t, size_t)> progress;
    // Each mesh with geometry as soon as it is there, but not its copies. Called from the worker threads.
    std::function<void(const CookedMesh &)> cooked;
    // Take unchanged geometry from reuseDirectory as hard links where the drive allows it.
    // Only for a private cache whose older build is deleted afterwards.
    bool linkReuse = false;
    // Several cooks in one process. The first fills it. Later ones take known geometry from it without
    // reading a source or writing a file, so their folders hold only what is new.
    CookMemo *memo{};
    // Know an unchanged source by its file, without reading it. Its cooked geometry is still verified.
    bool fastSources = false;
    // Optional cook-time PBR material resolver (PGLite TruePBR rules). Its key
    // is folded into the geometry recipe, so caches from another rule state
    // are rebuilt instead of silently reusing a different material set.
    const PbrMaterialRules *pbr = nullptr;
    size_t geometryCacheBytes{}; // Per pass, for models with identical geometry but different materials.
    uint64_t started{}; // FILETIME clock. Sources changed later are read again by the next build.
};
enum class CookStatus : uint32_t
{
    Cooked,
    CacheHit,
    SkippedNonRenderable,
    Failed
};
struct MeshExtents
{
    std::array<float, 3> lo{}, hi{};
};
struct CookedMesh
{
    std::string snanRelPath, error;
    uint64_t sourceHash{}, totalTris{}, diskBytes{}, recipe{};
    uint32_t submeshCount{}, clusterCount{};
    CookStatus status = CookStatus::Failed;
    std::vector<std::string> diffusePaths, normalPaths, pbrPaths;
    // Transient only. Recover these from SNAN on a hit, including pre-existing SMAN packages.
    std::vector<std::pair<std::string, float>> diffuseTests;
    std::vector<std::string> foliageUses;
    // One per confirmed opaque consumer. Preserve repeats to detect shared diffuse alpha.
    std::vector<std::string> opaqueUses;
    std::optional<MeshExtents> extents; // Transient bounds from the actual cold or verified warm SNAN.
    std::optional<bool> animated; // Transient. Whether the source has animation data, if known.
};
struct WorldCookManifest
{
    std::vector<CookedMesh> meshes; // SWLD mesh-index order
    std::vector<std::string> diffusePaths, normalPaths, pbrPaths;
    std::filesystem::path geometryRoot; // Integrated cook only. Never serialized to SMAN.
    std::filesystem::path sharedRoot; // Holds what a CookMemo left out of geometryRoot.
    std::filesystem::path MeshFile(const CookedMesh &mesh) const;
};
// The geometry of an earlier build. Opening it starts to read and check its files on the side, so that a cook
// that needs them a few seconds later finds most of them checked. A damaged or stale file is only a cache miss.
class PreviousGeometry
{
    struct Impl;
    std::unique_ptr<Impl> impl_;

  public:
    // Without threads nothing happens before Take(). `more` names files to have in memory afterwards.
    // Making thousands of hard links takes seconds, so with a `target`, the folder of the new build, they
    // are made ahead too. CookWorld() removes the ones that it has no use for.
    explicit PreviousGeometry(const std::filesystem::path &root, unsigned threads = 0,
                              std::vector<std::filesystem::path> more = {}, std::filesystem::path target = {});
    ~PreviousGeometry();
    const std::vector<CookedMesh> &Meshes() const; // Empty if there is nothing to reuse.
    const std::filesystem::path &Target() const;
    uint64_t Digest(size_t mesh) const;
    // The record with all that its file adds to it. Null if the file is not the one that was written.
    const CookedMesh *Take(size_t mesh, bool *linked = nullptr) const;
    // The new build makes this file itself. From here on there is no link in its place.
    void Leave(const std::string &file) const;
    void RemoveUnused() const;
};
// Geometry of an earlier cook of the same files.
struct CookMemo
{
    std::filesystem::path root;
    std::unordered_map<std::string, uint64_t> sources; // NIF path to the hash of its bytes
    std::map<std::pair<uint64_t, uint64_t>, CookedMesh> meshes; // By source hash and recipe
};
struct WorldCookStats
{
    uint64_t totalMeshes{}, cooked{}, cacheHits{}, skippedNonRenderable{}, failed{}, totalInputTris{}, totalClusters{},
        totalDiskBytes{}, strippedAlphaBlended{};
    double wallTimeMs{};
};
WorldCookManifest LoadWorldCookManifest(const std::filesystem::path &path);
WorldCookStats CookWorld(const SwldWorldData &world, const world::VirtualFileSystem &vfs,
                         const std::filesystem::path &cacheDir, const CookWorldOptions &options,
                         WorldCookManifest &manifest);
// Optional cache directories hold a cooker-only fingerprint binding world.sani to
// the ordered, verified mesh inputs. The caller still publishes and checks world.sani.
world::AnimationCatalog ExtractWorldAnimations(const SwldWorldData &world, const world::VirtualFileSystem &vfs,
                                               const WorldCookManifest &manifest,
                                               unsigned threads = std::thread::hardware_concurrency(),
                                               const std::filesystem::path &previous = {},
                                               const std::filesystem::path &output = {});
struct SnanTextureAtlas;
// After preflight, register a path alias for this exact NIF + resolved MODS combination.
// Unmodified aliases of the original source keep their ordinary identity.
bool RegisterAlternateMesh(SwldWorldData &world, world::CityPart &part);
// Proposals are staged as optional meshes. Only a complete cook and diffuse
// atlas can replace a placement. Standalone additions retain separate ownership in SWLD.
void PrepareCityBuildings(SwldWorldData &world, std::span<world::CityBuilding> plans,
                          const world::VirtualFileSystem &vfs);
std::string ApplyCityBuildings(SwldWorldData &world, std::span<world::CityBuilding> plans,
                               const WorldCookManifest &manifest, const SnanTextureAtlas &diffuse,
                               const SnanTextureAtlas *normal = nullptr);
// Mount stock mesh or texture archives in numeric order. Loose files take precedence.
void MountStockData(world::VirtualFileSystem &vfs, const std::filesystem::path &dir, bool textures);
} // namespace snan::pipeline
