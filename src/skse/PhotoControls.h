#pragma once
#include "Config.h"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>

namespace snan::skse { struct ActiveCellMask; }

namespace snan::skse::photo {
// Only value copies cross from the framework's UI into the game render hook.
enum class Command : unsigned {
    None, ToggleRenderer, ToggleGeometry, ToggleNeedles, ToggleSources, ToggleDetail, ToggleHandoff, Capture
};
struct Requests {
    Requests(Command op = Command::None) noexcept : command(op) {}
    Command command;
    std::optional<int> handoffMode, nativeDetailBoost;
};
[[nodiscard]] std::uint8_t NormalizeGridLength(unsigned gridLength) noexcept;
[[nodiscard]] std::uint8_t HandoffMaxStep(std::uint8_t gridLength) noexcept;
[[nodiscard]] std::uint8_t HandoffKeepGrid(std::uint8_t mode, std::uint8_t gridLength) noexcept;
void FormatHandoffLabel(std::uint8_t mode, std::uint8_t gridLength, char* out, std::size_t outSize) noexcept;
[[nodiscard]] bool ShouldSuppressHandoffRenderMode(std::uint32_t renderMode) noexcept;
[[nodiscard]] bool OverrideCell(std::uint8_t mode, std::uint8_t gridLength, int dx, int dy) noexcept;
using Cell = std::pair<int, int>;
[[nodiscard]] std::optional<Cell> HandoffCenter(std::uint8_t mode, std::uint8_t gridLength, Cell loadedCenter,
                                                float playerX, float playerY) noexcept;
[[nodiscard]] std::optional<Cell> SwitchedCell(float x, float y, const ActiveCellMask& real,
                                              const ActiveCellMask& overrideMask) noexcept;
[[nodiscard]] bool OverridePersistentRef(std::uint8_t mode, float x, float y, int centerX, int centerY,
                                         int gridLength) noexcept;
enum class TextureState : unsigned { Off, Loading, Ready, Failed };
struct TextureStatus {
    TextureState state{};
    unsigned loaded{}, requested{}, mib{};
    char error[112]{};
};
struct Snapshot {
    bool enabled{}, exterior{}, active{}, available{}, full{}, finer{}, busy{}, locked{};
    bool sources{}, detailed{};
    std::uint8_t loadedGridLength{5};
    std::uint8_t handoffMode{}, nativeDetailBoost{};
    unsigned overriddenCells{}, suppressedGeometries{};
    float configuredErrorPx{};
    [[nodiscard]] float AdaptiveErrorPx() const noexcept {
        return detailed && !full && configuredErrorPx > 1.f ? 1.f : configuredErrorPx;
    }
    TextureStatus textures{};
    unsigned batches{}, saved{};
    char message[160]{};
};
Snapshot Read() noexcept;
void Request(Command command) noexcept;
void SetHandoffMode(int mode) noexcept;
void SetNativeDetailBoost(int percent) noexcept;
Requests Consume() noexcept;
void Publish(const Snapshot& status) noexcept;
bool Locked(const Config& settings) noexcept;
[[nodiscard]] bool FreezeOnLoad(const Config& settings) noexcept;

// Synchronous result of one guarded main pass. Capture failures never abort drawing.
struct CaptureResult {
    bool saved{};
    char message[160]{};
    void Set(bool success, const char* detail) noexcept;
};

// Only the frame hook owns these borrowed setting values. A drag always
// interpolates from the initial values, including after reversing direction.
class NativeDetailBoost {
    struct Fade {
        const char* key;
        float target;
        float* value{};
        float original{};
    };
    Fade fades_[11]{
        {"fMeshLODLevel1FadeDist:Display", 45000.f},
        {"fMeshLODLevel2FadeDist:Display", 65536.f},
        {"fMeshLODLevel1FadeTreeDistance:Display", 45000.f},
        {"fMeshLODLevel2FadeTreeDistance:Display", 65536.f},
        {"fTreesMidLODSwitchDist:Display", 65536.f},
        {"fLODFadeOutMultObjects:LOD", 100.f},
        {"fLODFadeOutMultItems:LOD", 100.f},
        {"fLODFadeOutMultActors:LOD", 100.f},
        {"fGrassMaxStartFadeDistance:Grass", 32768.f},
        {"fGrassStartFadeDistance:Grass", 32768.f},
        {"fTreeLoadDistance:TerrainManager", 100000.f},
    };
    std::uint32_t* trees_{};
    std::uint32_t originalTrees_{};
    std::uint8_t applied_{};
    void SetPercent(std::uint8_t percent) noexcept;

  public:
    template <class Lookup> void Apply(std::uint8_t percent, Lookup find) {
        if (percent == applied_) return;
        if (!percent) return Restore();
        if (!applied_) {
            for (auto& fade : fades_) {
                if (auto* setting = find(fade.key)) {
                    fade.value = &setting->data.f;
                    fade.original = *fade.value;
                }
            }
            if (auto* setting = find("uiMaxSkinnedTreesToRender:Trees")) {
                trees_ = &setting->data.u;
                originalTrees_ = *trees_;
            }
        }
        SetPercent(percent);
    }
    void Restore() noexcept;
};

// Owned by the game hook. Never serialized to the INI or the save.
struct Session {
    Snapshot state{};
    std::uint8_t lastActiveHandoffMode{};
    NativeDetailBoost nativeDetail;
    CaptureResult result{};
    std::uint64_t lastCaptureMs{};
    bool recording{};
    Session() noexcept { ResetHandoff(); }
    void ResetHandoff() noexcept;
    void ResetComparison() noexcept;
    void Reset() noexcept;
    // Returns a transient HUD message, or nullptr. Consume an armed request
    // only on this frame. A missing pass may never record a different view.
    const char* Advance(Requests requests, const Config& settings, bool active, unsigned batches,
                        std::uint64_t nowMs, TextureStatus textures = {}, bool exterior = true,
                        std::uint8_t loadedGrid = 5) noexcept;
    CaptureResult* BeginCapture() noexcept;
};
} // namespace snan::skse::photo
