#pragma once
#include "LandSurface.h"
#include <array>
#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

namespace snan::world {
// A node is an 8 x 8 quad patch. Level 1 covers half a cell. The four
// level-0 children are implicit, with their full-resolution page streamed
// only for a bounded neighbourhood of the eye and the active grid.
inline constexpr unsigned TerrainPatchQuads = 8;
inline constexpr int TerrainCellBias = 128;
inline constexpr int TerrainCells = TerrainCellBias * 2;
inline constexpr unsigned TerrainLevelCount = 11; // 1024 x 1024 leaves.
struct TerrainCluster {
    std::uint32_t origin; // unsigned 128-unit lattice x | y << 16, biased by 4096
    std::uint32_t flags;  // low byte = level, upper bits = morph eligibility
    std::uint32_t heights; // minimum code | maximum code << 16, including children
    static constexpr unsigned Parent = 256, West = 512, East = 1024, South = 2048, North = 4096;
    bool operator==(const TerrainCluster&) const = default;
};
struct TerrainPage {
    std::int32_t x, y;
    std::array<LandSample, 33 * 33> samples;
    bool operator==(const TerrainPage&) const = default;
};
struct VirtualTerrain {
    std::uint32_t world{};
    std::uint64_t order{};
    std::vector<TerrainPage> pages;
    std::vector<TerrainCluster> clusters;
    bool operator==(const VirtualTerrain&) const = default;
};

// The render thread needs the reconciled CELL border after upload, even
// if a fine page is not resident. Store every corner exactly once.
struct TerrainPerimeter {
    std::int32_t x, y;
    explicit TerrainPerimeter(const TerrainPage& page) noexcept;
    // Return the invalid height code for points off the border.
    [[nodiscard]] std::uint16_t Height(unsigned u, unsigned v) const noexcept;
private:
    std::array<std::uint16_t, 33> south_, north_;
    std::array<std::uint16_t, 31> west_, east_;
};

// The reconciled mesh is watertight. The game's per-cell LAND can retain
// a different source height at the same lattice point.
struct NativeTerrainHeight {
    std::uint32_t page;
    std::uint16_t sample, height;
    bool operator==(const NativeTerrainHeight&) const = default;
};
static_assert(sizeof(NativeTerrainHeight) == 8);

struct TerrainStitch {
    std::uint32_t origin; // Same biased lattice as TerrainCluster.
    std::uint32_t side;   // West, east, south, north. Always runs in +Y or +X.
    std::uint32_t native, distant; // Start | end << 16, in LAND codes.
    bool operator==(const TerrainStitch&) const = default;
};
static_assert(sizeof(TerrainStitch) == 16);
struct TerrainStitches {
    static constexpr unsigned Capacity = 4 * 5 * 32;
    std::array<TerrainStitch, Capacity> segments;
    LandCoord center{};
    unsigned count{};
};

// A short-lived, copied perimeter, gathered while each native cell is
// locked. Keep both samples at every quadrant join. Only stitch a difference
// if it exactly matches this cell's original, independently cooked height.
class TerrainBoundary {
public:
    explicit TerrainBoundary(LandCoord grid) noexcept : center_(grid) {}
    [[nodiscard]] LandCoord Center() const noexcept { return center_; }
    // Live LAND heights are relative to the cell's vertical midpoint.
    [[nodiscard]] bool AddCell(LandCoord cell, const float (&heights)[4][289], float originZ) noexcept;
    [[nodiscard]] bool Complete() const noexcept { return cells_ == (1u << 25) - 1u; }
    // West, east, south, north. Retain both samples at each quadrant boundary.
    [[nodiscard]] auto EdgeSamples() const noexcept { return std::span{edges_}; }
    [[nodiscard]] bool Matches(std::span<const TerrainPerimeter> pages, std::span<const std::uint32_t> indices,
                               float& maxError, std::span<const NativeTerrainHeight> native = {},
                               TerrainStitches* stitches = nullptr) const noexcept;
private:
    LandCoord center_;
    std::uint32_t cells_{};
    std::array<std::array<float, 34>, 20> edges_{};
};

// Visible WRLD default land can cover unpainted CELLs. Keep the separate
// LAND surface and legacy shadow inputs sparse.
struct DefaultTerrainDomain {
    LandCoord begin, end;
    std::uint16_t height;
    [[nodiscard]] size_t Size() const noexcept {
        return size_t(end.first - begin.first) * size_t(end.second - begin.second);
    }
    [[nodiscard]] bool Contains(LandCoord p) const noexcept {
        return p.first >= begin.first && p.first < end.first && p.second >= begin.second && p.second < end.second;
    }
};
[[nodiscard]] std::optional<DefaultTerrainDomain> TerrainDefaults(const LandSurface& land) noexcept;
VirtualTerrain BuildVirtualTerrain(const LandSurface& land, std::uint32_t world, std::uint64_t order);
void SaveVirtualTerrain(const std::filesystem::path& path, const VirtualTerrain& terrain, unsigned threads = 1);
// Standalone inspection may omit both identity fields. A game load must
// supply the exact world and order of the active scene, including order zero.
VirtualTerrain LoadVirtualTerrain(const std::filesystem::path& path, std::uint32_t world = 0, std::uint64_t order = 0);
} // namespace snan::world
