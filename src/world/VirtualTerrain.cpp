#include "VirtualTerrain.h"
#include "core/Parallel.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <fstream>
#include <stdexcept>
#include <type_traits>
#include <lz4.h>
#include <lz4hc.h>
#include <xxhash.h>

namespace snan::world {
namespace {
using U = std::uint32_t;
constexpr U Magic = 0x31545653; // SVT1
constexpr U CellLimit = TerrainCells * TerrainCells;
struct Header {
    U magic, version, world, cells;
    std::uint64_t order;
    U nodes, reserved;
};
static_assert(sizeof(Header) == 32 && sizeof(TerrainCluster) == 12 && sizeof(LandSample) == 8);
static_assert(sizeof(TerrainPage) == 8720 && std::is_trivially_copyable_v<TerrainPage>);
static_assert(std::endian::native == std::endian::little);
[[noreturn]] void invalid() { throw std::runtime_error("Invalid or stale virtual terrain"); }

// Corresponding lattice samples in a pair of neighbouring cells. Diagonal
// neighbours meet in a single corner. The neighbour is at (dx, dy).
void sharedSamples(int dx, int dy, const auto& visit) {
    for (int v = dy > 0 ? 32 : 0; v <= (dy < 0 ? 0 : 32); ++v)
        for (int u = dx > 0 ? 32 : 0; u <= (dx < 0 ? 0 : 32); ++u)
            visit(v * 33 + u, (v - dy * 32) * 33 + u - dx * 32);
}

// LAND heights have already been reconciled in plugin order. Normals and
// colors may differ. Make them bit-identical across the four possible
// owners, even if two cells only meet at one corner.
void reconcile(std::vector<TerrainPage>& pages, bool verify) {
    std::vector<int> seen(CellLimit, -1);
    for (size_t i = 0; i < pages.size(); ++i) {
        auto& p = pages[i];
        if (p.x < -128 || p.x >= 128 || p.y < -128 || p.y >= 128 ||
            (i && LandCoord{pages[i-1].x, pages[i-1].y} >= LandCoord{p.x, p.y})) invalid();
        if (std::ranges::any_of(p.samples, [](const auto& s) { return !s.height; })) invalid();
        const int x = p.x + TerrainCellBias, y = p.y + TerrainCellBias;
        for (const auto [dx, dy] : {LandCoord{-1,-1}, {-1,0}, {-1,1}, {0,-1}}) {
            if (x + dx < 0 || y + dy < 0 || y + dy >= TerrainCells) continue;
            const auto neighbour = seen[(y + dy) * TerrainCells + x + dx];
            if (neighbour < 0) continue;
            const auto& edge = pages[neighbour];
            sharedSamples(dx, dy, [&](int here, int there) {
                const auto& a = edge.samples[there];
                auto& b = p.samples[here];
                if (a.height != b.height || (verify && a != b)) invalid();
                b = a;
            });
        }
        seen[y * TerrainCells + x] = int(i);
    }
}

U mergeHeights(U a, U b) {
    return std::min(a & 65535, b & 65535) | std::max(a & 0xffff0000u, b & 0xffff0000u);
}
struct Level {
    explicit Level(int n) : side(n), indices(size_t(n) * n, -1) {}
    int side;
    std::vector<int> indices;
    int at(int x, int y) const {
        return x >= 0 && x < side && y >= 0 && y < side ? indices[y * side + x] : -1;
    }
};
std::vector<TerrainCluster> hierarchy(std::span<const TerrainPage> pages) {
    std::vector<TerrainCluster> nodes;
    nodes.reserve(pages.size() * 6);
    Level current(TerrainCells * 2);
    const auto add = [&](Level& grid, int x, int y, U level, U heights) {
        grid.indices[y * grid.side + x] = int(nodes.size());
        nodes.push_back({(U(x) | (U(y) << 16)) << (level + 3), level, heights});
    };
    for (const auto& p : pages) {
        for (int y = 0; y < 2; ++y) for (int x = 0; x < 2; ++x) {
            U heights = 65535;
            for (int v = y * 16; v <= y * 16 + 16; ++v) for (int u = x * 16; u <= x * 16 + 16; ++u) {
                const U h = p.samples[v * 33 + u].height;
                heights = mergeHeights(heights, h | (h << 16));
            }
            add(current, (p.x + TerrainCellBias) * 2 + x, (p.y + TerrainCellBias) * 2 + y, 1, heights);
        }
    }
    for (U level = 2; current.side > 1; ++level) {
        Level next(current.side / 2);
        const size_t before = nodes.size();
        // Require a ring of child-level neighbours. At holes and world
        // borders this prevents an arbitrarily coarse patch from meeting
        // an unmergeable leaf. Dynamic selection has the same 2:1 bound.
        for (int y = 2; y < current.side - 2; y += 2) for (int x = 2; x < current.side - 2; x += 2) {
            if (current.at(x, y) < 0) continue;
            bool complete = true;
            for (int j = -1; j <= 2 && complete; ++j)
                for (int i = -1; i <= 2; ++i) if (current.at(x + i, y + j) < 0) { complete = false; break; }
            if (!complete) continue;
            U heights = 65535;
            for (int j = 0; j < 2; ++j) for (int i = 0; i < 2; ++i)
                heights = mergeHeights(heights, nodes[current.at(x + i, y + j)].heights);
            add(next, x / 2, y / 2, level, heights);
        }
        if (nodes.size() == before) break;
        // Both sides must morph an edge if either parent can be selected.
        // All corners are even lattice points and never move.
        const auto parent = [&](int x, int y) {
            return x >= 0 && y >= 0 && next.at(x / 2, y / 2) >= 0;
        };
        for (int y = 0; y < current.side; ++y) for (int x = 0; x < current.side; ++x) {
            const auto index = current.at(x, y);
            if (index < 0) continue;
            auto& flags = nodes[index].flags;
            if (parent(x, y)) flags |= TerrainCluster::Parent;
            else {
                if (parent(x-1, y)) flags |= TerrainCluster::West;
                if (parent(x+1, y)) flags |= TerrainCluster::East;
                if (parent(x, y-1)) flags |= TerrainCluster::South;
                if (parent(x, y+1)) flags |= TerrainCluster::North;
            }
        }
        current = std::move(next);
    }
    return nodes;
}
constexpr U Batch = 32;
constexpr int MaxPacked = LZ4_COMPRESSBOUND(Batch * sizeof(TerrainPage));

// Byte planes keep unrelated attributes out of the LZ4 match window.
// Delta in the unsigned ring so even a cliff spanning the entire 16-bit
// range and signed VNML extremes round-trip exactly. Fold the sign of
// height deltas into bit 0 so gentle slopes share a zero high byte.
struct PackedPage {
    std::int32_t x, y;
    std::uint8_t plane[8][33 * 33];
};
static_assert(sizeof(PackedPage) == sizeof(TerrainPage));
using Bytes = std::array<std::uint8_t, 8>;
void encode(const TerrainPage& src, PackedPage& dst) {
    dst.x = src.x;
    dst.y = src.y;
    U height = 0;
    Bytes prev{};
    for (size_t i = 0; i < src.samples.size(); ++i) {
        const auto& s = src.samples[i];
        const U d = (s.height - height) & 65535u;
        const U z = (d << 1) ^ (0u - (d >> 15));
        dst.plane[0][i] = std::uint8_t(z);
        dst.plane[1][i] = std::uint8_t(z >> 8);
        height = s.height;
        const auto bytes = std::bit_cast<Bytes>(s);
        for (unsigned k = 2; k < 8; ++k) dst.plane[k][i] = std::uint8_t(bytes[k] - prev[k]);
        prev = bytes;
    }
}
void decode(const PackedPage& src, TerrainPage& dst) {
    dst.x = src.x;
    dst.y = src.y;
    U height = 0;
    Bytes bytes{};
    for (size_t i = 0; i < dst.samples.size(); ++i) {
        const U z = src.plane[0][i] | (U(src.plane[1][i]) << 8);
        height += (z >> 1) ^ (0u - (z & 1));
        bytes[0] = std::uint8_t(height);
        bytes[1] = std::uint8_t(height >> 8);
        for (unsigned k = 2; k < 8; ++k) bytes[k] = std::uint8_t(bytes[k] + src.plane[k][i]);
        dst.samples[i] = std::bit_cast<LandSample>(bytes);
    }
}
} // namespace

TerrainPerimeter::TerrainPerimeter(const TerrainPage& page) noexcept : x(page.x), y(page.y) {
    for (unsigned i = 0; i <= 32; ++i) {
        south_[i] = page.samples[i].height;
        north_[i] = page.samples[32 * 33 + i].height;
    }
    for (unsigned i = 1; i < 32; ++i) {
        west_[i - 1] = page.samples[i * 33].height;
        east_[i - 1] = page.samples[i * 33 + 32].height;
    }
}

std::uint16_t TerrainPerimeter::Height(unsigned u, unsigned v) const noexcept {
    if (u > 32 || v > 32) return 0;
    if (v == 0) return south_[u];
    if (v == 32) return north_[u];
    if (u == 0) return west_[v - 1];
    if (u == 32) return east_[v - 1];
    return 0;
}

bool TerrainBoundary::AddCell(LandCoord cell, const float (&heights)[4][289], float originZ) noexcept {
    const auto inside = [](int x) { return x >= -TerrainCellBias && x < TerrainCellBias; };
    if (!inside(cell.first) || !inside(cell.second) || !inside(center_.first) || !inside(center_.second) ||
        !std::isfinite(originZ)) return false;
    const int x = cell.first - center_.first + 2;
    const int y = cell.second - center_.second + 2;
    if (x < 0 || x >= 5 || y < 0 || y >= 5) return false;
    const U bit = 1u << (y * 5 + x);
    if (cells_ & bit) return false;
    cells_ |= bit;
    for (int half = 0; half < 2; ++half) for (int i = 0; i < 17; ++i) {
        const int k = half * 17 + i;
        if (x == 0) edges_[y][k]      = originZ + heights[half * 2][17 * i];
        if (x == 4) edges_[5 + y][k]  = originZ + heights[half * 2 + 1][17 * i + 16];
        if (y == 0) edges_[10 + x][k] = originZ + heights[half][i];
        if (y == 4) edges_[15 + x][k] = originZ + heights[half + 2][16 * 17 + i];
    }
    return true;
}

bool TerrainBoundary::Matches(std::span<const TerrainPerimeter> pages, std::span<const U> indices, float& maxError,
                              std::span<const NativeTerrainHeight> native, TerrainStitches* stitches) const noexcept {
    maxError = 0;
    if (stitches) stitches->count = 0;
    if (!Complete() || indices.size() != CellLimit) return false;
    const auto [cx, cy] = center_;
    if (cx < -125 || cx > 124 || cy < -125 || cy > 124) return false;
    const auto lookup = [&](int x, int y) {
        const U id = indices[(y + 128) * 256 + x + 128];
        return id < pages.size() && pages[id].x == x && pages[id].y == y ? id : UINT32_MAX;
    };
    unsigned count = 0;
    for (int side = 0; side < 4; ++side) for (int i = 0; i < 5; ++i) {
        const int x = cx + (side < 2 ? (side ? 2 : -2) : i - 2);
        const int y = cy + (side < 2 ? i - 2 : (side == 3 ? 2 : -2));
        const U inside = lookup(x, y);
        const U outside = lookup(x + (side == 1) - (side == 0), y + (side == 3) - (side == 2));
        if (outside == UINT32_MAX || inside == UINT32_MAX) return false;
        const auto& edge = edges_[side * 5 + i];
        U lastNative = 0, lastDistant = 0;
        for (int k = 0; k < 34; ++k) {
            const int t = k < 17 ? k : k - 1;
            const int u = side < 2 ? side * 32 : t;
            const int v = side < 2 ? t : (side - 2) * 32;
            const auto offset = U(v * 33 + u);
            const U distant = side < 2 ? pages[outside].Height(32 - u, v) : pages[outside].Height(u, 32 - v);
            if (!distant || pages[inside].Height(u, v) != distant || !std::isfinite(edge[k])) return false;
            const float difference = std::abs(edge[k] - (float(distant) * 2.f - 65536.f));
            maxError = std::max(maxError, difference);
            U local = distant;
            if (difference != 0.f) {
                if (!stitches) return false;
                const auto it = std::lower_bound(native.begin(), native.end(), std::pair{inside, offset},
                    [](const NativeTerrainHeight& e, auto key) { return std::pair{e.page, U(e.sample)} < key; });
                if (it == native.end() || it->page != inside || it->sample != offset || !it->height ||
                    edge[k] != float(it->height) * 2.f - 65536.f) return false;
                local = it->height;
            }
            // The two quadrant copies in one CELL must agree. Adjacent
            // CELLs can disagree, so never join across a CELL boundary.
            if (k == 17 && lastNative != local) return false;
            if (k != 0 && k != 17 && (local != distant || lastNative != lastDistant)) {
                const U sx = U((x + 128) * 32 + u - (side >= 2));
                const U sy = U((y + 128) * 32 + v - (side < 2));
                stitches->segments[count++] = {sx | (sy << 16), U(side),
                                               lastNative | (local << 16), lastDistant | (distant << 16)};
            }
            lastNative = local;
            lastDistant = distant;
        }
    }
    if (stitches) {
        stitches->center = center_;
        stitches->count = count;
    }
    return true;
}

std::optional<DefaultTerrainDomain> TerrainDefaults(const LandSurface& land) noexcept {
    if (land.tiles.empty() || !land.materials || !land.materials->defaults) return {};
    const auto& [lo, hi, height] = *land.materials->defaults;
    if (!height || lo.first < -128 || lo.second < -128 || hi.first > 128 || hi.second > 128 ||
        lo.first >= hi.first || lo.second >= hi.second) return {};
    LandCoord first = hi, last = lo;
    for (const auto& [cell, _] : land.tiles) {
        if (cell.first < lo.first || cell.first >= hi.first || cell.second < lo.second || cell.second >= hi.second)
            return {};
        first.first = std::min(first.first, cell.first);
        first.second = std::min(first.second, cell.second);
        last.first = std::max(last.first, cell.first);
        last.second = std::max(last.second, cell.second);
    }
    // NAM9 may extend well beyond the last occupied 32-CELL block.
    // Align relative to NAM0, including for worlds with a negative origin.
    const auto block = [](int start, int cell) { return start + ((cell - start) / 32) * 32; };
    const DefaultTerrainDomain domain{
        {block(lo.first, first.first), block(lo.second, first.second)},
        {std::min(hi.first, block(lo.first, last.first) + 32),
         std::min(hi.second, block(lo.second, last.second) + 32)}, height};
    if (domain.Size() == land.tiles.size()) return {};
    return domain;
}

VirtualTerrain BuildVirtualTerrain(const LandSurface& land, U world, std::uint64_t order) {
    if (!world || land.tiles.empty() || land.tiles.size() > CellLimit) invalid();
    VirtualTerrain out{world, order};
    if (const auto domain = TerrainDefaults(land)) {
        out.pages.reserve(domain->Size());
        for (int x = domain->begin.first; x < domain->end.first; ++x) {
            for (int y = domain->begin.second; y < domain->end.second; ++y) {
                auto& page = out.pages.emplace_back();
                page.x = x;
                page.y = y;
                const auto src = land.tiles.find({x, y});
                if (src != land.tiles.end()) {
                    page.samples = src->second.samples;
                    continue;
                }
                page.samples.fill(LandSample{domain->height, {0, 0, 127}});
                // Never let an implicit page win a shared sample. Visit
                // authored neighbours in reverse order so reconcile's
                // lexicographically first owner also wins at corners.
                for (int dx = 1; dx >= -1; --dx) for (int dy = 1; dy >= -1; --dy) {
                    if (!dx && !dy) continue;
                    const auto other = land.tiles.find({x + dx, y + dy});
                    if (other == land.tiles.end()) continue;
                    sharedSamples(dx, dy, [&](int here, int there) {
                        page.samples[here] = other->second.samples[there];
                    });
                }
            }
        }
    } else {
        out.pages.reserve(land.tiles.size());
        for (const auto& [coord, tile] : land.tiles)
            out.pages.push_back({coord.first, coord.second, tile.samples});
    }
    reconcile(out.pages, false);
    out.clusters = hierarchy(out.pages);
    return out;
}

void SaveVirtualTerrain(const std::filesystem::path& path, const VirtualTerrain& terrain, unsigned threads) {
    if (!terrain.world || terrain.pages.empty() || terrain.pages.size() > CellLimit ||
        terrain.clusters.size() < 4 * terrain.pages.size() || terrain.clusters.size() > 6 * terrain.pages.size()) invalid();
    const Header header{Magic, 2, terrain.world, U(terrain.pages.size()), terrain.order, U(terrain.clusters.size()), 0};
    std::ofstream out(path, std::ios::binary);
    out.exceptions(std::ios::failbit | std::ios::badbit);
    std::uint64_t hash = 0;
    const auto write = [&](const void* data, size_t n) {
        hash = XXH64(data, n, hash);
        out.write(static_cast<const char*>(data), std::streamsize(n));
    };
    write(&header, sizeof(header));
    write(terrain.clusters.data(), terrain.clusters.size() * sizeof(TerrainCluster));
    // The decoder accepts ordinary LZ4 blocks regardless of search depth.
    // Encode a bounded window in parallel. Keep file order, hash chaining and
    // partial final blocks identical for every worker count.
    const U blocks = (header.cells + Batch - 1) / Batch;
    const U workers = std::clamp(threads, 1u, 16u);
    const U window = std::min(blocks, workers * 2);
    std::vector<std::vector<char>> encoded(window);
    for (U first = 0; first < blocks; first += window) {
        const U jobs = std::min(window, blocks - first);
        ParallelFor(jobs, workers, [&](size_t index) {
            const U i = (first + U(index)) * Batch;
            const U count = std::min(Batch, header.cells - i);
            std::vector<PackedPage> batch(count);
            for (U j = 0; j < count; ++j) encode(terrain.pages[i + j], batch[j]);
            auto& block = encoded[index];
            block.resize(MaxPacked);
            const int bytes = int(count * sizeof(PackedPage));
            const int n = LZ4_compress_HC(reinterpret_cast<const char*>(batch.data()), block.data(), bytes, MaxPacked, 5);
            if (n <= 0) invalid();
            block.resize(n);
        });
        for (U i = 0; i < jobs; ++i) {
            const int n = int(encoded[i].size());
            write(&n, sizeof(n));
            write(encoded[i].data(), n);
        }
    }
    out.write(reinterpret_cast<const char*>(&hash), sizeof(hash));
    out.close();
}

VirtualTerrain LoadVirtualTerrain(const std::filesystem::path& path, U world, std::uint64_t order) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    const std::streamoff size = in.tellg();
    if (size < std::streamoff(sizeof(Header)) || size > 600 * 1024 * 1024 || !in.seekg(0)) invalid();
    std::uint64_t hash = 0;
    const auto read = [&](void* data, size_t n) {
        if (!in.read(static_cast<char*>(data), std::streamsize(n))) invalid();
        hash = XXH64(data, n, hash);
    };
    Header h{};
    read(&h, sizeof(h));
    if (h.magic != Magic || h.version != 2 || !h.world || h.reserved || !h.cells || h.cells > CellLimit ||
        (world && (h.world != world || h.order != order)) || (!world && order) ||
        h.nodes < 4 * h.cells || h.nodes > 6 * h.cells || size_t(size) < sizeof(h) + h.nodes * sizeof(TerrainCluster)) invalid();
    VirtualTerrain terrain{h.world, h.order};
    terrain.clusters.resize(h.nodes);
    read(terrain.clusters.data(), terrain.clusters.size() * sizeof(TerrainCluster));
    std::vector<char> packed(MaxPacked);
    std::vector<PackedPage> batch(Batch);
    terrain.pages.reserve(h.cells);
    for (U i = 0; i < h.cells; i += Batch) {
        int n{};
        read(&n, sizeof(n));
        if (n <= 0 || n > MaxPacked) invalid();
        read(packed.data(), n);
        const U count = std::min(Batch, h.cells - i);
        const int bytes = int(count * sizeof(PackedPage));
        if (LZ4_decompress_safe(packed.data(), reinterpret_cast<char*>(batch.data()), n, bytes) != bytes) invalid();
        terrain.pages.resize(i + count);
        for (U j = 0; j < count; ++j) decode(batch[j], terrain.pages[i + j]);
    }
    std::uint64_t expected{};
    if (!in.read(reinterpret_cast<char*>(&expected), sizeof(expected)) || expected != hash ||
        in.peek() != std::char_traits<char>::eof()) invalid();
    reconcile(terrain.pages, true);
    // The GPU consumes the cut without bounds checks. Require the exact
    // topology and all conservative Z bounds even for a re-hashed input.
    if (terrain.clusters != hierarchy(terrain.pages)) invalid();
    return terrain;
}
} // namespace snan::world
