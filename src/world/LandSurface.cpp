#include "LandSurface.h"
#include <algorithm>
#include <bit>
#include <fstream>
#include <stdexcept>
#include <type_traits>
#include <lz4.h>
#include <xxhash.h>

namespace snan::world {
namespace {
struct Header {
    uint32_t magic, version;
    uint64_t order;
    uint32_t world, count;
    uint64_t atlas;
};
struct Page {
    int32_t x, y;
    uint32_t bytes;
};
static_assert(sizeof(Header) == 32 && sizeof(Page) == 12 && std::endian::native == std::endian::little);
static_assert(sizeof(LandTile) == 18088 && std::is_trivially_copyable_v<LandTile>);
constexpr uint32_t Magic = 0x444e414c; // LAND
constexpr int MaxBytes = LZ4_COMPRESSBOUND(sizeof(LandTile));
constexpr bool supported(LandCoord c) {
    return c.first >= -128 && c.first < 128 && c.second >= -128 && c.second < 128;
}
[[noreturn]] void invalid() { throw std::runtime_error("Invalid or stale LAND surface"); }
uint64_t atlasKey(LandAtlasData atlas) {
    if (atlas.paths.size() < 2 || atlas.paths.size() > 256 || atlas.pixels.empty()) invalid();
    uint64_t id = XXH64(atlas.pixels.data(), atlas.pixels.size(), 0);
    for (const auto& path : atlas.paths) id = XXH64(path.data(), path.size(), id);
    return id;
}
bool valid(const LandTile& tile, size_t slices) {
    for (const auto& v : tile.samples) if (!v.height) return false;
    bool any = false;
    for (const auto& q : tile.quads) {
        for (auto id : q.layers) if (id >= slices) return false;
        if (q.layers[0]) any = true;
    }
    return any;
}
bool decode(const std::vector<char>& bytes, LandTile& dst) noexcept {
    return !bytes.empty() && bytes.size() <= MaxBytes &&
           LZ4_decompress_safe(bytes.data(), reinterpret_cast<char*>(&dst), int(bytes.size()),
                               int(sizeof(dst))) == int(sizeof(dst));
}
} // namespace

bool LandPages::Decode(LandCoord cell, LandTile& tile) const noexcept {
    const auto it = pages.find(cell);
    return it != pages.end() && decode(it->second, tile);
}

size_t SaveLandSurface(const std::filesystem::path& path, const LandSurface& surface,
                       LandAtlasData atlas, uint32_t world, uint64_t order) {
    if (!world || surface.tiles.empty() || surface.tiles.size() > 65536) invalid();
    Header h{Magic, 1, order, world, 0, atlasKey(atlas)};
    std::map<uint32_t, uint32_t> slices;
    for (const auto& [form, name] : surface.diffuse) {
        const auto it = std::ranges::find(atlas.paths, name);
        if (it != atlas.paths.end() && form) slices.emplace(form, uint32_t(it - atlas.paths.begin()));
    }
    std::ofstream out(path, std::ios::binary);
    out.exceptions(std::ios::failbit | std::ios::badbit);
    out.write(reinterpret_cast<const char*>(&h), sizeof(h));
    uint64_t hash = 0;
    size_t quadrants = 0;
    std::array<char, MaxBytes> bytes{};
    for (const auto& [coord, source] : surface.tiles) {
        if (!supported(coord)) continue;
        auto tile = source;
        bool keep = false;
        for (auto& q : tile.quads) {
            for (auto& id : q.layers) {
                const auto it = slices.find(id);
                id = it == slices.end() ? 0u : it->second;
            }
            // An absent base must never paint a white fallback quadrant.
            if (!q.layers[0]) { q = {}; continue; }
            for (auto& v : q.weights) {
                unsigned sum = 0;
                for (size_t i = 1; i < v.size(); ++i) {
                    if (!q.layers[i]) v[i] = 0;
                    sum += v[i];
                }
                // Painted weights are absolute. The shader renormalizes the
                // occasional overfull vertex after byte quantization.
                v[0] = uint8_t(255u - std::min(255u, sum));
            }
            keep = true;
            ++quadrants;
        }
        if (!keep) continue;
        if (!valid(tile, atlas.paths.size())) invalid();
        const auto n = LZ4_compress_default(reinterpret_cast<const char*>(&tile), bytes.data(), int(sizeof(tile)), MaxBytes);
        if (n <= 0) invalid();
        const Page p{coord.first, coord.second, uint32_t(n)};
        out.write(reinterpret_cast<const char*>(&p), sizeof(p)).write(bytes.data(), n);
        hash = XXH64(bytes.data(), n, XXH64(&p, sizeof(p), hash));
        ++h.count;
    }
    if (!h.count) invalid();
    const auto sum = XXH64(&h, sizeof(h), hash);
    out.write(reinterpret_cast<const char*>(&sum), sizeof(sum));
    out.seekp(0).write(reinterpret_cast<const char*>(&h), sizeof(h));
    out.close();
    return quadrants;
}

LandPages LoadLandSurface(const std::filesystem::path& path, LandAtlasData atlas, uint32_t world, uint64_t order) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (in.tellg() > 512 * 1024 * 1024) invalid();
    Header h{};
    if (!in.seekg(0).read(reinterpret_cast<char*>(&h), sizeof(h)) || h.magic != Magic || h.version != 1 ||
        !world || h.world != world || h.order != order || !h.count || h.count > 65536 || h.atlas != atlasKey(atlas)) invalid();
    LandPages out;
    uint64_t hash = 0;
    LandTile tile;
    for (uint32_t i = 0; i < h.count; ++i) {
        Page p{};
        if (!in.read(reinterpret_cast<char*>(&p), sizeof(p)) || !p.bytes || p.bytes > MaxBytes ||
            !supported({p.x, p.y})) invalid();
        auto [it, inserted] = out.pages.try_emplace(LandCoord{p.x, p.y}, p.bytes);
        auto& data = it->second;
        if (!inserted || !in.read(data.data(), p.bytes) || !decode(data, tile) || !valid(tile, atlas.paths.size())) invalid();
        hash = XXH64(data.data(), p.bytes, XXH64(&p, sizeof(p), hash));
    }
    uint64_t sum{};
    if (!in.read(reinterpret_cast<char*>(&sum), sizeof(sum)) || in.peek() != std::char_traits<char>::eof() ||
        sum != XXH64(&h, sizeof(h), hash)) invalid();
    return out;
}
} // namespace snan::world
