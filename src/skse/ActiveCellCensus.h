#pragma once
#include "ActiveCellProbe.h"
#include "ActiveCellOwners.h"
#include "ActiveTrial.h"
#include <cstdint>

namespace RE {
class BSRenderPass;
class GridCellArray;
class TESObjectREFR;
class TESWorldSpace;
}

namespace snan::skse { struct SkyrimFrameSnapshot; }
namespace snan::skse::census {
// Numeric attachment cache for the separate, explicitly armed trial.
bool GridSnapshot(activecell::OwnerIndex& owners, RE::TESWorldSpace& world, RE::GridCellArray& grid,
                  const activecell::Plan& plan, activecell::Counts& counts, bool active);
bool StillAttached(const activecell::GridIdentity& identity, const activecell::Placement& value,
                   RE::TESObjectREFR* current);
activecell::Owner CheckStatic(RE::BSRenderPass& pass, const activecell::Placement& value) noexcept;

// Render thread only. One snapshot per sampled frame, never used for draw suppression.
void Begin(RE::TESWorldSpace& world, RE::GridCellArray& grid, std::uint64_t frame,
           ID3D11DeviceContext* context, bool reference);
activecell::Owner Observe(RE::BSRenderPass& pass, bool alphaTest, unsigned mode);
void End();
bool CaptureRequested();
void Capture(SkyrimFrameSnapshot& frame);
inline thread_local bool sampling{};
} // namespace snan::skse::census
