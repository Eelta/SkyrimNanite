#pragma once
#include "world/VirtualTerrain.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <stdexcept>

namespace snan::viewer::terrain {
// GPU upload only. Three bits select a split distance. Pack the parent
// interior and W/E/S/N in bits 13..27, then the node's own interior.
// Only level 1 emits implicit children. Their four sides fit around
// the aligned 13-bit XY coordinates in the first word. SVT2 stays raw.
inline constexpr unsigned ParentShift = 13;
inline constexpr unsigned RatingShift = ParentShift + 5 * 3;
inline constexpr unsigned OriginMask = 0x1ff01ff0u;
static_assert(world::TerrainCells * 32 == 8192);
inline constexpr float MaxSplit = 38400.f;
inline constexpr std::array RangeCells{15, 22, 32, 52, 84};
inline constexpr std::array FineThresholds{80, 144, 232, 464, 704};
inline constexpr std::array CoarseThresholds{80, 136, 208, 352, 624};
static_assert(RangeCells.size() <= 7 && RangeCells.size() == FineThresholds.size() &&
              RangeCells.size() == CoarseThresholds.size());
inline constexpr unsigned LocalGrade = 3; // Longer ranges use a sparse list.
inline constexpr int GridCells = 5;

// Minimum squared distance between two closed cells, in CELL units.
// Include a touching cell even if the eye is exactly on a corner.
constexpr int CellDistanceSq(int dx, int dy) {
    dx = std::max(0, std::max(dx, -dx) - 1);
    dy = std::max(0, std::max(dy, -dy) - 1);
    return dx * dx + dy * dy;
}
constexpr unsigned DiskPages(int radius) {
    unsigned n = 0;
    for (int y = -radius - 1; y <= radius + 1; ++y)
        for (int x = -radius - 1; x <= radius + 1; ++x)
            n += CellDistanceSq(x, y) <= radius * radius;
    return n;
}
// Limit the eye and native windows independently, including after travel.
inline constexpr unsigned MaxPages = 1792;
inline constexpr unsigned EyePages = MaxPages - (2 * GridCells + 1) * (2 * GridCells + 1);
static_assert(EyePages >= DiskPages(RangeCells.front()));
inline constexpr int PaintCells = 8;
inline constexpr unsigned PaintPages = DiskPages(PaintCells);
static_assert(EyePages == 1671 && PaintPages == 269);

// A quarter-cell can split when its nearest point is within 1.00001
// radii of the eye. Include a second margin for floating point rounding.
// CellDistanceSq is integral, so flooring this squared radius is exact.
constexpr float PageRadius(float split) { return split * (1.00002f / 4096.f); }
constexpr int PageDistanceSq(float split) {
    const float radius = PageRadius(split);
    return int(radius * radius);
}

// A parent must remain unmorphed at the far corner of every refined
// child (2048 * sqrt(2) units across in first-band units). Include the
// 1.00001 selection margin. The next band stays fixed through 0.875 * 2.
constexpr float ExtendSplit(float base, int cells) {
    return std::min({float(cells * 4096), 2.f * base - 8192.f, 1.75f * base - 3072.f});
}

// Two float4 constants in TerrainCut. Unused entries stay zero.
using Splits = std::array<float, 8>;
constexpr Splits SplitDistances(float first) {
    Splits radii{first};
    for (size_t i = 0; i < RangeCells.size(); ++i)
        radii[i + 1] = ExtendSplit(radii[i], RangeCells[i]);
    return radii;
}
constexpr auto PageLimits(const Splits& radii) {
    std::array<int, 1 + RangeCells.size()> limits{};
    for (size_t i = 0; i < limits.size(); ++i) limits[i] = PageDistanceSq(radii[i]);
    return limits;
}
inline constexpr auto MaxDistanceSq = PageLimits(SplitDistances(MaxSplit));
static_assert(MaxDistanceSq[1] == RangeCells.front() * RangeCells.front());

// Accumulate the exact number of eye requests with row intervals. Eyes
// outside the world can only lose requests relative to the nearest edge.
inline bool FitsPagePool(std::span<const world::TerrainPage> pages,
                         std::span<const std::uint8_t> ratings) {
    constexpr int size = world::TerrainCells, stride = size + 1;
    constexpr int budget = EyePages;
    if (ratings.size() != pages.size()) throw std::invalid_argument("Missing terrain page ratings");
    if (pages.size() <= budget || std::ranges::none_of(ratings, [](auto r) { return r >= 2; })) return true;
    std::vector<int> counts(size * stride);
    for (size_t i = 0; i < pages.size(); ++i) {
        const int x = pages[i].x + world::TerrainCellBias, y = pages[i].y + world::TerrainCellBias;
        const int limit = MaxDistanceSq.at(ratings[i]);
        int dx = int(std::sqrt(float(limit))) + 1;
        for (int dy = 0; CellDistanceSq(0, dy) <= limit; ++dy) {
            while (CellDistanceSq(dx, dy) > limit) --dx;
            const auto add = [&](int row) {
                ++counts[row * stride + std::max(0, x - dx)];
                --counts[row * stride + std::min(size, x + dx + 1)];
            };
            if (y + dy < size) add(y + dy);
            if (dy && y >= dy) add(y - dy);
        }
    }
    for (int y = 0; y < size; ++y) {
        int requests = 0;
        for (int x = 0; x < size; ++x) {
            requests += counts[y * stride + x];
            if (requests > budget) return false;
        }
    }
    return true;
}

// A level >= 1 patch owns at least one disjoint quarter-cell. Only a
// resident fine page can split its four quarters into sixteen leaves.
// Each queue must fit the entire cut even when culling is disabled.
constexpr unsigned QueueCapacity(unsigned pages) {
    return pages * 4 + std::min(pages, MaxPages) * 12;
}

// Address the 17x17 resident samples by absolute XY when the bounding
// rectangle is smaller than independent pages. LoadVirtualTerrain has
// already made all eight bytes of every shared sample identical. Missing
// cells still have no nodes or valid material page.
struct SampleLayout {
    unsigned pitch = 17, firstCell{}, samples{}; // First CELL is y * TerrainCells + x.
    bool shared{};
    unsigned paletteBase{}; // In eight-byte units. Zero for raw samples.
    bool normalXY{};        // Vertex reads share the signed material texture.
    bool fineColors{};        // Fine normal Z / tint table follows the CELL indices.

    unsigned First(unsigned i, const world::TerrainPage& page) const noexcept {
        if (!shared) return i * 289;
        const unsigned x = page.x + world::TerrainCellBias, y = page.y + world::TerrainCellBias;
        const unsigned x0 = firstCell % world::TerrainCells, y0 = firstCell / world::TerrainCells;
        return ((y - y0) * pitch + (x - x0)) * 16;
    }
};

inline SampleLayout CoarseGrid(std::span<const world::TerrainPage> pages) {
    if (pages.empty()) return {};
    int x0 = world::TerrainCells, y0 = world::TerrainCells, x1 = 0, y1 = 0;
    for (const auto& page : pages) {
        const int x = page.x + world::TerrainCellBias, y = page.y + world::TerrainCellBias;
        x0 = std::min(x0, x);
        y0 = std::min(y0, y);
        x1 = std::max(x1, x);
        y1 = std::max(y1, y);
    }
    const unsigned pitch = unsigned(x1 - x0 + 1) * 16 + 1;
    const unsigned count = pitch * (unsigned(y1 - y0 + 1) * 16 + 1);
    const unsigned separate = unsigned(pages.size()) * 289;
    if (count >= separate) return {17, 0, separate, false};
    return {pitch, unsigned(y0 * world::TerrainCells + x0), count, true};
}

struct CoarseData {
    SampleLayout layout;
    std::vector<world::LandSample> samples;
};

inline CoarseData PackCoarsePages(std::span<const world::TerrainPage> pages) {
    CoarseData resident;
    const auto layout = CoarseGrid(pages);
    resident.layout = layout;
    resident.samples.resize(layout.samples);
    for (unsigned i = 0; i < pages.size(); ++i) {
        const auto& page = pages[i];
        const unsigned first = layout.First(i, page);
        for (unsigned y = 0; y <= 16; ++y) for (unsigned x = 0; x <= 16; ++x)
            resident.samples[first + y * layout.pitch + x] = page.samples[(y * 33 + x) * 2];
    }
    return resident;
}

// In an eight-unit VHGT lattice the 16-bit height code has two low
// zeros. Share bit 2 with the palette selector, leaving 18 bits for
// normals and tints in each of two banks. The shadow receiver only
// needs the high 14 bits of the word and never reads the palette.
// If any sample is inexact or either bank overflows, upload raw samples.
inline std::vector<std::uint64_t> PackCoarsePalette(std::span<const world::LandSample> samples) {
    constexpr unsigned bits = 18, bank = 1u << bits;
    if (samples.size() <= 4 * bank + 1) return {};
    const unsigned base = (unsigned(samples.size()) + 1) / 2;
    std::vector<std::uint64_t> data(base + 2 * bank);
    std::vector<unsigned> table(4 * bank);
    unsigned next[2]{0, bank};
    for (unsigned i = 0; i < samples.size(); ++i) {
        const auto& s = samples[i];
        if (s.height & 3u) return {};
        const unsigned side = (s.height >> 2) & 1u;
        const auto channels = std::bit_cast<std::uint64_t>(s) & ~0xffffull;
        // At most half full. Bound probe time even for adversarial input.
        auto* slots = table.data() + side * (2 * bank);
        unsigned slot = unsigned((channels * 0x9e3779b97f4a7c15ull) >> (64 - bits - 1));
        for (unsigned probes = 0; slots[slot] && data[slots[slot]] != channels; ++probes) {
            if (probes == 127) return {};
            slot = (slot + 1) & (2 * bank - 1);
        }
        if (!slots[slot]) {
            if (next[side] == (side + 1) * bank) return {};
            slots[slot] = base + next[side]++;
            data[slots[slot]] = channels;
        }
        const unsigned code = (unsigned(s.height) << 16) | (slots[slot] - base);
        data[i >> 1] |= std::uint64_t(code) << ((i & 1) * 32);
    }
    data.resize(base + (next[1] == bank ? next[0] : next[1]));
    return data;
}

// Coarse and fine codes both refer to a word containing normal Z and
// VCLR. Keep the hash table at most half full and cap each lookup, even
// for bad input. The words can follow an existing prefix of samples.
class ColorIndex {
public:
    ColorIndex(std::vector<std::uint32_t>& words, unsigned count) :
        words_(words), slots_(std::bit_ceil(std::max(2u, 2 * count))),
        mask_(unsigned(slots_.size()) - 1), shift_(std::countl_zero(mask_)),
        end_(unsigned(words.size()) + count) {}

    bool FindOrAdd(std::uint32_t color, unsigned& index) {
        unsigned slot = (color * 0x9e3779b9u) >> shift_;
        for (unsigned probes = 0; slots_[slot] && words_[slots_[slot] - 1] != color; ++probes) {
            if (probes == 127) return false;
            slot = (slot + 1) & mask_;
        }
        if (!slots_[slot]) {
            if (words_.size() == end_) return false;
            words_.push_back(color);
            slots_[slot] = unsigned(words_.size());
        }
        index = slots_[slot] - 1;
        return true;
    }

private:
    std::vector<std::uint32_t>& words_;
    std::vector<unsigned> slots_;
    const unsigned mask_;
    const int shift_;
    const unsigned end_;
};

// Textured rectangles already have the exact XY bytes on the device.
// Keep the height in the same high 14 bits for shadow lookups. Align
// the first color to eight bytes as in the two-bank representation.
inline std::vector<std::uint32_t> PackCoarseColors(std::span<const world::LandSample> samples) {
    if (samples.size() < 4) return {};
    const unsigned count = unsigned(samples.size());
    const unsigned base = (count + 1) & ~1u;
    const unsigned limit = std::min(1u << 18, 2 * count - base - 1);
    std::vector<std::uint32_t> data;
    data.reserve(base + limit);
    data.resize(base);
    ColorIndex palette(data, limit);
    for (unsigned i = 0; i < count; ++i) {
        const auto s = std::bit_cast<std::array<std::uint32_t, 2>>(samples[i]);
        unsigned index;
        if ((s[0] & 3u) || !palette.FindOrAdd(s[1], index)) return {};
        data[i] = (s[0] << 16) | (index - base);
    }
    return data;
}

// The 17x17 even lattice is always resident. Pack only its complement
// when streaming a 33x33 page. Each row pair contributes 16 + 33
// samples. The final even row contributes the last 16.
using FinePage = std::array<world::LandSample, 33 * 33 - 17 * 17>;
static_assert(sizeof(FinePage) == 800 * sizeof(world::LandSample));
inline void PackFinePage(const world::TerrainPage& page, FinePage& fine) noexcept {
    auto* dst = fine.data();
    for (unsigned y = 0; y <= 32; y += 2) {
        const auto* row = page.samples.data() + y * 33;
        for (unsigned x = 1; x < 32; x += 2) *dst++ = row[x];
        if (y < 32) dst = std::copy_n(row + 33, 33, dst);
    }
}

// Two adjacent samples occupy one uint3. Their first words contain
// height and signed XY. The middle word packs two indices for signed Z
// and VCLR. Two spare height bits extend each index into a palette
// appended to the static CELL lookup. An inexact height, too many
// colors or an excessive lookup chain selects full samples instead.
using FinePair = std::array<std::uint32_t, 3>;
using FineCodes = std::array<FinePair, 400>;
static_assert(sizeof(FineCodes) == 4800);
struct FineData {
    std::vector<FineCodes> codes;
    std::vector<std::uint32_t> colors;
};

inline FineData PackFineColors(std::span<const world::TerrainPage> pages, std::span<const unsigned> order = {}) {
    if (pages.empty() || (!order.empty() && pages.size() != order.size())) return {};
    constexpr unsigned cells = world::TerrainCells * world::TerrainCells;
    constexpr unsigned entries = (1u << 18) - cells;
    const unsigned slots = std::min(MaxPages, unsigned(pages.size()));
    // The palette must cost less than the 400 words saved per GPU slot.
    const unsigned limit = std::min(entries, slots * 400u - 1u);
    FineData result;
    result.codes.reserve(pages.size());
    result.colors.reserve(limit);
    ColorIndex palette(result.colors, limit);
    FinePage raw;
    for (unsigned row = 0; row < pages.size(); ++row) {
        const unsigned page = order.empty() ? row : order[row];
        if (page >= pages.size()) return {};
        PackFinePage(pages[page], raw);
        auto& words = result.codes.emplace_back();
        for (unsigned i = 0; i < raw.size(); ++i) {
            const auto s = std::bit_cast<std::array<std::uint32_t, 2>>(raw[i]);
            if (s[0] & 3u) return {};
            unsigned index;
            if (!palette.FindOrAdd(s[1], index)) return {};
            index += cells;
            auto& pair = words[i >> 1];
            pair[(i & 1) * 2] = s[0] | (index >> 16);
            if (i & 1) pair[1] |= index << 16;
            else pair[1] = index & 65535u;
        }
    }
    return result;
}

using ChildHeights = std::array<std::uint32_t, 4>;
static_assert(sizeof(ChildHeights) == 16);
struct SelectionData {
    std::vector<world::TerrainCluster> nodes;
    std::vector<ChildHeights> children;
    std::vector<std::uint8_t> detailedPages;
};

// Compare each discarded vertex to the midpoint of the coarser edge or
// SW-NE diagonal. Height codes have a two-unit step, so the factor of
// two cancels the midpoint divisor. Measure in units of child spacing.
inline std::uint8_t PrepareNode(const world::VirtualTerrain& data, std::span<const unsigned> cells,
                                world::TerrainCluster& node, ChildHeights* children) {
    const unsigned level = node.flags & 255;
    const unsigned step = 1u << (level - 1);
    const unsigned ox = node.origin & 65535, oy = node.origin >> 16;
    std::array<int, 17 * 17> z;
    // Sample the closed footprint. The last row and column may be
    // exposed borders with no adjacent page.
    const auto height = [&](unsigned u, unsigned v) {
        const unsigned cx = (u - unsigned(u == ox + 16 * step)) >> 5;
        const unsigned cy = (v - unsigned(v == oy + 16 * step)) >> 5;
        const unsigned id = cells[cy * 256 + cx];
        if (id >= data.pages.size()) throw std::runtime_error("Incomplete terrain cluster");
        return data.pages[id].samples[(v - cy * 32) * 33 + u - cx * 32].height;
    };
    const world::LandSample* first = nullptr;
    if (level <= 2) {
        const unsigned id = cells[(oy >> 5) * 256 + (ox >> 5)];
        if (id >= data.pages.size()) throw std::runtime_error("Incomplete terrain cluster");
        first = data.pages[id].samples.data() + (oy & 31) * 33 + (ox & 31);
        for (unsigned y = 0; y <= 16; ++y)
            for (unsigned x = 0; x <= 16; ++x)
                z[y * 17 + x] = first[(y * 33 + x) * step].height;
    } else {
        for (unsigned y = 0; y <= 16; ++y)
            for (unsigned x = 0; x <= 16; ++x)
                z[y * 17 + x] = height(ox + x * step, oy + y * step);
    }
    // VSTerrain only moves odd vertices toward even vertices of this
    // same 9x9 grid. Include both ends of each morph and every shared
    // edge, even the high edge where the next page may be absent.
    const auto bounds = [&](unsigned start, unsigned stride) {
        unsigned lo = 65535, hi = 0;
        for (unsigned y = 0; y <= 8; ++y) for (unsigned x = 0; x <= 8; ++x) {
            const unsigned h = z[start + (y * 17 + x) * stride];
            lo = std::min(lo, h);
            hi = std::max(hi, h);
        }
        return lo | (hi << 16);
    };
    node.heights = bounds(0, 2);
    if (children)
        for (unsigned q = 0; q < 4; ++q)
            (*children)[q] = bounds((q & 1) * 8 + (q >> 1) * 8 * 17, 1);

    int worst = 0;
    const auto check = [&](int i, int offset) {
        // Each endpoint has even coordinates. Keep the interpolated
        // height doubled here to avoid rounding a half code.
        const int mid = z[i - offset] + z[i + offset];
        worst = std::max(worst, std::abs(2 * z[i] - mid));
        z[i] = mid;
    };
    // The three disjoint sets are horizontal edge midpoints, vertical
    // edge midpoints and diagonal midpoints. Skip all retained samples.
    for (int y = 0; y <= 16; y += 2)
        for (int x = 1; x < 16; x += 2) check(y * 17 + x, 1);
    for (int y = 1; y < 16; y += 2) {
        for (int x = 0; x <= 16; x += 2) check(y * 17 + x, 17);
        for (int x = 1; x < 16; x += 2) check(y * 17 + x, 18);
    }
    const auto& thresholds = level == 1 ? FineThresholds : CoarseThresholds;
    if (level > 1 && worst < thresholds.back() * int(step)) {
        // Check a second level of discarded samples. Every fine edge
        // lies in one coarse triangle. Interpolate at the two endpoints
        // first, then take their midpoint. The SW-NE diagonal is the same
        // at both scales, so this also works on diagonal edges.
        for (unsigned y = 0; y <= 16; y += 2)
            for (unsigned x = 0; x <= 16; x += 2) z[y * 17 + x] *= 2;
        const auto refine = [&](auto sample) {
            int twice = 2 * worst;
            for (unsigned y = 0; y <= 32; ++y) {
                const unsigned firstColumn = 1 - (y & 1);
                for (unsigned x = firstColumn; x <= 32; x += 1 + firstColumn) {
                    const unsigned i = (y / 2) * 17 + x / 2;
                    const unsigned j = i + (y & 1) * 17 + (x & 1);
                    twice = std::max(twice, std::abs(4 * sample(x, y) - z[i] - z[j]));
                }
            }
            return twice / 2;
        };
        if (first) {
            worst = refine([&](unsigned x, unsigned y) { return first[y * 33 + x].height; });
        } else {
            const unsigned stride = step / 2;
            worst = refine([&](unsigned x, unsigned y) { return height(ox + x * stride, oy + y * stride); });
        }
    }
    std::uint8_t rating = 0;
    for (const int threshold : thresholds) {
        if (worst < threshold * int(step)) break;
        ++rating;
    }
    return rating;
}

// Input has already passed LoadVirtualTerrain's hierarchy check. Compute
// each decision once, and copy the same decision into all four children.
// Along a common edge the earlier merge always wins. An absent parent
// never merges, so only the other parent can impose an earlier merge.
inline SelectionData DrawClusters(const world::VirtualTerrain& data, std::span<const unsigned> cells) {
    SelectionData result;
    auto& nodes = result.nodes;
    nodes = data.clusters;
    result.children.resize(data.pages.size() * 4);
    result.detailedPages.resize(data.pages.size());
    size_t previous = 0, start = 0;
    std::uint8_t ceiling = std::uint8_t(RangeCells.size());
    for (unsigned level = 1; start < nodes.size(); ++level) {
        if (level >= world::TerrainLevelCount || (nodes[start].flags & 255) != level)
            throw std::runtime_error("Invalid terrain level order");
        const unsigned shift = level + 3;
        const unsigned side = (8192u >> shift) + 2; // one high sentinel on every side
        std::vector<std::uint8_t> ratings(size_t(side) * side, ceiling);
        const auto index = [=](const world::TerrainCluster& n) {
            return (1 + ((n.origin >> 16) >> shift)) * side + 1 + ((n.origin & 65535) >> shift);
        };
        size_t end = start;
        for (; end < nodes.size() && (nodes[end].flags & 255) == level; ++end) {
            auto& n = nodes[end];
            const auto rating = PrepareNode(data, cells, n, level == 1 ? &result.children.at(end) : nullptr);
            ratings[index(n)] = std::min(rating, ceiling);
            if (level == 1) {
                auto& page = result.detailedPages[end / 4];
                page = std::max(page, rating);
            }
        }
        if (level == 1) {
            // Choose one ceiling at load time. Dropping the longest range
            // can preserve the next one on densely modified terrain.
            while (ceiling > 1 && !FitsPagePool(data.pages, result.detailedPages)) {
                --ceiling;
                for (auto& r : result.detailedPages) r = std::min(r, ceiling);
                for (auto& r : ratings) r = std::min(r, ceiling);
            }
        }
        // A finer child touches its parent and two of the parent's
        // neighbours. Keep each within one band of the child. Iterate
        // bottom up so an elevated parent protects its own neighbours.
        // The diagonal only touches an even, stationary corner.
        for (size_t i = previous; i < start; ++i) {
            const auto rating = nodes[i].flags >> RatingShift;
            if (rating < 2) continue;
            const auto guard = std::uint8_t(rating - 1);
            const auto& child = data.clusters[i]; // Original, unpacked XY.
            const auto p = index(child), xy = child.origin;
            const unsigned half = 1u << (shift - 1);
            const auto protect = [&](unsigned q) { ratings[q] = std::max(ratings[q], guard); };
            protect(p);
            protect((xy & half) ? p + 1 : p - 1);
            protect(((xy >> 16) & half) ? p + side : p - side);
        }
        for (size_t i = previous; i < end; ++i) {
            const unsigned p = index(data.clusters[i]);
            const unsigned r = ratings[p];
            if (!r) continue;
            auto& node = nodes[i];
            const auto edge = [&](unsigned q) { return std::min(r, unsigned(ratings[q])); };
            if (i < start) {
                const unsigned parent = r | (edge(p-1) << 3) | (edge(p+1) << 6) |
                                        (edge(p-side) << 9) | (edge(p+side) << 12);
                node.flags |= parent << ParentShift;
            } else {
                node.flags |= r << RatingShift;
                if (level == 1) {
                    node.origin |= edge(p-1) | (edge(p+1) << 13) |
                                   (edge(p-side) << 16) | (edge(p+side) << 29);
                }
            }
        }
        previous = start;
        start = end;
    }
    return result;
}
} // namespace snan::viewer::terrain
