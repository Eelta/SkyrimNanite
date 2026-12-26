#include "WorldCacheFormat.h"
#include "BsaReader.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <fstream>
#include <limits>
#include <random>
#include <stdexcept>
#include <unordered_set>
#include <xxhash.h>

namespace snan::world {
namespace {
constexpr uint32_t magic = 0x444c5753u, version = 5;
static_assert(sizeof(SnowLodMaterial) == 12 && std::is_trivially_copyable_v<SnowLodMaterial>);
static_assert(sizeof(SnowLayerMaterial) == 16 && std::is_trivially_copyable_v<SnowLayerMaterial>);
static_assert(sizeof(SnowProjection) == 12 && std::is_trivially_copyable_v<SnowProjection>);
static_assert(std::endian::native == std::endian::little);
static_assert(sizeof(SwldInstanceRecord) == 84 && std::is_trivially_copyable_v<SwldInstanceRecord> &&
              offsetof(SwldInstanceRecord, distantLodData) == 72);
static_assert(sizeof(CityHouse) == 96 && std::is_trivially_copyable_v<CityHouse> &&
              offsetof(CityHouse, exemplar) == 84 && offsetof(CityHouse, sourceHash) == 88);
uint64_t houseHash(const ScannedWorldspace& w) {
    return XXH64(w.cityHouses.data(), w.cityHouses.size() * sizeof(CityHouse), w.loadOrderHash);
}
constexpr uint64_t headerBytes = 28;
[[noreturn]] void invalid() { throw std::runtime_error("Invalid SWLD cache"); }

void validate(const ScannedWorldspace& w) {
    if (w.meshes.size() > UINT32_MAX || w.instances.size() > UINT32_MAX) invalid();
    if (w.snow.size() > UINT32_MAX || !w.snowLod.valid()) invalid();
    if (!w.snowMaterials.empty() && (w.snowMaterials.size() != w.snow.size() ||
        !std::ranges::all_of(w.snowMaterials, &SnowLayerMaterial::valid))) invalid();
    uint32_t previous = 0;
    for (const auto& snow : w.snow) {
        if (snow.baseFormId <= previous || !(snow.maxAngle > 0 && snow.maxAngle <= 180) ||
            !(snow.strength > 0 && snow.strength <= 1)) invalid();
        previous = snow.baseFormId;
    }
    std::unordered_set<std::string_view> paths;
    for (const auto& mesh : w.meshes) {
        if (mesh.type > FormType::Container || mesh.path.size() > UINT32_MAX ||
            !mesh.path.starts_with("meshes\\") || !mesh.path.ends_with(".nif") ||
            NormalizeVirtualPath(mesh.path) != mesh.path || !paths.insert(mesh.path).second) invalid();
    }
    std::unordered_set<uint32_t> ids;
    ids.reserve(w.instances.size());
    auto finite = [](float f) { return std::isfinite(f); };
    for (const auto& r : w.instances) {
        if (!r.formId || !r.baseFormId || !r.worldspaceFormId ||
            (w.worldspaceFormId && w.worldspaceFormId != r.worldspaceFormId) ||
            !ids.insert(r.formId).second || r.meshIndex >= w.meshes.size() || r.hasXlod > 1 ||
            r.type > FormType::Container || r.enableParentFlags > 255 || (r.flags & (0x20 | 0x800)) ||
            !finite(r.scale) || !std::ranges::all_of(r.pos, finite) || !std::ranges::all_of(r.rot, finite) ||
            !std::ranges::all_of(r.distantLodData, finite)) invalid();
    }
    if (w.cityHouses.size() > maxCityHouses) throw std::runtime_error("Too many SWLD city houses");
    previous = 0;
    for (const auto& h : w.cityHouses) {
        if (h.child.formId <= previous || !IsValidCityHouse(w, h))
            throw std::runtime_error("Invalid SWLD city house ordering or ownership");
        for (const auto& prior : w.cityHouses) {
            if (prior.child.formId >= h.child.formId) break;
            if (prior.child.meshIndex == h.child.meshIndex && prior.sourceHash != h.sourceHash)
                throw std::runtime_error("Inconsistent SWLD city house source identity");
            if (std::abs(h.child.pos[0] - prior.child.pos[0]) <= 128.f &&
                std::abs(h.child.pos[1] - prior.child.pos[1]) <= 128.f &&
                std::abs(h.child.pos[2] - prior.child.pos[2]) <= 128.f)
                throw std::runtime_error("Overlapping SWLD city house sites");
        }
        previous = h.child.formId;
    }
}
template<typename T> void write(std::ofstream& f, const T& v) {
    f.write(reinterpret_cast<const char*>(&v), sizeof(T));
}
template<typename T> T read(std::ifstream& f) {
    T v;
    if (!f.read(reinterpret_cast<char*>(&v), sizeof(T))) invalid();
    return v;
}
}
bool IsValidCityHouse(const ScannedWorldspace& w, const CityHouse& h) {
    const auto& r = h.child;
    const uint32_t sky = w.worldspaceFormId & 0xff000000u;
    const auto owned = [sky](uint32_t id) { return (id & 0xff000000u) == sky && (id & 0xffffffu); };
    if (!h.exemplar || sky >= 0xfe000000u || w.worldspaceFormId != (sky | 0x3cu) || !h.sourceHash ||
        r.worldspaceFormId != (sky | 0x1a26fu) || !owned(r.formId) || !owned(r.baseFormId) ||
        r.formId == r.baseFormId || r.type != FormType::Static || r.meshIndex >= w.meshes.size() ||
        (r.flags & ~0x40000u) || r.enableParentFormId || r.enableParentFlags || r.hasXlod ||
        r.distantLodData != std::array<float, 3>{} || r.rot[0] != 0 || r.rot[1] != 0 ||
        !std::isfinite(r.rot[2]) || !std::isfinite(r.pos[2]) || r.scale != 1.f ||
        std::floor(double(r.pos[0]) / 4096.) != r.cellX || std::floor(double(r.pos[1]) / 4096.) != r.cellY)
        return false;
    const auto& asset = w.meshes[r.meshIndex];
    if (asset.type != FormType::Static || !IsCityHousePath(asset.path)) return false;
    const auto stem = asset.path.substr(0, asset.path.size() - 4);
    const auto lod = stem + "lod.nif", alt = stem + "_lod.nif";
    if (std::ranges::any_of(w.meshes, [&](const auto& m) { return m.path == lod || m.path == alt; })) return false;
    bool found = false;
    for (const auto& p : w.instances) {
        if (p.formId == r.formId) return false;
        if (p.meshIndex == r.meshIndex && std::abs(p.pos[0] - r.pos[0]) <= 128.f &&
            std::abs(p.pos[1] - r.pos[1]) <= 128.f && std::abs(p.pos[2] - r.pos[2]) <= 128.f) return false;
        if (p.formId == h.exemplar && !p.enableParentFormId && !p.enableParentFlags &&
            !(p.flags & (0x20u | 0x800u)) && p.worldspaceFormId == w.worldspaceFormId &&
            p.type == FormType::Static && p.baseFormId == r.baseFormId && p.meshIndex == r.meshIndex)
            found = true;
    }
    return found;
}

void SaveSwldFile(const std::filesystem::path& path, const ScannedWorldspace& world) {
    validate(world);
    auto temp = path;
    temp += ".tmp." + std::to_string(std::random_device{}());
    std::ofstream f(temp, std::ios::binary | std::ios::noreplace);
    if (!f) throw std::runtime_error("Cannot create cache beside " + path.string());
    try {
        f.exceptions(std::ios::badbit | std::ios::failbit);
        write(f, magic);
        const bool customSnow = !world.snow.empty() && world.snowLod != SnowLodMaterial{};
        const uint32_t format = !world.snowMaterials.empty() ? 5u : !world.cityHouses.empty() ? 4u :
                                world.snow.empty() ? 1u : customSnow ? 3u : 2u;
        write(f, format);
        write(f, world.loadOrderHash);
        write(f, world.worldspaceFormId);
        write(f, static_cast<uint32_t>(world.meshes.size()));
        write(f, static_cast<uint32_t>(world.instances.size()));
        for (const auto& mesh : world.meshes) {
            write(f, mesh.type);
            write(f, static_cast<uint32_t>(mesh.path.size()));
            f.write(mesh.path.data(), mesh.path.size());
        }
        if (!world.instances.empty()) f.write(reinterpret_cast<const char*>(world.instances.data()),
            world.instances.size() * sizeof(SwldInstanceRecord));
        if (format >= 2) {
            write(f, static_cast<uint32_t>(world.snow.size()));
            if (!world.snow.empty())
                f.write(reinterpret_cast<const char*>(world.snow.data()), world.snow.size() * sizeof(SnowProjection));
            if (format >= 3) write(f, world.snowLod);
            if (format >= 5) f.write(reinterpret_cast<const char*>(world.snowMaterials.data()),
                                     static_cast<std::streamsize>(world.snowMaterials.size() * sizeof(SnowLayerMaterial)));
        }
        if (format >= 4 && !world.cityHouses.empty()) {
            write(f, static_cast<uint32_t>(world.cityHouses.size()));
            write(f, houseHash(world));
            f.write(reinterpret_cast<const char*>(world.cityHouses.data()),
                    static_cast<std::streamsize>(world.cityHouses.size() * sizeof(CityHouse)));
        }
        f.close();
        std::filesystem::rename(temp, path);
    } catch (...) {
        f.exceptions(std::ios::goodbit);
        f.close();
        std::error_code ec;
        std::filesystem::remove(temp, ec);
        throw;
    }
}
ScannedWorldspace LoadSwldFile(const std::filesystem::path& path) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    const auto length = f.tellg();
    if (length < static_cast<std::streamoff>(headerBytes)) invalid();
    f.seekg(0);
    if (read<uint32_t>(f) != magic) invalid();
    const auto fileVersion = read<uint32_t>(f);
    if (fileVersion < 1 || fileVersion > version) invalid();
    ScannedWorldspace w;
    w.loadOrderHash = read<uint64_t>(f);
    w.worldspaceFormId = read<uint32_t>(f);
    const auto meshes = read<uint32_t>(f), instances = read<uint32_t>(f);
    uint64_t remaining = static_cast<uint64_t>(length) - headerBytes;
    const uint64_t instanceBytes = uint64_t(instances) * sizeof(SwldInstanceRecord);
    if (instanceBytes + uint64_t(meshes) * 8 > remaining) invalid();
    remaining -= instanceBytes;
    w.meshes.reserve(meshes);
    for (uint32_t i = 0; i < meshes; ++i) {
        if (remaining < 8) invalid();
        const auto type = read<FormType>(f);
        auto size = read<uint32_t>(f);
        remaining -= 8;
        if (size > remaining) invalid();
        std::string name(size, '\0');
        if (!f.read(name.data(), size)) invalid();
        w.meshes.push_back({std::move(name), type});
        remaining -= size;
    }
    if (fileVersion == 1 ? remaining != 0 : remaining < sizeof(uint32_t)) invalid();
    w.instances.resize(instances);
    if (instances && !f.read(reinterpret_cast<char*>(w.instances.data()), instanceBytes)) invalid();
    if (fileVersion >= 2) {
        const auto count = read<uint32_t>(f);
        const uint64_t extra = (fileVersion >= 3 ? sizeof(SnowLodMaterial) : 0) +
                               (fileVersion >= 5 ? uint64_t(count) * sizeof(SnowLayerMaterial) : 0);
        const auto bytes = sizeof(uint32_t) + uint64_t(count) * sizeof(SnowProjection) + extra;
        if (remaining < bytes || (fileVersion < 4 && remaining != bytes)) invalid();
        remaining -= bytes;
        w.snow.resize(count);
        if (count && !f.read(reinterpret_cast<char*>(w.snow.data()), count * sizeof(SnowProjection))) invalid();
        if (fileVersion >= 3) w.snowLod = read<SnowLodMaterial>(f);
        if (fileVersion >= 5) {
            if (!count) invalid();
            w.snowMaterials.resize(count);
            if (!f.read(reinterpret_cast<char*>(w.snowMaterials.data()), count * sizeof(SnowLayerMaterial))) invalid();
        }
    }
    if (fileVersion == 4 || (fileVersion >= 5 && remaining)) {
        if (remaining < 12) throw std::runtime_error("Missing SWLD city house extension");
        const auto n = read<uint32_t>(f);
        if (!n || n > maxCityHouses || remaining != 12 + uint64_t(n) * sizeof(CityHouse))
            throw std::runtime_error("Invalid SWLD city house count or length");
        const auto digest = read<uint64_t>(f);
        w.cityHouses.resize(n);
        if (!f.read(reinterpret_cast<char*>(w.cityHouses.data()), std::streamsize(n * sizeof(CityHouse))) ||
            houseHash(w) != digest) throw std::runtime_error("Invalid SWLD city house data or checksum");
    }
    validate(w);
    w.stats.active = instances + w.cityHouses.size();
    w.stats.statics = w.cityHouses.size();
    w.stats.uniqueNifs = meshes;
    for (const auto& r : w.instances) {
        w.stats.trees += r.type == FormType::Tree;
        w.stats.statics += r.type == FormType::Static;
    }
    return w;
}
}

