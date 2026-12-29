#pragma once

#include "ActiveCellProbe.h"
#include "ActiveCellOwners.h"
#include <cstdint>

namespace RE {
class GridCellArray;
class TESWorldSpace;
}

namespace snan::active { struct View; }
namespace snan::skse::activecell {
struct Bindings;
struct FrameOutputs;
struct Geometry;
struct SurveyProjection;

// Check the same render site and live state as the paired capture.
bool SubmissionAvailable() noexcept;
bool EstimateView(active::View& view, const Scope& draw, float width, float height);
bool ValidateOpaque(Bindings& bindings, Geometry& geometry, active::View& view, ID3D11DeviceContext& ctx,
                    const Scope& draw, unsigned count, unsigned start, int base, FrameOutputs& outputs,
                    SurveyProjection* survey);

namespace experiment {
// Trivial TLS for the setup hook. It never touches the owning session or
// the D3D context on a miss. Under the live shader a hint can only keep
// the native call, never authorize a replacement.
struct Filter {
    NativeHints<> native;
    std::uint64_t pose{1};
    std::uint64_t frame{}, movingFrame{};
    unsigned bypassed{}, deferred{};

    // A missing or restricted material can recover while the camera is
    // stationary. Retrying permits inspection only, never a replacement.
    void RejectSource(std::uintptr_t shape, std::uint32_t technique) noexcept {
        native.RetrySource(shape, technique, pose, frame);
    }

    bool Candidate(std::uintptr_t shape, std::uint32_t technique) noexcept {
        if (!shape || (technique & 0xff) != 0x2e) return false;
        const auto decision = native.Lookup(shape, technique, pose, movingFrame, frame);
        if (decision == HintDecision::Inspect) return true;
        deferred += decision == HintDecision::Deferred;
        ++bypassed;
        return false;
    }
};
inline thread_local Filter* evaluating{};
bool Begin(RE::TESWorldSpace& world, RE::GridCellArray& grid, ID3D11DeviceContext* context,
           std::uint64_t frame) noexcept;
void End() noexcept;
void Cancel() noexcept;
bool Submit(ID3D11DeviceContext& ctx, Scope& draw, unsigned count, unsigned start, int base) noexcept;
} // namespace experiment
} // namespace snan::skse::activecell
