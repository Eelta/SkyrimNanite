#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace snan::skse {

// Detect Flat/Paper World Map mods (FWMF + FlatMapMarkersSSE.dll, classic Paper World Maps)
// so WorldMap=auto stays completely out of the way and never draws 3D landmarks over a 2D paper map.
// Explicitly allows 3D road/clarity maps (e.g. A Quality World Map - Vivid/Classic, Clear Map of Skyrim).
inline std::string DetectFlatWorldMap(bool flatMapMarkersDll,
                                      std::span<const std::string> fullPlugins,
                                      std::span<const std::string> lightPlugins) {
    if (flatMapMarkersDll)
        return "FlatMapMarkersSSE.dll";

    static constexpr std::array<std::string_view, 8> kFlatPatterns{
        "fwmf",
        "flatworldmap",
        "flat world map",
        "flatmapmarkers",
        "paper map",
        "papermap",
        "paper world map",
        "worldmappaper",
    };

    auto matchList = [](std::span<const std::string> list) -> std::string {
        for (const auto& name : list) {
            if (name.empty()) continue;
            std::string lower;
            lower.reserve(name.size());
            for (unsigned char ch : name)
                lower.push_back(static_cast<char>(std::tolower(ch)));
            for (const auto pat : kFlatPatterns) {
                if (lower.find(pat) != std::string::npos)
                    return "plugin '" + name + "'";
            }
        }
        return {};
    };

    if (auto reason = matchList(fullPlugins); !reason.empty())
        return reason;
    return matchList(lightPlugins);
}

struct WorldMapFrameInputs {
    bool featureEnabled{};        // Config::worldMap
    bool rendererEnabled{};       // Config::enabled
    bool mapMenuOpen{};           // ui->IsMenuOpen(RE::MapMenu::MENU_NAME)
    bool localMapShowing{};       // LocalMapMenu::RUNTIME_DATA::showingMap
    bool terrainMapMode{};        // BGSTerrainManager::mapMode
    bool loadingOrMainMenu{};     // loading || mainMenu || inactive
    bool transitioning{};         // Transitioning() || resetPending || parentLoadPending
    bool lightingReady{};         // runtime.lighting.Current() == None
    bool benchmarkOrTrace{};      // benchmark/traversal/passive/image-trace/ribbon-probe active
    std::uint32_t mapWorldId{};   // dataset worldspace FormID of the displayed MapMenu world
    std::uint32_t loadedWorldId{};// currently uploaded/requested exterior dataset worldspace FormID
};

[[nodiscard]] constexpr bool ShouldRenderWorldMap(const WorldMapFrameInputs& in) noexcept {
    return in.featureEnabled && in.rendererEnabled && in.mapMenuOpen && !in.localMapShowing &&
           in.terrainMapMode && !in.loadingOrMainMenu && !in.transitioning && in.lightingReady &&
           !in.benchmarkOrTrace && in.mapWorldId != 0u && in.mapWorldId == in.loadedWorldId;
}

struct MapDepthPlanes {
    float zNear{15.0f};
    float zFar{1500000.0f};
};

// MapCamera runs at high altitude (50k-250k units) with much larger near/far planes than exterior gameplay.
// Accept near planes up to 100k units and keep the private Reverse-Z far plane at least 1.5M units.
[[nodiscard]] inline MapDepthPlanes ResolveMapDepthPlanes(float viewNear, float viewFar,
                                                          float projNear, float projFar) noexcept {
    const auto validNear = [](float v) noexcept { return std::isfinite(v) && v > 0.1f && v < 100000.0f; };
    const float zNear = validNear(projNear) ? projNear : (validNear(viewNear) ? viewNear : 15.0f);
    const auto validFar = [zNear](float v) noexcept {
        return std::isfinite(v) && v > zNear * 2.0f && v < 1.0e8f ? v : 0.0f;
    };
    const float zFar = std::max({validFar(viewFar), validFar(projFar), 1500000.0f, zNear * 2.0f});
    return {zNear, zFar};
}

// The 3D World Map sees the entire province in one frustum. Relaxing SSE slightly keeps triangle
// counts well within GPU work-buffer budgets while zoomed out and refines cleanly as you zoom in.
[[nodiscard]] inline float ResolveMapErrorThresholdPx(float baseErrorPx) noexcept {
    if (!std::isfinite(baseErrorPx) || baseErrorPx <= 0.0f)
        return 3.0f;
    return std::clamp(std::max(baseErrorPx * 1.5f, 3.0f), 3.0f, 16.0f);
}

// Pure draw-filter gate for mapMode: suppress main depth prepass through kShadowMask (<= 0x0C,
// matching photo::ShouldSuppressHandoffRenderMode) on non-first-person passes when mapAllow is
// explicitly armed. Never touches shadow maps (0x0D+), kLocalMap (0x12), kLodLandscapePass (0x14),
// or reflections (0x15).
[[nodiscard]] constexpr bool ShouldSuppressWorldMapDraw(std::uint32_t filterMask, std::uint32_t kindBit,
                                                        std::uint32_t mapAllowBit, bool terrainMapMode,
                                                        bool firstPerson, std::uint32_t renderMode) noexcept {
    return terrainMapMode && !firstPerson && renderMode <= 0x0Cu &&
           (filterMask & mapAllowBit) != 0u && (filterMask & kindBit) != 0u;
}

} // namespace snan::skse
