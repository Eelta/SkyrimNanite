#pragma once
#include "RuntimeBackend.h"
#include "world/VirtualTerrain.h"
#include <optional>

namespace RE {
class BSShaderAccumulator;
class GridCellArray;
class NiNode;
class TESWorldSpace;
}

namespace snan::skse::terrain {
// Active only when requested at startup. Main-view visibility and
// rendering share one grid chosen before scene traversal.
void Install();
bool Installed() noexcept;
void Begin(std::uint64_t frame, RE::TESWorldSpace* world, RE::GridCellArray* grid,
           const RE::NiNode* root, IRuntimeNaniteBackend& backend, bool eligible);
std::optional<world::LandCoord> Selected(std::uint64_t frame, const RE::BSShaderAccumulator* accumulator) noexcept;
void End(RE::BSShaderAccumulator* accumulator, bool success) noexcept;
void Close() noexcept;
void Reset() noexcept;
} // namespace snan::skse::terrain
