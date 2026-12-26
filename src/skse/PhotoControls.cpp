#include "PhotoControls.h"
#include "ActiveCellMask.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <utility>

namespace snan::skse::photo {
namespace {
Requests pending;
std::mutex gate;
Snapshot published;
}
void Request(Command cmd) noexcept {
    const std::lock_guard lock(gate);
    if (pending.command == Command::None) pending.command = cmd;
}
// Keep the last value of each slider independently, even during a hotkey press.
void SetHandoffMode(int mode) noexcept {
    const std::lock_guard lock(gate);
    pending.handoffMode = mode;
}
void SetNativeDetailBoost(int percent) noexcept {
    const std::lock_guard lock(gate);
    pending.nativeDetailBoost = percent;
}
Requests Consume() noexcept {
    const std::lock_guard lock(gate);
    return std::exchange(pending, {});
}
Snapshot Read() noexcept {
    const std::lock_guard lock(gate);
    return published;
}
void Publish(const Snapshot& state) noexcept {
    const std::lock_guard lock(gate);
    published = state;
}
bool Locked(const Config& c) noexcept {
    return c.benchmarkReferenceOnly || c.benchmarkRun || c.traversalRun || c.debugMode ||
           c.forceVanillaLODSuppression || c.ribbonProbe != RibbonProbe::Off ||
           c.captureFrame || c.captureImageStages != ImageTraceMode::Off;
}
bool FreezeOnLoad(const Config& c) noexcept {
    return c.enabled && c.freezeHandoffOnLoad && !Locked(c);
}
std::uint8_t NormalizeGridLength(unsigned gridLength) noexcept {
    return static_cast<std::uint8_t>(gridLength ? std::min(gridLength, 255u) : 5u);
}
std::uint8_t HandoffMaxStep(std::uint8_t gridLength) noexcept {
    // Each step removes a ring. The last step also hands off the center cell.
    return static_cast<std::uint8_t>(NormalizeGridLength(gridLength) / 2 + 1);
}
std::uint8_t HandoffKeepGrid(std::uint8_t mode, std::uint8_t gridLength) noexcept {
    const auto grid = NormalizeGridLength(gridLength);
    if (!mode) return grid;
    if (mode >= HandoffMaxStep(grid)) return 0;
    // For an even input the first override is the next smaller odd square.
    return static_cast<std::uint8_t>((grid | 1) - 2 * mode);
}
void FormatHandoffLabel(std::uint8_t mode, std::uint8_t gridLength, char* out, std::size_t outSize) noexcept {
    if (!out || !outSize) return;
    const unsigned keep = HandoffKeepGrid(mode, gridLength);
    if (!mode)
        std::snprintf(out, outSize, "Normal (%ux%u native)", keep, keep);
    else if (!keep)
        std::snprintf(out, outSize, "0x0 (Nanite everywhere)");
    else
        std::snprintf(out, outSize, "%ux%u native / outer Nanite", keep, keep);
}
bool ShouldSuppressHandoffRenderMode(std::uint32_t renderMode) noexcept {
    // The main depth prepass through kShadowMask can occlude Nanite before kNormal draws.
    return renderMode <= 0x0Cu;
}
bool OverrideCell(std::uint8_t mode, std::uint8_t gridLength, int dx, int dy) noexcept {
    if (!mode) return false;
    const auto keep = HandoffKeepGrid(mode, gridLength);
    if (!keep) return true;
    const int keepRadius = (keep - 1) / 2;
    return std::max(std::abs(dx), std::abs(dy)) > keepRadius;
}
static std::optional<Cell> ExteriorCell(float x, float y) noexcept {
    constexpr float bound = 32768.f * 4096.f;
    if (!(x >= -bound && x < bound && y >= -bound && y < bound)) return {};
    return Cell{static_cast<int>(std::floor(x / 4096.f)), static_cast<int>(std::floor(y / 4096.f))};
}
std::optional<Cell> HandoffCenter(std::uint8_t mode, std::uint8_t gridLength, Cell loadedCenter,
                                  float playerX, float playerY) noexcept {
    const auto player = ExteriorCell(playerX, playerY);
    if (!player || !mode) return {};
    const int radius = NormalizeGridLength(gridLength) / 2;
    const int dx = player->first - loadedCenter.first, dy = player->second - loadedCenter.second;
    if (std::max(std::abs(dx), std::abs(dy)) > radius) return {};
    // Skyrim can retain its previous grid after a crossing. Keep the player
    // inside the native square without sliding that square off the loaded grid.
    const auto keep = HandoffKeepGrid(mode, gridLength);
    if (!keep) return loadedCenter; // Explicit 0x0 diagnostic.
    const int limit = radius - keep / 2;
    return Cell{loadedCenter.first + std::clamp(dx, -limit, limit),
                loadedCenter.second + std::clamp(dy, -limit, limit)};
}
std::optional<Cell> SwitchedCell(float x, float y, const ActiveCellMask& real,
                                const ActiveCellMask& overrideMask) noexcept {
    const auto cell = ExteriorCell(x, y);
    if (!cell || !real.worldspaceFormId || real.worldspaceFormId != overrideMask.worldspaceFormId ||
        real.IsVisible(cell->first, cell->second) || !overrideMask.IsVisible(cell->first, cell->second))
        return {};
    return cell;
}
bool OverridePersistentRef(std::uint8_t mode, float x, float y, int centerX, int centerY, int gridLength) noexcept {
    if (!std::isfinite(x) || !std::isfinite(y)) return false;
    // Match the scanner's floor for negative coordinates. Bound offsets before narrowing to int.
    const double dx = std::floor(static_cast<double>(x) / 4096.0) - centerX;
    const double dy = std::floor(static_cast<double>(y) / 4096.0) - centerY;
    return std::max(std::abs(dx), std::abs(dy)) <= gridLength &&
           OverrideCell(mode, NormalizeGridLength(gridLength > 0 ? static_cast<unsigned>(gridLength) : 0u),
                        static_cast<int>(dx), static_cast<int>(dy));
}
void NativeDetailBoost::SetPercent(std::uint8_t percent) noexcept {
    const float amount = percent / 100.f;
    for (auto& fade : fades_) {
        if (fade.value)
            *fade.value = fade.original + (std::max(fade.original, fade.target) - fade.original) * amount;
    }
    if (trees_) {
        const auto increase = std::max(originalTrees_, 4000u) - originalTrees_;
        *trees_ = originalTrees_ + (increase * percent + 50u) / 100u;
    }
    applied_ = percent;
}
void NativeDetailBoost::Restore() noexcept {
    if (!applied_) return;
    for (auto& fade : fades_) {
        if (fade.value) *fade.value = fade.original;
        fade.value = nullptr;
    }
    if (trees_) *trees_ = originalTrees_;
    trees_ = nullptr;
    applied_ = 0;
}
void CaptureResult::Set(bool success, const char* detail) noexcept {
    saved = success;
    std::snprintf(message, sizeof(message), "%s%.130s", success ? "Spot saved  " : "Spot failed  ", detail);
}
void Session::ResetHandoff() noexcept {
    state.handoffMode = 0;
    state.overriddenCells = state.suppressedGeometries = 0;
    const auto maxStep = HandoffMaxStep(state.loadedGridLength);
    lastActiveHandoffMode = maxStep > 1 ? static_cast<std::uint8_t>(maxStep - 1) : maxStep;
}
void Session::ResetComparison() noexcept {
    ResetHandoff();
    state.nativeDetailBoost = 0;
    nativeDetail.Restore();
}
void Session::Reset() noexcept {
    ResetComparison();
    state.full = state.finer = state.sources = state.detailed = false;
    state.textures = {};
    state.message[0] = 0;
}
const char* Session::Advance(Requests requests, const Config& c, bool active, unsigned batches,
                             std::uint64_t now, TextureStatus textures, bool exterior, std::uint8_t loadedGrid) noexcept {
    const auto command = requests.command;
    const char* notice = nullptr;
    auto say = [&](const char* text) {
        std::snprintf(state.message, sizeof(state.message), "%s", text);
        return state.message;
    };
    const bool wasActive = state.active && !state.locked;
    state.enabled = c.enabled;
    state.exterior = exterior || active;
    state.active = active && c.enabled;
    state.locked = Locked(c);
    state.loadedGridLength = NormalizeGridLength(loadedGrid);
    const auto maxStep = HandoffMaxStep(state.loadedGridLength);
    // The grid can first become available on the frame that activates the controls.
    if (!wasActive || !state.active || state.locked) ResetHandoff();
    if (state.active && !state.locked) {
        const int mode = requests.handoffMode.value_or(state.handoffMode);
        state.handoffMode = static_cast<std::uint8_t>(std::clamp<int>(mode, 0, maxStep));
        if (state.handoffMode) lastActiveHandoffMode = state.handoffMode;
    }
    if (!state.exterior || state.locked) {
        state.nativeDetailBoost = 0;
        nativeDetail.Restore();
    } else if (requests.nativeDetailBoost) {
        state.nativeDetailBoost = static_cast<std::uint8_t>(std::clamp(*requests.nativeDetailBoost, 0, 100));
        if (!state.nativeDetailBoost) nativeDetail.Restore();
    }
    state.configuredErrorPx = c.errorThresholdPx;
    if (state.locked || !state.active || !(state.configuredErrorPx > 1.f)) state.detailed = false;
    state.batches = state.active ? batches : 0;
    state.available = state.batches && c.distantRenderScale == 1.f && !state.locked;
    if (!state.available && state.full) {
        state.full = false;
        notice = say("Full geometry off");
    }
    if (!state.full) state.sources = false;
    const auto previous = state.textures.state;
    state.textures = state.sources ? textures : TextureStatus{};
    if (state.sources && textures.state == TextureState::Failed) {
        state.sources = false;
        notice = say(textures.error[0] ? textures.error : "Source textures unavailable. Atlas active.");
    } else if (state.sources && textures.state == TextureState::Ready && previous != TextureState::Ready) {
        notice = say(textures.loaded == textures.requested ? "Source textures ready" :
                     "Source textures ready with atlas fallbacks");
    }
    if ((state.locked || !state.enabled) && state.finer) {
        state.finer = false;
        if (!notice) state.message[0] = 0;
    }
    if (state.busy) {
        if (result.saved) ++state.saved;
        notice = say(result.message[0] ? result.message : "Spot skipped. No main view this frame.");
        state.busy = recording = false;
    }
    if (command == Command::None || command == Command::ToggleRenderer) return notice;
    if (state.locked) return say("Photo controls disabled during diagnostics");
    if (!state.enabled) return say("Enable SkyrimNanite first");
    if (!state.active) return say("Wait for SkyrimNanite in an active exterior");
    if (command == Command::ToggleHandoff) {
        lastActiveHandoffMode = std::clamp<std::uint8_t>(lastActiveHandoffMode, 1, maxStep);
        state.handoffMode = state.handoffMode ? 0 : lastActiveHandoffMode;
        FormatHandoffLabel(state.handoffMode, state.loadedGridLength, state.message, sizeof(state.message));
        return state.message;
    }
    if (command == Command::ToggleDetail) {
        if (state.full) return say("Return to adaptive detail first");
        if (!(state.configuredErrorPx > 1.f)) return say("Configured detail already uses one pixel or less");
        state.detailed = !state.detailed;
        state.message[0] = 0;
        return state.detailed ? "Adaptive detail at 1 pixel" : "Adaptive detail restored";
    }
    if (command == Command::ToggleNeedles) {
        state.finer = !state.finer;
        state.message[0] = 0;
        return state.finer ? "Finer needles on" : "Standard needles";
    }
    if (command == Command::ToggleGeometry || command == Command::ToggleSources) {
        if (!state.available)
            return say("Full geometry needs GeometryPoolMB=0 and DistantRenderScale=1 at world load");
        state.message[0] = 0;
        state.textures = {};
        if (command == Command::ToggleSources) {
            state.full = true;
            state.sources = !state.sources;
            if (state.sources && textures.state == TextureState::Ready) {
                state.textures = textures;
                return say(textures.loaded == textures.requested ? "Source textures on" :
                           "Source textures on with atlas fallbacks");
            }
            return state.sources ? "Loading source textures. Hold the view still." : "Full geometry with atlas textures";
        }
        state.full = !state.full;
        state.sources = false;
        return state.full ? "Full geometry on" : "Adaptive geometry on";
    }
    if (state.sources && state.textures.state != TextureState::Ready)
        return say("Wait for source textures before recording");
    if (lastCaptureMs && now - lastCaptureMs < 1000)
        return say("Wait a second between spots");
    lastCaptureMs = now;
    state.busy = true;
    state.message[0] = 0;
    result = {};
    return nullptr;
}
CaptureResult* Session::BeginCapture() noexcept {
    if (!state.busy || recording) return nullptr;
    recording = true;
    return &result;
}
} // namespace snan::skse::photo
