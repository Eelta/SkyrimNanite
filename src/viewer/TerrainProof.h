#pragma once
#include "viewer/VirtualTerrainPass.h"
#include <cmath>
#include <stdexcept>

namespace snan::viewer {
// Standalone, independent of the selector. Check the cut against the sparse
// LAND footprint, then compare actual GPU vertex positions on both sides of
// each shared edge. A paired fine edge must contain exact duplicates of all
// coarser positions, including the mid-edge corner of the neighbouring patch.
struct TerrainProof {
    std::uint64_t mixed{}, matched{}, gridSamples{}, covered{}, holes{}, extras{}, seams{}, badCoverage{};
    bool passed() const { return covered && matched && !holes && !extras && !seams && !badCoverage; }
};
inline TerrainProof CheckTerrainCoverage(const TerrainGrid& data, const TerrainView& view,
    std::span<const world::TerrainCluster> cut, std::span<const VirtualTerrainPass::Edges> edges,
    std::span<const float> depth, unsigned width, unsigned height) {
    if (edges.size() != cut.size() || !width || !height || depth.size() != size_t(width) * height ||
        !(view.auditHalfWidth > 0)) throw std::invalid_argument("Incomplete terrain audit");
    TerrainProof result;
    constexpr int side = 1024; // 4 full-resolution patches per CELL
    std::vector<int> owner(side * side, -1);
    std::vector<int> pages(256 * 256, -1);
    for (size_t i = 0; i < data.pages.size(); ++i) {
        const auto& p = data.pages[i];
        pages[(p.y + 128) * 256 + p.x + 128] = int(i);
    }
    const auto native = [&](int x, int y) {
        return view.grid && std::abs(x - 128 - view.grid->first) <= 2 && std::abs(y - 128 - view.grid->second) <= 2;
    };
    const auto expected = [&](int x, int y) {
        return x >= 0 && y >= 0 && x < 256 && y < 256 && pages[y * 256 + x] >= 0 && !native(x,y);
    };
    const auto origin = [](const world::TerrainCluster& n, int axis) {
        return int((n.origin >> (16 * axis)) & 65535);
    };
    for (size_t i = 0; i < cut.size(); ++i) {
        const auto& n = cut[i];
        const int x = origin(n,0) / 8, y = origin(n,1) / 8;
        if ((n.flags & 255) >= world::TerrainLevelCount) throw std::runtime_error("Invalid terrain LOD");
        const int cells = 1 << (n.flags & 255);
        if (x + cells > side || y + cells > side || origin(n,0) % (8 * cells) || origin(n,1) % (8 * cells))
            throw std::runtime_error("Misaligned terrain patch");
        for (int v = y; v < y + cells; ++v) for (int u = x; u < x + cells; ++u) {
            auto& id = owner[v * side + u];
            if (id != -1) ++result.badCoverage;
            id = int(i);
        }
    }
    for (int y = 0; y < side; ++y) for (int x = 0; x < side; ++x)
        if ((owner[y * side + x] != -1) != expected(x / 4, y / 4)) ++result.badCoverage;
    for (size_t i = 0; i < cut.size(); ++i) {
        const auto& n = cut[i];
        const int step = 1 << (n.flags & 255);
        for (int edge = 0; edge < 4; ++edge) {
            const int axis = edge / 2, along = 1 - axis;
            const int outward = (edge & 1) ? step : -1;
            const int x = origin(n,0) / 8 + (axis == 0 ? outward : 0);
            const int y = origin(n,1) / 8 + (axis == 1 ? outward : 0);
            if (x < 0 || y < 0 || x >= side || y >= side) continue;
            const int neighbour = owner[y * side + x];
            if (neighbour < 0) {
                if (!native(x / 4, y / 4)) continue;
                if (step != 1) { ++result.seams; continue; }
                const int cx = origin(n,0) / 32, cy = origin(n,1) / 32;
                const auto index = pages[cy * 256 + cx];
                if (index < 0) { ++result.seams; continue; }
                for (int k = 0; k < 9; ++k) {
                    const int u = origin(n,0) + (axis == 0 ? (edge & 1) * 8 : k);
                    const int v = origin(n,1) + (axis == 1 ? (edge & 1) * 8 : k);
                    const auto h = data.pages[index].Height(u - cx * 32, v - cy * 32);
                    const auto& a = edges[i][edge * 9 + k];
                    if (a.x != float((u - 4096) * 128) || a.y != float((v - 4096) * 128) ||
                        !h || a.z != float((int(h) - 32768) * 2)) ++result.seams;
                    ++result.gridSamples;
                }
                continue;
            }
            const auto& other = cut[neighbour];
            const int otherStep = 1 << (other.flags & 255);
            if (otherStep < step || (otherStep == step && neighbour < int(i))) continue;
            if (otherStep > 2 * step) { ++result.seams; continue; }
            if (otherStep > step) ++result.mixed;
            for (int k = 0; k < 9; ++k) {
                const int j = (origin(n,along) + k * step - origin(other,along)) / otherStep;
                if (j < 0 || j > 8) { ++result.seams; continue; }
                const auto& a = edges[i][edge * 9 + k];
                const auto& b = edges[neighbour][(edge ^ 1) * 9 + j];
                if (a.x != b.x || a.y != b.y || a.z != b.z || !std::isfinite(a.z)) ++result.seams;
                ++result.matched;
            }
        }
    }
    // Pixels are checked from the independently known orthographic world
    // rectangle. Missing input cells and the native square are expected sky.
    const double units = double(view.auditHalfWidth) * 2.0 / width;
    for (unsigned y = 0; y < height; ++y) {
        const int cy = int(std::floor((view.auditCenter.y + (height * .5 - y - .5) * units) / 4096.)) + 128;
        for (unsigned x = 0; x < width; ++x) {
            const int cx = int(std::floor((view.auditCenter.x + (x + .5 - width * .5) * units) / 4096.)) + 128;
            const bool drawn = depth[size_t(y) * width + x] > 0;
            if (drawn) ++result.covered;
            if (expected(cx,cy)) result.holes += !drawn;
            else result.extras += drawn;
        }
    }
    return result;
}
} // namespace snan::viewer
