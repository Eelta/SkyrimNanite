#pragma once
#include "Startup.h"
#include "RasterStatus.h"
#include <d3d11.h>
#include <optional>
#include <string>
#include <vector>

namespace snan::skse {
// The player's settings window. It has an ImGui context of its own, takes the mouse and keyboard while it
// is open, and needs no other mod. Game thread only.
class SettingsPanel {
  public:
    struct Change {
        const char* section;
        const char* key;
        std::string value; // Empty goes back to the mod's own setting.
    };
    // Drags affect the next frame. Only released values reach the player's INI.
    struct Preview {
        std::optional<float> grassBrightness, debugSplit, debugSplitFeatherPx;
    };
    struct Result {
        std::vector<Change> changes;
        Preview preview;
        bool toggle{}, rebuild{}, keepBuild{}, reset{};
        std::optional<std::uint32_t> debugMode;
    };
    struct View {
        const Config& settings;
        const Startup& startup;
        bool ready{};       // The distance is on the graphics card
        bool rebuildAsked{};
        bool noiseFound{};  // There is an evened out noise to switch
        bool groundShadows{}; // As the game was started
        std::string stale;  // The build does not match the loaded game
        RasterStatus raster;
        std::string fallback; // Why the distance stays with the game although a build is there
    };
    // Once, before other mods read input. False if the game has no input devices yet.
    static bool ListenToInput();
    static bool Open();
    // Presses of these stay between the player and this mod. F9 alone would load the last quicksave.
    static void KeepKeys(const Hotkey& menu, const Hotkey& toggle);
    static void Toggle();
    static Result Draw(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11RenderTargetView* target, const View& view);
    static void Shutdown();
};
} // namespace snan::skse
