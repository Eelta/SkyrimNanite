#include "pipeline/QuestTrees.h"
#include "pipeline/DistantTextureAtlas.h"
#include "core/NifLoader.h"
#include <algorithm>
#include <format>
#include <fstream>
#include <stdexcept>
#include <unordered_set>

namespace snan::pipeline
{
void PrepareQuestTrees(SwldWorldData &world, world::QuestTreePlan &plan, const world::VirtualFileSystem &vfs)
{
    if (!plan.rejection.empty()) throw std::runtime_error("Quest tree rejected: " + plan.rejection);
    auto &catalog = plan.catalog;
    if (catalog.worldspaceFormId != world.worldspaceFormId || catalog.loadOrderHash != world.loadOrderHash ||
        catalog.questTrees.size() != world::questRoles.size() || world.meshes.size() > UINT32_MAX - world::questRoles.size())
        throw std::runtime_error("Quest tree plan does not match the scanned world");
    for (auto &r : catalog.questTrees)
    {
        const auto &path = plan.paths.at(r.role);
        std::vector<uint8_t> bytes;
        std::vector<RawSubmeshInput> shapes;
        if (!path.starts_with("meshes\\") || !path.ends_with(".nif") || path != world::NormalizeVirtualPath(path) ||
            !vfs.ReadFile(path, bytes) || bytes.size() > (64ull << 20) ||
            !LoadNifFromMemory(bytes, path, {.requireRigidShell = true}, shapes, r.sourceHash) || !r.sourceHash)
            throw std::runtime_error("Missing or incomplete quest tree source: " + path);
        r.pathHash = world::QuestPathHash(path, r.sourceHash);
        const auto it = std::ranges::find(world.meshes, path, &world::WorldMesh::path);
        r.meshIndex = uint32_t(it - world.meshes.begin());
        if (it == world.meshes.end()) world.meshes.push_back({path, world::FormType::Tree});
        else if (it->type != world::FormType::Tree || world.alternateMeshes.contains(r.meshIndex))
            throw std::runtime_error("Conflicting quest tree mesh type: " + path);
    }
    catalog.questMeshCount = uint32_t(world.meshes.size());
}

void VerifyQuestTrees(const SwldWorldData &world, const world::QuestTreePlan &plan,
                      const WorldCookManifest &manifest, const SnanTextureAtlas &diffuse,
                      const SnanTextureAtlas &normal)
{
    if (manifest.geometryRoot.empty() || plan.catalog.questMeshCount != world.meshes.size() ||
        manifest.meshes.size() != world.meshes.size() || diffuse.kind != AtlasKind::Diffuse || normal.kind != AtlasKind::Normal)
        throw std::runtime_error("Incomplete quest tree cook");
    auto resolves = [](const SnanTextureAtlas &atlas, const std::string &source) {
        auto p = world::NormalizeVirtualPath(source);
        return !p.empty() && atlas.FindSlice(p.starts_with("textures\\") ? p : "textures\\" + p) != 0;
    };
    std::unordered_set<uint32_t> checked;
    for (const auto &r : plan.catalog.questTrees)
    {
        const auto &m = manifest.meshes.at(r.meshIndex);
        const auto &path = plan.paths.at(r.role);
        if (path != world.meshes.at(r.meshIndex).path || m.sourceHash != r.sourceHash ||
            m.snanRelPath != std::format("meshes/{:016x}-rest.snan", r.sourceHash) ||
            (m.status != CookStatus::Cooked && m.status != CookStatus::CacheHit) ||
            !m.recipe || !m.error.empty() || !m.diskBytes || m.diskBytes > (64ull << 20) || !m.clusterCount ||
            std::ranges::any_of(world.instances, [&](const auto &p) {
                return p.formId == r.formId || p.enableParentFormId == r.marker;
            }))
            throw std::runtime_error("Quest tree ownership or source changed: " + path);
        if (!checked.insert(r.meshIndex).second) continue;
        const auto file = manifest.MeshFile(m);
        std::ifstream in(file, std::ios::binary);
        std::vector<SnanMaterialRecord> materials;
        SnanAsset asset;
        if (!in || std::filesystem::file_size(file) != m.diskBytes ||
            !ReadSnanDiffuseMaterials(in, m.diskBytes, m.sourceHash, materials) ||
            !LoadSnanFile(file, asset) || asset.sourceHash != r.sourceHash ||
            asset.clusters.size() != m.clusterCount || asset.submeshes.size() != m.submeshCount ||
            asset.materials.empty() || !(asset.flags & kAssetFlagFoliage))
            throw std::runtime_error("Invalid quest tree SNAN: " + path);
        bool opaque = false, foliage = false;
        for (const auto &mat : asset.materials)
        {
            if ((mat.flags & kMaterialFlagAlphaBlend) || !resolves(diffuse, mat.diffusePath) ||
                !resolves(normal, mat.normalPath))
                throw std::runtime_error("Unsupported quest tree material: " + path);
            opaque |= (mat.flags & kMaterialFlagAlphaTest) == 0;
            foliage |= (mat.flags & kMaterialFlagAlphaTest) && (mat.flags & kMaterialFlagFoliage);
        }
        if (!opaque || !foliage) throw std::runtime_error("Quest tree lacks a trunk or cutouts: " + path);
    }
}
}
