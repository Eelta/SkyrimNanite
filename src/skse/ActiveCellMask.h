#pragma once
#include <array>
#include <cstdint>

namespace snan::skse {
struct ActiveCellMask {
    // Row-major, x changes fastest. Coordinates outside this window remain visible.
    static constexpr int side = 256;
    std::array<std::uint32_t, side * side / 32> cellVisibleBitmask{};
    std::uint32_t worldspaceFormId{}, excludedCount{};
    float gridCenterX{}, gridCenterY{}, loadedHalfExtentUnits{}; // all in world units
    ActiveCellMask() {
        Reset(0);
    }
    void Reset(std::uint32_t id, float centerX = 0, float centerY = 0, unsigned gridLength = 0);
    static int BitIndex(int x, int y); // -1 outside the window
    void Exclude(int x, int y);
    void ExcludeGrid(int x, int y, unsigned length);
    bool IsVisible(int x, int y) const;
};
} // namespace snan::skse
