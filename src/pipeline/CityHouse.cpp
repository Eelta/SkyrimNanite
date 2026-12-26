#include "pipeline/CityHouse.h"
#include "pipeline/DistantTextureAtlas.h"
#include <DirectXMath.h>
#include <algorithm>
#include <cmath>
#include <format>
#include <fstream>

namespace snan::pipeline
{
namespace
{
using Point = std::array<float, 3>;
using world::WorldInstance;
using world::FormType;
using namespace DirectX;

bool valid(const MeshExtents &box)
{
    for (size_t i = 0; i < 3; ++i)
        if (!std::isfinite(box.lo[i]) || !std::isfinite(box.hi[i]) || box.lo[i] > box.hi[i]) return false;
    return true;
}

XMMATRIX transform(const WorldInstance &r)
{
    // Same row-vector convention and fallback scale as the viewer's MakeSkyrimRefTransform.
    const float s = r.scale > 0 ? r.scale : 1.f;
    return XMMatrixScaling(s, s, s) * XMMatrixRotationZ(-r.rot[2]) * XMMatrixRotationY(-r.rot[1]) *
           XMMatrixRotationX(-r.rot[0]) * XMMatrixTranslation(r.pos[0], r.pos[1], r.pos[2]);
}

// Compare transformed boxes by interval arithmetic. A witness may be in a
// different cell, a different kit or an alternate-textured variant.
bool overlaps(const MeshExtents &box, const XMFLOAT4X4 &toHouse, const MeshExtents &target)
{
    for (size_t k = 0; k < 3; ++k)
    {
        float lo = toHouse.m[3][k], hi = lo;
        for (size_t j = 0; j < 3; ++j)
        {
            const float a = box.lo[j] * toHouse.m[j][k], b = box.hi[j] * toHouse.m[j][k];
            lo += std::min(a, b);
            hi += std::max(a, b);
        }
        if (!std::isfinite(lo) || !std::isfinite(hi)) return true;
        if (hi < target.lo[k] - 1.f || lo > target.hi[k] + 1.f) return false;
    }
    return true;
}

bool readGeometry(const WorldCookManifest &manifest, const CookedMesh &mesh, SnanAsset &asset)
{
    if (!mesh.sourceHash || !mesh.extents || !mesh.diskBytes || mesh.diskBytes > (64ull << 20) ||
        !mesh.clusterCount || (mesh.status != CookStatus::Cooked && mesh.status != CookStatus::CacheHit) ||
        (mesh.snanRelPath != std::format("meshes/{:016x}.snan", mesh.sourceHash) &&
         mesh.snanRelPath != std::format("meshes/{:016x}-rest.snan", mesh.sourceHash))) return false;
    const auto path = manifest.MeshFile(mesh);
    std::error_code ec;
    if (std::filesystem::file_size(path, ec) != mesh.diskBytes || ec) return false;
    // Verify all section lengths against the bounded file before loading geometry.
    std::ifstream input(path, std::ios::binary);
    std::vector<SnanMaterialRecord> check;
    if (!input || !ReadSnanDiffuseMaterials(input, mesh.diskBytes, mesh.sourceHash, check) ||
        !LoadSnanFile(path, asset) || asset.sourceHash != mesh.sourceHash ||
        asset.clusters.size() != mesh.clusterCount || asset.materials.empty()) return false;
    for (size_t i = 0; i < 3; ++i)
        if (mesh.extents->lo[i] != asset.aabbMin[i] || mesh.extents->hi[i] != asset.aabbMax[i]) return false;
    return true;
}

bool completeShell(const SnanAsset &asset, const SnanTextureAtlas &diffuse, const SnanTextureAtlas &normal)
{
    if (asset.flags & kAssetFlagFoliage) return false;
    bool opaque = false;
    auto has = [](const SnanTextureAtlas &atlas, const std::string &source) {
        auto name = world::NormalizeVirtualPath(source);
        if (name.empty()) return false;
        return atlas.FindSlice(name.starts_with("textures\\") ? name : "textures\\" + name) != 0;
    };
    for (const auto &m : asset.materials)
    {
        if ((m.flags & (kMaterialFlagAlphaBlend | kMaterialFlagFoliage)) ||
            !has(diffuse, m.diffusePath) || !has(normal, m.normalPath)) return false;
        opaque |= !(m.flags & kMaterialFlagAlphaTest);
    }
    return opaque;
}

struct Footprint
{
    MeshExtents query;
    float bottom{}, height{};
    std::array<bool, 9> supported{};

    explicit Footprint(const MeshExtents &box) : query(box), bottom(box.lo[2]), height(box.hi[2] - bottom)
    {
        query.lo[2] = bottom - height * .125f;
    }

    bool inspect(const Point &a, const Point &b, const Point &c, bool support)
    {
        // Accept false positives at oblique corners. Every intersecting triangle
        // in the upper three quarters vetoes the entire proposed house.
        for (size_t i = 0; i < 3; ++i)
            if (std::max({a[i], b[i], c[i]}) < query.lo[i] || std::min({a[i], b[i], c[i]}) > query.hi[i])
                return true;
        const float top = std::max({a[2], b[2], c[2]});
        if (top >= bottom + .25f * height) return false;
        // A moving, conditional or cutout obstacle may not enter the base either.
        if (!support) return top < bottom;

        const float x1 = b[0] - a[0], y1 = b[1] - a[1], x2 = c[0] - a[0], y2 = c[1] - a[1];
        const float det = x1*y2 - y1*x2;
        if (std::abs(det) < 1e-5f) return true;
        for (size_t k = 0; k < supported.size(); ++k)
        {
            const float x = std::lerp(query.lo[0], query.hi[0], .25f * float(1 + k % 3)) - a[0];
            const float y = std::lerp(query.lo[1], query.hi[1], .25f * float(1 + k / 3)) - a[1];
            const float u = (x*y2 - y*x2) / det, v = (x1*y - y1*x) / det;
            if (u < 0 || v < 0 || u+v > 1) continue;
            const float z = a[2] + u*(b[2]-a[2]) + v*(c[2]-a[2]);
            if (std::abs(z - bottom) <= .125f * height) supported[k] = true;
        }
        return true;
    }

    bool inspect(const SnanAsset &asset, const XMFLOAT4X4 &m, bool fixed)
    {
        for (const auto &c : asset.clusters)
        {
            if (c.refinedGroup >= 0) continue;
            const auto mat = UnpackClusterMaterial(c.packedMeta);
            if (mat >= asset.materials.size()) return false;
            const auto flags = asset.materials[mat].flags;
            const bool ground = fixed && !(flags & (kMaterialFlagAlphaTest | kMaterialFlagAlphaBlend | kMaterialFlagFoliage));
            for (uint32_t j = 0; j < UnpackClusterTriangleCount(c.packedCounts); ++j)
            {
                const auto packed = asset.packedTriangles[size_t(c.triangleOffset) + j];
                Point p[3]{};
                for (uint32_t corner = 0; corner < 3; ++corner)
                {
                    const auto local = (packed >> (8 * corner)) & 255u;
                    const auto *v = asset.vertices[size_t(c.vertexOffset) + local].pos;
                    for (size_t d = 0; d < 3; ++d)
                    {
                        p[corner][d] = v[0]*m.m[0][d] + v[1]*m.m[1][d] + v[2]*m.m[2][d] + m.m[3][d];
                        if (!std::isfinite(p[corner][d])) return false;
                    }
                }
                if (!inspect(p[0], p[1], p[2], ground)) return false;
            }
        }
        return true;
    }
};

std::string evaluate(const SwldWorldData &scene, const WorldCookManifest &manifest,
                     const SnanTextureAtlas &diffuse, const SnanTextureAtlas &normal, world::CityHouse &house)
{
    const auto &r = house.child;
    if (r.meshIndex >= manifest.meshes.size()) return "invalid house mesh slot";
    const auto &shell = manifest.meshes[r.meshIndex];
    const auto witness = std::ranges::find_if(scene.instances, [&](const auto &other) {
        return other.baseFormId == r.baseFormId && other.meshIndex == r.meshIndex &&
               other.type == FormType::Static && !other.enableParentFormId && !other.enableParentFlags;
    });
    if (witness == scene.instances.end()) return "no surviving parent use";
    house.exemplar = witness->formId;
    if (!house.sourceHash || shell.sourceHash != house.sourceHash) return "unverified or changed source NIF";
    if (!world::IsValidCityHouse(scene, house)) return "invalid ownership or conflicting proxy";
    if (!shell.extents || !valid(*shell.extents)) return "missing shell bounds";
    for (size_t i = 0; i < 3; ++i)
    {
        const auto span = shell.extents->hi[i] - shell.extents->lo[i];
        if (!(span > 0 && span <= 4096)) return "unbounded or degenerate shell";
    }
    {
        SnanAsset asset;
        if (!readGeometry(manifest, shell, asset) || !completeShell(asset, diffuse, normal))
            return "unverified geometry or missing material";
    }

    Footprint test(*shell.extents);
    const XMMATRIX inverse = XMMatrixInverse(nullptr, transform(r));
    auto relative = [&](const WorldInstance &other) {
        XMFLOAT4X4 m;
        XMStoreFloat4x4(&m, transform(other) * inverse);
        return m;
    };
    // Never pick whichever conflicting child happened to be evaluated first.
    for (const auto &proposal : scene.houseCandidates)
    {
        const auto &other = proposal.child;
        if (other.formId == r.formId) continue;
        if (other.meshIndex >= manifest.meshes.size()) return "unknown nearby proposal";
        const auto &ext = manifest.meshes[other.meshIndex].extents;
        if (!ext || !valid(*ext) || overlaps(*ext, relative(other), test.query))
            return "ambiguous child occupancy";
    }

    // No distance-based shortcut. Objects can have very distant pivots. Reject
    // uncertain geometry rather than assuming an empty lot. The only failed
    // records ignored are physically absent sources outside neighboring cells.
    size_t examined = 0;
    uint64_t budget = 128ull << 20;
    for (const auto &other : scene.instances)
    {
        if (other.meshIndex >= manifest.meshes.size()) return "invalid parent mesh slot";
        const auto &m = manifest.meshes[other.meshIndex];
        if (m.status == CookStatus::SkippedNonRenderable) continue;
        if (m.status == CookStatus::Failed && m.error == "Mesh absent from VFS" &&
            (std::abs(int64_t(other.cellX) - r.cellX) > 1 || std::abs(int64_t(other.cellY) - r.cellY) > 1))
            continue;
        if (!m.extents || !valid(*m.extents)) return "unresolved parent geometry";
        const auto matrix = relative(other);
        if (!overlaps(*m.extents, matrix, test.query)) continue;
        if (++examined > 256 || m.diskBytes > budget) return "occupancy budget exceeded";
        budget -= m.diskBytes;
        SnanAsset asset;
        if (!readGeometry(manifest, m, asset)) return "unreadable neighboring geometry";
        const bool fixed = other.type == FormType::Static && !other.enableParentFormId && !other.enableParentFlags;
        if (!test.inspect(asset, matrix, fixed))
            return std::format("occupied or invalid parent {:08X}", other.formId);
    }
    if (!std::ranges::all_of(test.supported, [](bool supported) { return supported; }))
        return "unsupported footprint";
    return {};
}
} // namespace

std::string ApplyStandaloneHouses(SwldWorldData &scene, const WorldCookManifest &manifest,
                                  const SnanTextureAtlas &diffuse, const SnanTextureAtlas *normal)
{
    const auto &candidates = scene.houseCandidates;
    if (candidates.empty())
    {
        scene.stats.active = scene.instances.size() + scene.cityHouses.size();
        return {};
    }
    scene.stats.statics -= std::min<uint64_t>(scene.stats.statics, scene.cityHouses.size());
    scene.cityHouses.clear();
    scene.stats.active = scene.instances.size();
    auto id = [](const auto &proposal) { return proposal.child.formId; };
    if (candidates.size() > world::maxCityHouses || manifest.meshes.size() != scene.meshes.size() ||
        manifest.geometryRoot.empty() || !normal || normal->kind != AtlasKind::Normal ||
        diffuse.kind != AtlasKind::Diffuse || !std::ranges::is_sorted(candidates, {}, id) ||
        std::ranges::adjacent_find(candidates, {}, id) != candidates.end())
        return "Standalone houses skipped: incomplete cook or ambiguous candidate set\n";

    std::vector<world::CityHouse> accepted;
    std::string report;
    for (auto house : candidates)
    {
        const auto &r = house.child;
        const auto reason = evaluate(scene, manifest, diffuse, *normal, house);
        if (!reason.empty())
        {
            report += std::format("{:08X} standalone house skipped ({})\n", r.formId, reason);
            continue;
        }
        accepted.push_back(house);
        report += std::format("{:08X} standalone house {} (existing mesh use {:08X})\n",
                              r.formId, scene.meshes[r.meshIndex].path, house.exemplar);
    }
    scene.cityHouses = std::move(accepted);
    scene.stats.statics += scene.cityHouses.size();
    scene.stats.active = scene.instances.size() + scene.cityHouses.size();
    return std::format("Standalone houses: {} of {} accepted\n", scene.cityHouses.size(), candidates.size()) + report;
}
} // namespace snan::pipeline
