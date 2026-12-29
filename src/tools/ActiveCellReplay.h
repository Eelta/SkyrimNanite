#pragma once
#include "viewer/SceneBuilder.h"
#include "world/WorldCacheFormat.h"
#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace snan::active {
// Only the first 65536 bits describe cells. Any following parent words belong to another domain.
inline std::pair<int, int> LoadedCenter(std::span<const std::uint32_t> mask) {
    if (mask.size() < viewer::kCellMaskWords) throw std::runtime_error("Missing active cell mask");
    int left = 128, right = -129, bottom = 128, top = -129, cells = 0;
    for (int y = -128; y < 128; ++y) {
        for (int x = -128; x < 128; ++x) {
            const auto i = viewer::CellGridIndex(x, y);
            if ((mask[i / 32] >> (i % 32)) & 1u) continue;
            left = std::min(left, x);
            right = std::max(right, x);
            bottom = std::min(bottom, y);
            top = std::max(top, y);
            ++cells;
        }
    }
    if (cells != 25 || right - left != 4 || top - bottom != 4)
        throw std::runtime_error("Expected one complete loaded 5x5 grid");
    return {left + 2, bottom + 2};
}

// Offline evidence gate only. SWLD and the cooked material cannot certify runtime eligibility.
inline bool Candidate(const world::WorldInstance& r, std::string_view path, const viewer::SceneInstance& i,
                      const SnanAsset& asset, int x, int y) {
    if (r.type != world::FormType::Static || !r.formId || r.formId != i.formId || r.enableParentFormId ||
        r.enableParentFlags || (r.flags & (0x20 | 0x400 | 0x800 | 0x10000)) ||
        r.cellX != i.cellX || r.cellY != i.cellY || std::abs(r.cellX - x) > 2 || std::abs(r.cellY - y) > 2 ||
        i.cellIndex != viewer::CellGridIndex(r.cellX, r.cellY) || i.condition || i.treePlacement || i.questTree ||
        i.spin.Active() || i.emittanceIndex || i.snow.x || i.snow.y ||
        !(path.starts_with("meshes\\landscape\\") && (path.contains("rock") || path.contains("cliff"))) ||
        path.contains("lod") || path.contains("snow") || path.contains("ice") || path.contains("anim"))
        return false;
    return !asset.materials.empty() && std::ranges::all_of(asset.materials, [](const auto& m) {
        // NifLoader also sets the two broad hints for OWN_EMIT with a black tint.
        // Keep rejecting actual OwnEmit/ExternalGlow and per-instance snow above.
        const auto hints = m.flags & ~kMaterialFlagVertexColor;
        return (!hints || hints == (kMaterialFlagEmissive | kMaterialFlagSnow)) &&
               m.baseColor[3] == 1.f && !m.diffusePath.empty() && !m.normalPath.empty() &&
               m.envMapPath.empty() && m.maskOrGlowPath.empty();
    });
}
} // namespace snan::active
