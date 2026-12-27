#pragma once
#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace snan::skse {
enum class RibbonProbe : std::uint8_t { Off, Trace, DepthOnly, MainOnly, PostZOnly, HideNamed };
enum class ImageTraceMode : std::uint8_t { Off, Replacement, Reference };

// Written like "Shift+Home" in the INI.
struct Hotkey {
    int key{};
    bool ctrl{}, shift{}, alt{};
    static std::optional<Hotkey> Parse(std::string_view text);
    std::string Text() const;
    bool operator==(const Hotkey&) const = default;
};
// What "auto" stands for in the INI.
struct Environment {
    bool enb{};      // ENBSeries runs the picture
    bool balanced{}; // The distance was built for a card below 10 GB
    bool communityShaders{};
};

// ENB SDK 1.002. The DLL stays loaded when the player turns effects off.
// Sample once on the render thread before any shadow or world pass.
struct EnbFrame {
    struct Parameter {
        std::uint32_t data[4]{}, size{}, type{};
    };
    using GetParameter = bool (*)(const char*, const char*, const char*, Parameter*);
    using GetState = long (*)(long);
    bool active{};
    std::array<float, 6> weights{};
    static EnbFrame Read(GetParameter parameter, GetState time);
};

struct Config {
    bool enabled = true;
    bool suppressVanillaObjectLOD = true;
    bool suppressVanillaTreeLOD = true;
    // Guard BGSDistantObjectBlock::{Attach,Prepare,Detach} against null blocks returned by corrupt .bto / BSA cache reads.
    bool guardNullObjectLodBlocks = true;
    // Suppress vanilla object LOD at SetupAndDrawPass instead of BGSTerrainManager::SetCullState(cullObjects=true).
    bool suppressObjectLODViaDrawFilter = false;
    bool preserveTerrainLOD = true;
    bool trackEnableParents = true;
    bool preserveNativeDepthTies = false;
    float errorThresholdPx = 2.0f;
    float distantRenderScale = 1.0f;
    std::uint32_t benchmarkRun = 0;
    std::uint32_t traversalRun = 0;
    bool benchmarkReferenceOnly = false;
    std::uint32_t captureFrame = 0;
    bool captureSceneColor = false;
    ImageTraceMode captureImageStages = ImageTraceMode::Off;
    bool enableHiZ = true;
    bool softwareRaster = false;
    bool forceSm5Raster = false;
    bool sceneDepthHiZ = false;
    bool repairWaterHorizon = true;
    bool matchImageFog = false;  // Optional native fog response on guarded winners.
    bool enableReverseZ = true;
    bool enableWaterReflections = true;
    std::uint32_t debugMode = 0;
    float debugSplit = 0.f;
    float debugSplitFeatherPx = 0.f;
    bool debugSplitSweep = false;
    bool UsesLitView() const noexcept { return !debugMode || debugSplit > 0.f || debugSplitSweep; }
    float DebugPosition(double seconds) const noexcept;
    bool hotkeysRequireCtrlShift = true;
    bool freezeHandoffOnLoad = false; // Opt-in free camera for disposable exterior comparison profiles.
    // Debug: suppress vanilla LOD even while no SkyrimNanite dataset is ready (empty horizon).
    bool forceVanillaLODSuppression = false;
    // Private experiment. Keep native LOD through the initial streaming passes.
    bool prewarmBeforeSuppression = false;
    bool UsesPrewarm() const noexcept {
        // Explicit overlays, native observations and the forced-empty diagnostic
        // never participate in the replacement handoff.
        return prewarmBeforeSuppression && enabled && !benchmarkReferenceOnly && !forceVanillaLODSuppression &&
               (suppressVanillaObjectLOD || suppressVanillaTreeLOD);
    }
    // GPU paged cluster geometry streaming: 0 = upload every vertex/triangle statically; > 0 = fixed VRAM pool (MB)
    // for every non-root DAG group (roots stay pinned). Applied when a worldspace dataset is uploaded.
    std::uint32_t geometryPoolMB = 256;
    std::uint32_t streamBudgetMBPerFrame = 8;
    // Stream non-root DAG groups straight from the cooked .snan files (background reader) instead of keeping every
    // vertex in RAM. Only applies while GeometryPoolMB > 0.
    bool diskBackedStreaming = true;
    // Allow device-only resource creation during the next background cache load.
    bool backgroundUpload = true;
    // Distant grass stays outside loaded cells unless a native endpoint was measured for this profile.
    bool enableDistantGrass = true;
    bool enableGrassLod = false;
    bool enbLighting = false;
    bool enbShading = false;
    bool terrainShadows = false;
    bool reuseDistantGrass = false;
    bool nativeDetail = false;
    bool wideDetail = false;
    bool predictiveStreaming = false;
    bool landSurface = false;
    bool distantSunShadows = false;
    bool groundShadows = false; // Distant trees and buildings also shade what the game draws.
    void ApplyEnbAvailability(bool active) noexcept {
        if (!active) enbLighting = enbShading = groundShadows = false;
        if (!enbLighting) enbShading = false;
    }
    float groundFadeSeconds = 4.0f; // Fade the game's switch from distant to detailed ground. 0 leaves it alone.
    bool smoothCellHandoff = false;
    bool nativeLighting = false;
    bool walkTrace = false;
    bool objectHandoff = true;
    bool evenGroundNoise = true; // Use noise.dds of the build, which exists if the mods' own darkens distant ground.
    // Large lists use most F keys, and those mods rarely look at Shift.
    Hotkey menuKey{0x24, false, true, false};   // Shift+Home
    Hotkey toggleKey{0x78, true, true, false};  // Ctrl+Shift+F9
    bool seasons = true; // Follow Seasons of Skyrim where the data has the season.
    bool shadowOverlap = false;
    bool staticLights = false;
    bool surfaceMasks = false;
    bool compactWorkBuffers = false;
    bool doubleTriangleCapacity = false;
    bool enableDistantNormals = true;
    bool enableDistantFx = true;
    std::uint32_t opaqueDetail = 0;
    enum class HalfTextures : std::uint32_t { SmallCards, Always, Never } halfTextures = HalfTextures::SmallCards;
    bool enableDirectionalSnow = true;
    float directionalSnowStrength = 1.f;
    float treeCanopyFadeDistance = 0.f;
    float grassMaxDistance = 36000.0f;
    float grassBrightness = 1.0f;
    float nativeGrassLimit = 0.0f;
    float grassFullDistance = 0.0f; // Beyond it, thin gradually to a third. 0 keeps the baked density.
    bool enableShadowCascadeBatching = false;
    bool enablePointSpotShadowBatching = false;
    bool shadowBatchIncludeTrees = true;
    bool shadowBatchIncludeAlphaTest = false;
    // Sync Skyrim's kMAIN_COPY / kPOST_ZPREPASS_COPY textures after compositing Nanite into kMAIN / kMAIN_DSV.
    bool syncMainCopies = true;
    // Frozen-camera diagnostics. HideNamed requires an exact, nonempty geometry name.
    RibbonProbe ribbonProbe = RibbonProbe::Off;
    std::string ribbonProbeGeometry;

    // A reference observation must never hide native geometry. Keep this
    // mode active during warmup with CaptureFrame=0, then request one ID.
    ImageTraceMode ImageTrace() const noexcept {
        if (!enabled || !captureSceneColor || benchmarkRun || !syncMainCopies || !matchImageFog ||
            !repairWaterHorizon || debugMode || ribbonProbe != RibbonProbe::Off || forceVanillaLODSuppression ||
            enableShadowCascadeBatching || enablePointSpotShadowBatching)
            return ImageTraceMode::Off;
        if (captureImageStages == ImageTraceMode::Reference && !suppressVanillaObjectLOD && !suppressVanillaTreeLOD)
            return ImageTraceMode::Reference;
        if (captureImageStages == ImageTraceMode::Replacement && suppressVanillaObjectLOD && suppressVanillaTreeLOD)
            return ImageTraceMode::Replacement;
        return ImageTraceMode::Off;
    }

    static constexpr std::uint32_t debugModeCount = 8;
    // Common renderer settings only. The observer role and run IDs are
    // validated separately, so a passive reference can match a candidate.
    std::uint64_t BenchmarkPreset() const noexcept;
    void LockBenchmarkMode(bool passive) {
        benchmarkReferenceOnly = passive;
        if (!passive) return;
        enabled = forceVanillaLODSuppression = enableShadowCascadeBatching = enablePointSpotShadowBatching = false;
        captureFrame = 0;
        captureSceneColor = false;
        captureImageStages = ImageTraceMode::Off;
        ribbonProbe = RibbonProbe::Off;
    }
    // The second file holds what the player chose in the game and wins over the first.
    static std::optional<Config> Load(const std::filesystem::path& file, const std::filesystem::path& own = {},
                                      const Environment& environment = {});
};
} // namespace snan::skse
