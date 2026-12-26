#include "ActiveCellMask.h"

namespace snan::skse {
int ActiveCellMask::BitIndex(int x, int y) {
    constexpr int half = side / 2;
    if (x < -half || x >= half || y < -half || y >= half)
        return -1;
    return (y + half) * side + x + half;
}
void ActiveCellMask::Reset(std::uint32_t id, float centerX, float centerY, unsigned gridLength) {
    cellVisibleBitmask.fill(UINT32_MAX);
    worldspaceFormId = id;
    gridCenterX = centerX;
    gridCenterY = centerY;
    loadedHalfExtentUnits = static_cast<float>(gridLength) * 2048.0f;
    excludedCount = 0;
}
void ActiveCellMask::Exclude(int x, int y) {
    const auto i = BitIndex(x, y);
    if (i < 0)
        return;
    auto& word = cellVisibleBitmask[i / 32];
    const auto bit = 1u << (i % 32);
    if (word & bit) {
        word &= ~bit;
        ++excludedCount;
    }
}
void ActiveCellMask::ExcludeGrid(int x, int y, unsigned length) {
    if (!length || length > side) return;
    const auto half = static_cast<int>(length / 2);
    for (int dy = -half; dy <= half; ++dy)
        for (int dx = -half; dx <= half; ++dx)
            Exclude(x + dx, y + dy);
}
bool ActiveCellMask::IsVisible(int x, int y) const {
    const auto i = BitIndex(x, y);
    return i < 0 || (cellVisibleBitmask[i / 32] & (1u << (i % 32))) != 0;
}
} // namespace snan::skse
