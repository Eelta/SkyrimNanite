#pragma once

#include "core/NifLoader.h"
#include "pipeline/WorldCooker.h"
#include <algorithm>
#include <cmath>
#include <optional>
#include <string_view>
#include <vector>

namespace snan::pipeline
{
struct MountainCasterStats
{
    uint32_t meshes{}, placements{}, grounded{}, raisedSamples{};
    uint64_t triangles{}, gridTests{};
};

namespace mountain
{
inline bool PeakPath(std::string_view path)
{
    constexpr std::string_view root = "meshes\\landscape\\mountains\\mountainpeak";
    if (!path.starts_with(root) || !path.ends_with(".nif") || path.size() != root.size() + 6) return false;
    const auto d = path.substr(root.size(), 2);
    return d[0] >= '0' && d[0] <= '9' && d[1] >= '0' && d[1] <= '9';
}

inline bool Eligible(const SwldWorldData &scene, const world::WorldInstance &r)
{
    if (!r.formId || !r.baseFormId || r.type != world::FormType::Static ||
        r.worldspaceFormId != scene.worldspaceFormId || r.meshIndex >= scene.meshes.size() ||
        (r.flags & ~0x40000u) != 0x8000u || r.enableParentFormId || r.enableParentFlags || r.hasXlod ||
        !(r.scale > 0) || !std::isfinite(r.scale) || !std::ranges::binary_search(scene.terrainStatics, r.formId))
        return false;
    for (int i = 0; i < 3; ++i)
        if (!std::isfinite(r.pos[i]) || !std::isfinite(r.rot[i])) return false;
    if (std::floor(r.pos[0] / 4096.) != r.cellX || std::floor(r.pos[1] / 4096.) != r.cellY) return false;
    const auto base = std::ranges::lower_bound(scene.bases, r.baseFormId, {}, &world::BaseModel::formId);
    return base != scene.bases.end() && base->formId == r.baseFormId && base->type == world::FormType::Static &&
           !base->customAppearance && (base->recordFlags & 0x8000u) &&
           base->path == scene.meshes[r.meshIndex].path;
}

inline bool Opaque(const RawSubmeshInput &s)
{
    constexpr auto reject = kMaterialFlagAlphaTest | kMaterialFlagAlphaBlend | kMaterialFlagFoliage;
    return !(s.material.flags & reject) && !s.material.diffusePath.empty() && s.material.baseColor[3] == 1.f &&
           !s.vertices.empty() && !s.indices.empty() && s.indices.size() % 3 == 0 &&
           std::ranges::all_of(s.vertices, [](const RawVertex &v) { return (v.color >> 24) == 255; }) &&
           std::ranges::all_of(s.indices, [&](uint32_t i) { return i < s.vertices.size(); });
}

// Re-read only the approved family. The normal SNAN can omit unsupported
// shapes or controllers. A cache hit alone cannot certify a rigid silhouette.
inline bool LoadPeak(const world::VirtualFileSystem &vfs, const world::WorldMesh &model, const CookedMesh &mesh,
                     std::vector<RawSubmeshInput> &shapes)
{
    if (model.type != world::FormType::Static || !PeakPath(model.path) ||
        (mesh.status != CookStatus::Cooked && mesh.status != CookStatus::CacheHit) ||
        !mesh.sourceHash || mesh.submeshCount != 1 || !mesh.clusterCount || !mesh.diskBytes)
        return false;
    std::vector<uint8_t> bytes;
    uint64_t hash{};
    return vfs.ReadFile(model.path, bytes) && bytes.size() <= (64ull << 20) &&
           LoadNifFromMemory(bytes, model.path, {.requireRigidShell = true}, shapes, hash) &&
           hash == mesh.sourceHash && shapes.size() == 1 && Opaque(shapes[0]) &&
           shapes[0].indices.size() / 3 == mesh.totalTris;
}

struct Point
{
    double x, y, z; // X,Y in STHF lattice coordinates. Z in continuous STHF codes.
};

// Matches MakeSkyrimRefTransform, without introducing a viewer dependency.
// All transforms and barycentrics are double precision until the final floor.
struct Projection
{
    double sx, cx, sy, cy, sz, cz, scale, tx, ty, tz;
    Projection(const world::WorldInstance &r, const world::TerrainHeightfield &land) :
        sx(std::sin(double(r.rot[0]))), cx(std::cos(double(r.rot[0]))),
        sy(std::sin(double(r.rot[1]))), cy(std::cos(double(r.rot[1]))),
        sz(std::sin(double(r.rot[2]))), cz(std::cos(double(r.rot[2]))), scale(r.scale),
        tx(double(r.pos[0]) - land.originX), ty(double(r.pos[1]) - land.originY), tz(r.pos[2]) {}

    Point operator()(const RawVertex &v) const
    {
        const auto &[x, y, z] = v.position;
        const double x1 = cz * x + sz * y, y1 = cz * y - sz * x;
        const double x2 = cy * x1 - sy * z, z2 = sy * x1 + cy * z;
        return {(tx + scale * x2) / world::TerrainSpacing,
                (ty + scale * (cx * y1 + sx * z2)) / world::TerrainSpacing,
                32768. + .5 * (tz + scale * (cx * z2 - sx * y1))};
    }
};

// Each projected component must physically reach the original LAND. A
// floating island cannot attach to another placement's accumulated heights.
inline bool Raster(const RawSubmeshInput &mesh, const world::WorldInstance &r,
                   const world::TerrainHeightfield &land, world::TerrainHeightfield &out, MountainCasterStats &stats)
{
    const Projection project(r, land);
    std::vector<Point> points;
    points.reserve(mesh.vertices.size());
    double minX = land.width, minY = land.height, maxX = -1, maxY = -1;
    for (const auto &v : mesh.vertices)
    {
        const auto p = project(v);
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !(p.z >= 1 && p.z < 65536.)) return false;
        minX = std::min(minX, p.x);
        minY = std::min(minY, p.y);
        maxX = std::max(maxX, p.x);
        maxY = std::max(maxY, p.y);
        points.push_back(p);
    }
    // Reject outliers before any integer conversion or raster allocation.
    // Limit the temporary patch to 16 x 16 exterior cells per placement.
    if (maxX < 0 || maxY < 0 || minX > land.width - 1 || minY > land.height - 1 ||
        maxX - minX > 256 || maxY - minY > 256)
        return false;
    const int left = std::max(0, int(std::ceil(minX))), top = std::max(0, int(std::ceil(minY)));
    const int right = std::min(int(land.width) - 1, int(std::floor(maxX)));
    const int bottom = std::min(int(land.height) - 1, int(std::floor(maxY)));
    if (left >= right || top >= bottom) return false;
    const int w = right - left + 1, h = bottom - top + 1;
    struct Cell { uint16_t high{}; bool grounded{}; };
    std::vector<Cell> patch(static_cast<size_t>(w * h));
    std::vector<int> frontier;
    const auto &ids = mesh.indices;
    stats.triangles += ids.size() / 3;
    const auto firstTest = stats.gridTests;
    for (size_t k = 0; k < ids.size(); k += 3)
    {
        const Point a = points[ids[k]], b = points[ids[k + 1]], c = points[ids[k + 2]];
        const int x0 = std::max(left, int(std::ceil(std::min({a.x, b.x, c.x}))));
        const int x1 = std::min(right, int(std::floor(std::max({a.x, b.x, c.x}))));
        const int y0 = std::max(top, int(std::ceil(std::min({a.y, b.y, c.y}))));
        const int y1 = std::min(bottom, int(std::floor(std::max({a.y, b.y, c.y}))));
        if (x0 > x1 || y0 > y1) continue;
        const double ux = b.x - a.x, uy = b.y - a.y, vx = c.x - a.x, vy = c.y - a.y;
        const double det = ux * vy - uy * vx;
        if (std::abs(det) <= 1e-14) continue;
        stats.gridTests += uint64_t(x1 - x0 + 1) * (y1 - y0 + 1);
        if (stats.gridTests - firstTest > (1u << 22)) return false;
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x)
            {
                const double u = ((x - a.x) * vy - (y - a.y) * vx) / det;
                const double v = ((y - a.y) * ux - (x - a.x) * uy) / det;
                if (u < 0 || v < 0 || u + v > 1) continue;
                const auto ground = land.samples[size_t(y) * land.width + x];
                if (!ground) continue; // Never fill absent terrain.
                const double z = a.z + u * (b.z - a.z) + v * (c.z - a.z);
                if (!(z >= 1 && z < 65536.)) return false;
                const int i = (y - top) * w + x - left;
                auto &cell = patch[i];
                cell.high = std::max(cell.high, uint16_t(z)); // Positive, truncate toward the ground.
                if (z <= ground && !cell.grounded)
                {
                    cell.grounded = true;
                    frontier.push_back(i);
                }
            }
    }
    // Four-connected coverage from this one placement. Never dilate the
    // silhouette or raise a cell where no source triangle covered the sample.
    auto visit = [&](int i) {
        auto &cell = patch[i];
        if (!cell.high || cell.grounded) return;
        cell.grounded = true;
        frontier.push_back(i);
    };
    bool grounded = false;
    for (size_t k = 0; k < frontier.size(); ++k)
    {
        const int i = frontier[k], x = i % w, y = i / w;
        if (x) visit(i - 1);
        if (x + 1 < w) visit(i + 1);
        if (y) visit(i - w);
        if (y + 1 < h) visit(i + w);
        const size_t j = size_t(y + top) * land.width + left + x;
        const auto height = patch[i].high;
        if (height <= land.samples[j]) continue;
        grounded = true;
        if (out.samples[j] == land.samples[j]) ++stats.raisedSamples;
        out.samples[j] = std::max(out.samples[j], height);
    }
    return grounded;
}
} // namespace mountain

// Sweep the returned caster field only. LAND remains the sole source of
// receiver/grass heights. An absent result means use unmodified LAND.
inline std::optional<world::TerrainHeightfield> BuildMountainCasters(const SwldWorldData &scene,
    const world::VirtualFileSystem &vfs, const WorldCookManifest &manifest, const world::TerrainHeightfield &land,
    MountainCasterStats &stats)
{
    stats = {};
    if (!scene.worldspaceFormId || scene.terrainStatics.empty() || scene.bases.empty() ||
        scene.meshes.size() != manifest.meshes.size() || !std::ranges::is_sorted(scene.terrainStatics) ||
        !std::ranges::is_sorted(scene.bases, {}, &world::BaseModel::formId) ||
        land.originX % world::TerrainSpacing || land.originY % world::TerrainSpacing ||
        land.width < 2 || land.height < 2 || land.width > world::TerrainMaxDimension ||
        land.height > world::TerrainMaxDimension || land.samples.size() != size_t(land.width) * land.height)
        return std::nullopt;
    std::optional<world::TerrainHeightfield> result;
    for (size_t j = 0; j < scene.meshes.size(); ++j)
    {
        const auto &model = scene.meshes[j];
        if (!mountain::PeakPath(model.path) || scene.alternateMeshes.contains(uint32_t(j))) continue;
        std::vector<RawSubmeshInput> shapes;
        if (!mountain::LoadPeak(vfs, model, manifest.meshes[j], shapes)) continue;
        ++stats.meshes;
        for (const auto &r : scene.instances)
        {
            if (r.meshIndex != j || !mountain::Eligible(scene, r)) continue;
            ++stats.placements;
            if (!result) result.emplace(land);
            if (mountain::Raster(shapes[0], r, land, *result, stats)) ++stats.grounded;
        }
    }
    if (!stats.raisedSamples) return std::nullopt;
    return result;
}
} // namespace snan::pipeline
