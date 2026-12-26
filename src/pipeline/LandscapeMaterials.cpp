#include "pipeline/LandscapeMaterials.h"
#include "core/NifLoader.h"
#include "pipeline/BinaryFile.h"
#include "pipeline/DistantTextureAtlas.h"
#include "core/Parallel.h"
#include <algorithm>
#include <set>
#include <unordered_set>
#include <xxhash.h>

namespace snan::pipeline
{
namespace
{
constexpr uint32_t magic = 0x4c544d53; // SMTL
constexpr size_t maxBindings = 65536;

bool validTexture(std::span<const char> field)
{
    const auto end = std::ranges::find(field, '\0');
    if (end == field.end() || !std::all_of(end, field.end(), [](char c) { return !c; })) return false;
    const std::string_view path(field.data(), size_t(end - field.begin()));
    return path.starts_with("textures\\") && path.ends_with(".dds") && !path.ends_with("_msn.dds") &&
           !path.contains("..") && !path.contains("\\.") && !path.contains("\\\\") &&
           path.find_first_of("/:*?|\"<>") == path.npos &&
           std::ranges::all_of(path, [](char c) { return c >= 32 && c <= 126 && !(c >= 'A' && c <= 'Z'); });
}

bool matchesMesh(const LandscapeBinding &b, const SwldWorldData &world, const WorldCookManifest &manifest)
{
    if (b.meshIndex >= world.meshes.size() || b.meshIndex >= manifest.meshes.size() ||
        !world::IsLandscapeMesh(world.meshes[b.meshIndex].path)) return false;
    const auto &m = manifest.meshes[b.meshIndex];
    return (m.status == CookStatus::Cooked || m.status == CookStatus::CacheHit) &&
           m.clusterCount && m.diskBytes && !m.snanRelPath.empty() && b.sourceHash && m.sourceHash == b.sourceHash &&
           b.materialCount <= 256 && b.slot < b.materialCount && b.materialCount == m.submeshCount;
}

size_t validate(const LandscapeBindings &bindings, const SwldWorldData &world, const WorldCookManifest &manifest)
{
    if (bindings.size() > maxBindings) throw std::runtime_error("Too many landscape bindings");
    if (bindings.empty()) return 0;
    std::unordered_map<uint32_t, uint32_t> meshes;
    const LandscapeBinding *previous = nullptr;
    size_t materials = 0;
    for (const auto &b : bindings)
    {
        if (!b.baseFormId || !matchesMesh(b, world, manifest) || !validTexture(b.diffuse) || !validTexture(b.normal) ||
            (previous && (b.baseFormId < previous->baseFormId ||
                          (b.baseFormId == previous->baseFormId &&
                           (b.slot <= previous->slot || b.meshIndex != previous->meshIndex)))))
            throw std::runtime_error("Invalid or mismatched landscape material");
        if (meshes.emplace(b.baseFormId, b.meshIndex).second) materials += b.materialCount;
        previous = &b;
    }
    if (materials > 262144) throw std::runtime_error("Excessive landscape material expansion");
    size_t changed = 0;
    std::unordered_set<uint32_t> seen;
    for (const auto &r : world.instances)
    {
        const auto it = meshes.find(r.baseFormId);
        if (it == meshes.end()) continue;
        if (r.type != world::FormType::Static || r.meshIndex != it->second)
            throw std::runtime_error("Landscape material disagrees with placement");
        ++changed;
        seen.insert(r.baseFormId);
    }
    if (seen.size() != meshes.size()) throw std::runtime_error("Unreferenced landscape base");
    return changed;
}

uint64_t digest(const LandscapeBindings &bindings, uint64_t order, uint32_t snowColor)
{
    if (snowColor) order = XXH64(&snowColor, sizeof(snowColor), order);
    if (bindings.empty()) return XXH64("", 0, order);
    return XXH64(bindings.data(), bindings.size() * sizeof(LandscapeBinding), order);
}
} // namespace

LandscapeBindings PrepareLandscapeTextures(const SwldWorldData &world, const world::VirtualFileSystem &vfs,
                                           LandscapeReport *report)
{
    LandscapeReport local;
    auto &outcome = report ? *report : local;
    std::vector<uint8_t> landscape;
    landscape.reserve(world.meshes.size());
    for (const auto &mesh : world.meshes) landscape.push_back(world::IsLandscapeMesh(mesh.path));
    std::unordered_map<uint32_t, uint32_t> examples;
    for (const auto &r : world.instances)
        if (r.type == world::FormType::Static && r.meshIndex < landscape.size() && landscape[r.meshIndex])
            examples.try_emplace(r.baseFormId, r.meshIndex);

    std::unordered_set<uint32_t> snowBases;
    for (const auto &projection : world.snow)
        snowBases.insert(projection.baseFormId);
    struct Job
    {
        const world::BaseModel *base{};
        uint32_t mesh{};
        LandscapeBindings bindings;
        std::vector<std::string> tested;
        std::string rejected;
    };
    std::vector<Job> jobs;
    for (const auto &base : world.bases)
    {
        if (base.alternateTextures.empty() || base.type != world::FormType::Static ||
            (base.directionalMaterial && !snowBases.contains(base.formId)))
            continue;
        const auto it = examples.find(base.formId);
        if (it != examples.end() && world.meshes[it->second].path == base.path) jobs.push_back({&base, it->second});
    }
    const auto bind = [&](Job &job, uint64_t hash, const LandscapeVariant &variant) {
        const auto &base = *job.base;
        const auto &shapes = variant.shapes;
        if (!variant.error.empty())
        {
            const auto colon = variant.error.rfind(": ");
            job.rejected = colon == variant.error.npos ? variant.error : variant.error.substr(colon + 2);
            return;
        }
        for (const auto &swap : base.alternateTextures)
        {
            const auto target = std::ranges::find(shapes, swap.shape, &RawSubmeshInput::name);
            if (target == shapes.end()) continue; // NifLoader verified a hidden or blend-only shape.
            LandscapeBinding b{base.formId, job.mesh, hash, uint32_t(target - shapes.begin()), uint32_t(shapes.size())};
            if (target->material.diffusePath != swap.diffuse || target->material.normalPath != swap.normal ||
                swap.diffuse.size() >= sizeof(b.diffuse) || swap.normal.size() >= sizeof(b.normal) ||
                !vfs.Exists(swap.diffuse) || !vfs.Exists(swap.normal) ||
                (!swap.mask.empty() && (!vfs.Exists(swap.mask) || !vfs.Exists(swap.environment))))
            {
                job.bindings.clear();
                job.tested.clear();
                job.rejected = "missing texture";
                break;
            }
            std::ranges::copy(swap.diffuse, b.diffuse);
            std::ranges::copy(swap.normal, b.normal);
            job.bindings.push_back(b);
            if (target->material.flags & kMaterialFlagAlphaTest) job.tested.push_back(swap.diffuse);
        }
    };
    // Several base forms can refer to the same cliff with different texture sets.
    // Keep results in job order while reading and parsing each source only once.
    std::vector<std::vector<size_t>> groups;
    std::unordered_map<uint32_t, size_t> groupFor;
    for (size_t i = 0; i < jobs.size(); ++i)
    {
        const auto [it, added] = groupFor.try_emplace(jobs[i].mesh, groups.size());
        if (added) groups.emplace_back();
        groups[it->second].push_back(i);
    }
    ParallelFor(groups.size(), std::thread::hardware_concurrency(), [&](size_t i) {
        const auto &group = groups[i];
        std::vector<uint8_t> bytes;
        if (!vfs.ReadFile(jobs[group.front()].base->path, bytes))
        {
            for (auto j : group) jobs[j].rejected = "missing mesh";
            return;
        }
        std::vector<LandscapeVariant> variants;
        variants.reserve(group.size());
        for (auto j : group) variants.push_back({jobs[j].base->alternateTextures});
        const auto hash = InspectLandscapeVariants(bytes, variants);
        for (size_t j = 0; j < group.size(); ++j) bind(jobs[group[j]], hash, variants[j]);
    });
    LandscapeBindings result;
    for (const auto &job : jobs)
    {
        if (!job.rejected.empty()) ++outcome.rejected[job.rejected];
        result.append_range(job.bindings);
        outcome.cutouts.insert(job.tested.begin(), job.tested.end());
        if (result.size() > maxBindings) throw std::runtime_error("Too many landscape bindings");
    }
    // NifLoader already verified unique slots in increasing order within each base.
    std::ranges::stable_sort(result, {}, &LandscapeBinding::baseFormId);
    return result;
}

void AppendLandscapePaths(std::vector<std::string> &ordered, const LandscapeBindings &bindings, bool diffuse)
{
    // Substitutions never displace original slices or change their cutout mip fits.
    if (bindings.empty()) return;
    std::set<std::string> extra;
    for (const auto &b : bindings)
    {
        const std::span<const char> field = diffuse ? std::span(b.diffuse) : std::span(b.normal);
        if (!validTexture(field)) throw std::runtime_error("Invalid landscape texture path");
        extra.emplace(field.data());
    }
    for (const auto &path : ordered) extra.erase(path);
    ordered.insert(ordered.end(), extra.begin(), extra.end());
}

std::vector<std::string> OpaqueLandscapeUses(const LandscapeBindings &bindings, const SwldWorldData &world,
                                              const WorldCookManifest &manifest,
                                              const std::set<std::string> &cutouts)
{
    if (bindings.empty()) return {};
    std::unordered_set<std::string> candidates;
    for (const auto &b : bindings)
        if (b.baseFormId && matchesMesh(b, world, manifest) && validTexture(b.diffuse) && validTexture(b.normal) &&
            std::string_view(b.diffuse).starts_with("textures\\landscape\\") && !cutouts.contains(b.diffuse))
            candidates.emplace(b.diffuse);
    // Partial or unverified metadata cannot prove a shared path is safe. A new
    // path with no original consumer also stays on the default recipe.
    for (const auto &mesh : manifest.meshes)
        for (const auto &path : mesh.diffusePaths)
            if (candidates.contains(path) &&
                ((mesh.status != CookStatus::Cooked && mesh.status != CookStatus::CacheHit) ||
                 std::ranges::find(mesh.opaqueUses, path) == mesh.opaqueUses.end()))
                candidates.erase(path);
    std::vector<std::string> uses;
    for (const auto &mesh : manifest.meshes)
        for (const auto &path : mesh.opaqueUses)
            if (candidates.contains(path)) uses.push_back(path);
    return uses;
}

size_t ResolveLandscapeTextures(LandscapeBindings &bindings, const SwldWorldData &world,
                                const WorldCookManifest &manifest, const SnanTextureAtlas &diffuse,
                                const SnanTextureAtlas &normal)
{
    std::unordered_set<uint32_t> failed;
    for (const auto &b : bindings)
        if (!matchesMesh(b, world, manifest) || diffuse.kind != AtlasKind::Diffuse || normal.kind != AtlasKind::Normal ||
            !validTexture(b.diffuse) || !validTexture(b.normal) || !diffuse.FindSlice(b.diffuse) || !normal.FindSlice(b.normal))
            failed.insert(b.baseFormId);
    std::erase_if(bindings, [&](const auto &b) { return failed.contains(b.baseFormId); });
    return validate(bindings, world, manifest);
}

void SaveLandscapeTextures(const std::filesystem::path &file, const LandscapeBindings &bindings,
                           const SwldWorldData &world, const WorldCookManifest &manifest, uint32_t snowColor)
{
    validate(bindings, world, manifest);
    if (snowColor && ((snowColor >> 24) != 255 || world.snow.empty()))
        throw std::runtime_error("Invalid projected snow material");
    io::Writer w(file);
    w.number(magic);
    w.number(snowColor ? 2u : 1u);
    w.number(world.loadOrderHash);
    w.number(world.worldspaceFormId);
    w.number(uint32_t(bindings.size()));
    w.number(digest(bindings, world.loadOrderHash, snowColor));
    if (snowColor) w.number(snowColor);
    if (!bindings.empty()) w.bytes(bindings.data(), sizeof(LandscapeBinding) * bindings.size());
    w.finish();
}

LandscapeBindings LoadLandscapeTextures(const std::filesystem::path &file, const SwldWorldData &world,
                                         const WorldCookManifest &manifest, uint32_t *snowColor)
{
    io::Reader r(file);
    if (r.number<uint32_t>() != magic) throw std::runtime_error("Invalid landscape table");
    const auto version = r.number<uint32_t>();
    if (version != 1 && version != 2) throw std::runtime_error("Unsupported landscape table version");
    if (r.number<uint64_t>() != world.loadOrderHash || r.number<uint32_t>() != world.worldspaceFormId)
        throw std::runtime_error("Landscape materials do not match SWLD identity");
    const auto count = r.number<uint32_t>();
    const auto expected = r.number<uint64_t>();
    const auto color = version == 2 ? r.number<uint32_t>() : 0u;
    if (version == 2 && ((color >> 24) != 255 || world.snow.empty()))
        throw std::runtime_error("Invalid projected snow material");
    if (count > maxBindings || r.remaining != sizeof(LandscapeBinding) * count)
        throw std::runtime_error("Invalid landscape table size");
    LandscapeBindings bindings(count);
    if (count) r.bytes(bindings.data(), size_t(r.remaining));
    r.finish();
    if (expected != digest(bindings, world.loadOrderHash, color))
        throw std::runtime_error("Landscape material checksum mismatch");
    validate(bindings, world, manifest);
    if (snowColor) *snowColor = color;
    return bindings;
}
} // namespace snan::pipeline
