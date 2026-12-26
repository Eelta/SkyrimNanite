#include "TerrainShadow.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <fstream>
#include <random>
#include <stdexcept>
#include <xxhash.h>

namespace snan::world {
namespace {
// The file contains this fixed little-endian prefix, a uint64 checksum, then width*height codes.
struct Header {
    uint32_t magic, version;
    uint64_t loadOrderHash;
    uint32_t world, spacing;
    int32_t x, y;
    uint32_t width, height;
};
static_assert(sizeof(Header) == 40 && std::endian::native == std::endian::little);
constexpr uint32_t magic = 0x46485453u; // STHF
constexpr uint32_t version = 1;
bool valid(const TerrainHeightfield& t) {
    return t.width > 1 && t.height > 1 && t.width <= TerrainMaxDimension && t.height <= TerrainMaxDimension &&
           t.originX % TerrainSpacing == 0 && t.originY % TerrainSpacing == 0 &&
           int64_t(t.originX) + int64_t(t.width - 1) * TerrainSpacing <= INT32_MAX &&
           int64_t(t.originY) + int64_t(t.height - 1) * TerrainSpacing <= INT32_MAX;
}
uint64_t digest(const Header& h, const TerrainHeightfield& t) {
    return XXH64(t.samples.data(), t.samples.size() * sizeof(uint16_t), XXH64(&h, sizeof(h), 0));
}
[[noreturn]] void invalid() { throw std::runtime_error("Invalid or stale terrain heightfield"); }
uint64_t landDigest(const TerrainHeightfield& t, uint32_t world, uint64_t order) {
    if (!world || !valid(t) || t.samples.size() != size_t(t.width) * t.height) invalid();
    return digest({magic, version, order, world, TerrainSpacing, t.originX, t.originY, t.width, t.height}, t);
}
void checkCasters(const TerrainHeightfield& land, const TerrainHeightfield& casters) {
    if (casters.originX != land.originX || casters.originY != land.originY ||
        casters.width != land.width || casters.height != land.height || casters.samples.size() != land.samples.size())
        invalid();
    for (size_t i = 0; i < land.samples.size(); ++i)
        if (casters.samples[i] < land.samples[i] || (!land.samples[i] && casters.samples[i])) invalid();
}
}

void SaveTerrain(const std::filesystem::path& path, const TerrainHeightfield& t,
                 uint32_t worldspaceFormId, uint64_t loadOrderHash) {
    if (!worldspaceFormId || !valid(t) || t.samples.size() != size_t(t.width) * t.height) invalid();
    const Header h{magic, version, loadOrderHash, worldspaceFormId, TerrainSpacing, t.originX, t.originY, t.width, t.height};
    const auto sum = digest(h, t);
    auto temp = path;
    temp += ".tmp." + std::to_string(std::random_device{}());
    std::ofstream f(temp, std::ios::binary | std::ios::noreplace);
    if (!f) throw std::runtime_error("Cannot create terrain cache beside " + path.string());
    try {
        f.exceptions(std::ios::badbit | std::ios::failbit);
        f.write(reinterpret_cast<const char*>(&h), sizeof(h));
        f.write(reinterpret_cast<const char*>(&sum), sizeof(sum));
        f.write(reinterpret_cast<const char*>(t.samples.data()), t.samples.size() * sizeof(uint16_t));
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

TerrainHeightfield LoadTerrain(const std::filesystem::path& path, uint32_t worldspaceFormId, uint64_t loadOrderHash) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    const auto length = f.tellg();
    Header h{};
    uint64_t sum{};
    if (!f.seekg(0).read(reinterpret_cast<char*>(&h), sizeof(h)).read(reinterpret_cast<char*>(&sum), sizeof(sum)) ||
        h.magic != magic || h.version != version || !worldspaceFormId || h.world != worldspaceFormId ||
        h.loadOrderHash != loadOrderHash || h.spacing != TerrainSpacing) invalid();
    TerrainHeightfield t{h.x, h.y, h.width, h.height, {}};
    if (!valid(t)) invalid();
    const auto count = size_t(t.width) * t.height;
    if (length != static_cast<std::streamoff>(sizeof(h) + sizeof(sum) + count * sizeof(uint16_t))) invalid();
    t.samples.resize(count);
    if (!f.read(reinterpret_cast<char*>(t.samples.data()), count * sizeof(uint16_t)) || sum != digest(h, t)) invalid();
    return t;
}

void SaveTerrainCasters(const std::filesystem::path& path, const TerrainHeightfield& land,
                        const TerrainHeightfield& casters, uint32_t world, uint64_t order) {
    const auto key = landDigest(land, world, order);
    checkCasters(land, casters);
    SaveTerrain(path, casters, world, key);
}

TerrainHeightfield LoadTerrainCasters(const std::filesystem::path& path, const TerrainHeightfield& land,
                                      uint32_t world, uint64_t order) {
    auto casters = LoadTerrain(path, world, landDigest(land, world, order));
    checkCasters(land, casters);
    return casters;
}

bool BuildTerrainSunMask(const TerrainHeightfield& t, std::array<float, 3> sun, std::vector<uint16_t>& dst) {
    if (&t.samples == &dst) return false;
    dst.clear();
    if (!valid(t) || t.samples.size() != size_t(t.width) * t.height ||
        !(sun[2] > 0) || !std::ranges::all_of(sun, [](float x) { return std::isfinite(x); })) return false;
    // Step one sample along the dominant horizontal axis, so the shear is always <= 1.
    const bool alongX = std::abs(sun[0]) >= std::abs(sun[1]);
    const float major = alongX ? sun[0] : sun[1];
    if (major == 0) return false;
    const float drop = (sun[2] / std::abs(major)) * (TerrainSpacing * 0.5f);
    if (drop >= 65535.f) return false; // Even the highest possible adjacent sample cannot block the sun.
    const float shear = (alongX ? sun[1] : sun[0]) / std::abs(major);
    const uint32_t steps = alongX ? t.width : t.height;
    const uint32_t count = alongX ? t.height : t.width;
    const uint32_t stride = alongX ? t.width : 1;
    dst.resize(t.samples.size());
    // A sheared ray keeps the same index over the entire sweep. Resampling a previous
    // shadow mask at every step would blur a distant ridge over hundreds of samples.
    std::vector<float> rays(steps * 2 + count + 1);
    for (uint32_t s = 0; s < steps; ++s) {
        const uint32_t line = major > 0 ? steps - 1 - s : s;
        const float shift = float(s) * shear;
        const auto whole = static_cast<int32_t>(std::floor(shift));
        const float f = shift - float(whole);
        float* row = rays.data() + steps + whole;
        uint32_t index = alongX ? line : line * t.width;
        float previous{};
        for (uint32_t j = 0; j < count; ++j, index += stride) {
            const float h = t.samples[index];
            // Query incoming rays before adding this receiver to the horizon.
            const float horizon = row[j] + (row[j + 1] - row[j]) * f;
            dst[index] = h > 0 ? static_cast<uint16_t>(horizon + 0.5f) : 0;
            // An absent sample does not start a ridge. Existing rays cross gaps.
            const float caster = (f == 0 || (previous > 0 && h > 0)) ? h + (previous - h) * f : 0;
            row[j] = std::max(0.f, std::max(row[j], caster) - drop);
            previous = h;
        }
    }
    return true;
}
}
