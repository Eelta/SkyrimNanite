#include "PCH.h"
#include "PhotoMenu.h"
#include "PhotoControls.h"
#include <bit>
#include <cstdarg>
#include <format>
#include <type_traits>

namespace snan::skse {
namespace {
// SMF owns the ImGui context and calls us inside its own window. Use only
// its exported C functions, never the standalone viewer's ImGui instance.
using RenderCallback = void(__stdcall*)();
struct Vec2 { float x, y; };
struct Menu {
    void (*addSection)(const char*, RenderCallback);
    void (*textWrappedV)(const char*, va_list);
    void (*separatorText)(const char*);
    void (*beginDisabled)(bool);
    void (*endDisabled)();
    bool (*checkbox)(const char*, bool*);
    bool (*button)(const char*, Vec2);
    bool (*sliderInt)(const char*, int*, int, int, const char*, int);
    void (*sameLine)(float, float);

    void Text(const char* format, ...) const {
        va_list args;
        va_start(args, format);
        textWrappedV(format, args);
        va_end(args);
    }

    void Toggle(const char* label, bool checked, photo::Command command, bool allowed) const {
        beginDisabled(!allowed);
        if (checkbox(label, &checked) && allowed)
            photo::Request(command);
        endDisabled();
    }
    bool Slider(const char* label, int& value, int maximum, const char* format) const {
        if (sliderInt) return sliderInt(label, &value, 0, maximum, format, 0);
        Text("%s", label);
        const int before = value;
        if (button(std::format("-##{}", label).c_str(), {}) && value > 0) --value;
        if (sameLine) sameLine(0, -1);
        Text(format, value);
        if (sameLine) sameLine(0, -1);
        if (button(std::format("+##{}", label).c_str(), {}) && value < maximum) ++value;
        return value != before;
    }
};
Menu ui{};

void __stdcall DrawPhotoMenu() {
    // This callback can run on a different thread from the game hooks.
    // Never hold a settings reference or mutate the renderer from here.
    using photo::Command;
    const auto s = photo::Read();
    const bool idle = !s.locked && !s.busy;
    if (s.active && s.full)
        ui.Text("Active  /  Full geometry  /  %u batches", s.batches);
    else if (s.active)
        ui.Text("Active  /  Adaptive detail  /  %.2f px", s.AdaptiveErrorPx());
    else
        ui.Text(s.enabled ? "Native LOD  /  Waiting for an active exterior" : "Native LOD  /  SkyrimNanite off");
    if (s.locked)
        ui.Text("Photo controls are unavailable during benchmarks and diagnostics.");
    ui.Toggle("Enable SkyrimNanite   Ctrl+Shift+F9", s.enabled, Command::ToggleRenderer, idle);

    ui.separatorText("Native vs Nanite comparison");
    const bool canHandoff = idle && s.active;
    ui.beginDisabled(!canHandoff);
    const int maxStep = photo::HandoffMaxStep(s.loadedGridLength);
    const int mode = s.handoffMode <= maxStep ? s.handoffMode : 0;
    int sliderPos = maxStep - mode;
    char label[48];
    photo::FormatHandoffLabel(static_cast<std::uint8_t>(maxStep - sliderPos), s.loadedGridLength, label, sizeof(label));
    if (ui.Slider("Nanite Handoff Grid", sliderPos, maxStep, label) && canHandoff)
        photo::SetHandoffMode(maxStep - sliderPos);
    ui.endDisabled();
    const unsigned loaded = s.loadedGridLength;
    ui.Text("Loaded grid: %ux%u. Ctrl+Shift+F1 toggles Normal <-> Override. "
            "%u cells overridden, %u native static geometries suppressed.",
            loaded, loaded, s.overriddenCells, s.suppressedGeometries);
    const bool canBoost = idle && s.exterior;
    ui.beginDisabled(!canBoost);
    int boost = s.nativeDetailBoost <= 100 ? s.nativeDetailBoost : 0;
    if (ui.Slider("Native active-grid detail boost", boost, 100, "%d%%") && canBoost)
        photo::SetNativeDetailBoost(boost);
    if (boost && ui.button("Reset##NativeDetailBoost", {}) && canBoost)
        photo::SetNativeDetailBoost(0);
    ui.endDisabled();
    ui.Text("Temporarily raises fade distances and the skinned-tree cap in the loaded grid (works with SkyrimNanite on or off). "
            "In memory only; never written to INI files or saves.");

    ui.separatorText("Distant objects");
    if (s.configuredErrorPx > 1.f) {
        ui.Toggle("Higher adaptive detail (1 px)   Ctrl+Shift+F2", s.detailed, Command::ToggleDetail, idle && s.active && !s.full);
        ui.Text("Keeps more detail in small trees and stonework. Only affects adaptive geometry.");
    }
    ui.Toggle("Full geometry   Ctrl+Shift+F7", s.full, Command::ToggleGeometry,
              idle && (s.full || (s.active && s.available)));
    if (s.available || s.full)
        ui.Text("Draws the original cached triangles in the main view. Expect a low frame rate.");
    else if (s.enabled)
        ui.Text("Wait for exterior world to load. Full geometry requires GeometryPoolMB=0 at world load.");
    ui.Toggle("Original textures (DDS)   Ctrl+Shift+F4", s.sources, Command::ToggleSources, idle && s.available);
    const bool loading = s.sources && s.textures.state != photo::TextureState::Ready;
    if (loading)
        ui.Text("Loading original DDS files for this view. Hold still. The atlas stays visible until ready.");
    else if (s.sources)
        ui.Text("Original DDS maps  %u / %u    %u MiB. Toggle to compare with the atlas.",
                s.textures.loaded, s.textures.requested, s.textures.mib);
    else
        ui.Text("Enables full geometry with SkyrimNanite lighting. Hold still until ready. Moving to another view releases the textures.");
    ui.Toggle("Finer needles   Ctrl+Shift+F3", s.finer, Command::ToggleNeedles, idle && s.active);
    ui.Text("Samples one finer texture level on leaves. Check for shimmer as you move.");

    ui.separatorText("Capture");
    const bool canRecord = idle && s.active && !loading;
    ui.beginDisabled(!canRecord);
    if (ui.button("Record spot   Ctrl+Shift+F11", {}) && canRecord)
        photo::Request(Command::Capture);
    ui.endDisabled();
    ui.Text(s.busy ? "Recording...   /   Saved %u" : "Spots saved this session   %u", s.saved);
    if (s.message[0])
        ui.Text("%.*s", static_cast<int>(sizeof(s.message)), s.message);
    ui.Text("Records replay data before post-processing. Close the menu and use your usual screenshot key for the final image.");
    ui.Text("For Skyrim's own lighting and materials, record an adaptive view in free camera mode. Keep the camera fixed, move the player closer and record again when the cells load. Use a disposable session.");
}
} // namespace

void RegisterPhotoMenu() noexcept try {
    static bool registered{};
    if (registered) return;
    const auto module = GetModuleHandleW(L"SKSEMenuFramework.dll");
    if (!module) {
        spdlog::info("[Photo] SKSE Menu Framework absent, hotkeys available");
        return;
    }
    auto bind = [module](auto& fn, const char* name) {
        fn = std::bit_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(module, name));
        return fn != nullptr;
    };
    if (!bind(ui.addSection, "AddSectionItem") || !bind(ui.textWrappedV, "igTextWrappedV") ||
        !bind(ui.separatorText, "igSeparatorText") || !bind(ui.beginDisabled, "igBeginDisabled") ||
        !bind(ui.endDisabled, "igEndDisabled") || !bind(ui.checkbox, "igCheckbox") ||
        !bind(ui.button, "igButton")) {
        spdlog::warn("[Photo] SKSE Menu Framework missing required exports, hotkeys available");
        return;
    }
    bind(ui.sliderInt, "igSliderInt");
    bind(ui.sameLine, "igSameLine");
    ui.addSection("SkyrimNanite/Photo mode", &DrawPhotoMenu);
    registered = true;
    spdlog::info("[Photo] Registered SkyrimNanite/Photo mode");
} catch (...) {
    spdlog::warn("[Photo] Optional menu registration failed, hotkeys available");
}
} // namespace snan::skse
