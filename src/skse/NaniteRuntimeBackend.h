#pragma once
// Live SkyrimNanite renderer backend: D3D11NaniteRenderer in borrowed-device mode, fed by a per-worldspace
// cooked cache that is loaded on a worker thread and uploaded on the render thread.
//
//   <dataDir>/Shaders/*.hlsl*                               runtime-compiled renderer shaders
//   <dataDir>/Cache/<FormID %08X>/world.swld                Stage 2a placements
//   <dataDir>/Cache/<FormID %08X>/world.sman + meshes/      Stage 2c cooked .snan manifest
//   <dataDir>/Cache/<FormID %08X>/diffuse.satl              Stage 2c GPU diffuse Texture2DArray (required)
//   <dataDir>/Cache/<FormID %08X>/grass.sgrs                Stage 2e NGIO distant grass cache (optional)
// With DiskBackedStreaming (default) only the metadata and root DAG groups of every .snan are loaded; the renderer's
// background DiskPageLoader streams every finer group straight from meshes/*.snan.
#include "RuntimeBackend.h"
#include "WorldLoader.h"
#include "DistantHandoff.h"
#include "PhotoSourceSession.h"
#include "pipeline/DistantTextureAtlas.h"
#include "pipeline/ProfileSources.h"
#include "viewer/D3D11NaniteRenderer.h"
#include "viewer/SceneBuilder.h"
#include "viewer/SurfaceLighting.h"
#include "viewer/ShadowCascadeBatcher.h"
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <wrl/client.h>

namespace snan::pipeline {
struct ProfileSources;
}

namespace snan::skse {
class NaniteRuntimeBackend final : public IRuntimeNaniteBackend {
  public:
    explicit NaniteRuntimeBackend(std::filesystem::path dataDir, std::filesystem::path captureDir = {});
    ~NaniteRuntimeBackend() override;
    // A cache that was built at startup, outside Data. It was compared with the installed files before
    // the game loaded, so sizes and times are enough here. stale runs on a loader thread.
    void UseCache(std::filesystem::path root, std::function<void(const std::string&)> stale) {
        cacheRoot_ = std::move(root);
        stale_ = std::move(stale);
    }
    NaniteRuntimeBackend(const NaniteRuntimeBackend&) = delete;
    NaniteRuntimeBackend& operator=(const NaniteRuntimeBackend&) = delete;
    void SetLoadedPlugins(std::vector<std::string> full, std::vector<std::string> light) override;

    void OnDeviceReady(ID3D11Device* device, ID3D11DeviceContext* context, const Config& settings = {}) override;
    bool SetSeason(std::uint32_t worldspaceFormId, std::string_view season) override;
    bool HasWorld(std::uint32_t id) const override;
    void OnGridWorldChanged() override;
    void OnWorldspaceChanged(std::uint32_t worldspaceFormId, const std::string& editorId,
                             const Config& settings = {}, WorldChange change = WorldChange::Replace) override;
    bool BeginDistantFrame(std::uint64_t frame, std::uint32_t world, const Config& settings,
                           const BenchmarkPose& camera, bool drewMain) override;
    void OnRenderDistantWorld(const SkyrimFrameSnapshot& frame) override;
    bool NativeLightingLoaded() const override { return renderer_.NativeLightingLoaded(); }
    bool NativeLightingResolved() const override { return renderer_.NativeLightingResolved(); }
    const char* RasterMode() const override { return renderer_.ActiveRasterMode(); }
    void OnRenderOverlays(const SkyrimFrameSnapshot& frame) override;
    std::uint32_t ImageTraceId() const override { return imageTraceId_; }
    bool OnCaptureBeforeFog(ID3D11RenderTargetView* color, ID3D11ShaderResourceView* deferredColor) override;
    bool OnRepairWaterHorizon(ID3D11RenderTargetView* color, ID3D11DepthStencilView* depth,
                              const D3D11_VIEWPORT& viewport, ID3D11ShaderResourceView* postZ,
                              const viewer::NativeFogInput* fog = nullptr) override;
    void OnRenderWaterReflection(const SkyrimFrameSnapshot& frame) override;
    bool LastReflectionSucceeded() const override { return lastReflectionSucceeded_; }
    RasterStatus MainRasterStatus() const override;
    void OnShutdown() override;
    bool IsDatasetReady() const override;
    void PollPendingDataset(const Config& settings) override;
    bool HasPendingDataset() const override;
    bool IsResumedReady() const override;
    unsigned FullGeometryBatches() const override {
        return IsDatasetReady() ? renderer_.FullGeometryBatches() : 0;
    }
    photo::TextureStatus PhotoTextureStatus() const override { return photoSources_.Status(); }
    void DiscardPhotoTextures() override { photoSources_.Reset(); }
    void RequestShaderReload() override { shaderReloadPending_.store(true, std::memory_order_release); }
    std::shared_ptr<const world::ParentCatalog> GetParentCatalog() const override { return parents_; }
    bool SetParentMask(const world::ParentCatalog& catalog, std::span<const std::uint32_t> words) override;
    std::span<const viewer::PersistentRefCandidate> GetPersistentRefCandidates() const override {
        return renderer_.PersistentRefCandidates();
    }
    std::uint32_t HiddenInstanceCount() const override { return renderer_.HiddenInstanceCount(); }
    std::span<const viewer::ObjectPlacement> ObjectPlacements(std::uint32_t cell) const override {
        return renderer_.ObjectPlacements(cell);
    }
    viewer::PlacementCoverage PhotoCoverage(std::uint32_t form, std::uint32_t cell) const override {
        return IsDatasetReady() ? renderer_.PhotoCoverage(form, cell) : viewer::PlacementCoverage::Missing;
    }

    // Stage 3a: Active-grid static shadow cascade batching
    void OnActiveShadowSceneChanged(std::vector<snan::ShadowMeshData> meshes,
                                    std::vector<snan::ShadowInstanceData> instances) override;
    void OnActiveShadowSceneCleared() override;
    void OnShadowInstanceEvicted(std::uint32_t instanceIndex) override;
    void OnRenderShadowCascade(const ShadowCascadeSnapshot& cascade) override;
    bool OnShadeNativeSun(const viewer::NativeSunView& view) override {
        return IsDatasetReady() && renderer_.ShadeNativeSun(view);
    }
    std::uint32_t ResolveShadowDiffuseAtlasSlice(std::string_view diffusePath) const override;
    bool IsShadowBatcherReady() const override;

    [[nodiscard]] bool IsRendererReady() const noexcept {
        return initialized_;
    }
    [[nodiscard]] const viewer::D3D11NaniteRenderer& Renderer() const noexcept {
        return renderer_;
    }
    void DeferReadbacksForTests(bool defer) { renderer_.DeferReadbacksForTests(defer); }
    [[nodiscard]] std::uint64_t CompletedUploads() const noexcept { return completedUploads_; }
    // Adaptive detail controller (see Render): 1.0 until a capacity overflow is read back.
    [[nodiscard]] float AdaptiveErrorThresholdScale() const noexcept { return adaptiveThresholdScale_; }
    [[nodiscard]] std::uint64_t AdaptiveOverflowCount() const noexcept { return adaptiveOverflowCount_; }
    [[nodiscard]] std::optional<std::uint64_t> VerifyCacheSources(std::uint32_t worldspaceFormId) const {
        return VerifyCacheSources(worldspaceFormId, WorldDirectory(worldspaceFormId));
    }
    [[nodiscard]] static std::filesystem::path CacheDirectory(const std::filesystem::path& dataDir,
                                                              std::uint32_t worldspaceFormId);
    [[nodiscard]] std::filesystem::path WorldDirectory(std::uint32_t worldspaceFormId) const;
    // The world's folder, or its folder for the current season.
    [[nodiscard]] std::filesystem::path SeasonDirectory(std::uint32_t worldspaceFormId) const;
    // Loader thread. A missing or stale table on an installed package throws
    // before parsing geometry. Only unpackaged standalone fixtures return nullopt.
    [[nodiscard]] std::optional<std::uint64_t> VerifyCacheSources(
        std::uint32_t worldspaceFormId, const std::filesystem::path& dir, std::stop_token stop = {},
        std::shared_ptr<const pipeline::ProfileSources>* outSources = nullptr) const;
    // Snapshot -> renderer parameters (pure; shared by the main and the water reflection pass).
    [[nodiscard]] static viewer::ExternalRenderParams MakeRenderParams(const SkyrimFrameSnapshot& frame,
                                                                       bool reflection,
                                                                       float errorThresholdScale = 1.0f);
    // Extract normalized inward world-space frustum planes directly from a camera-relative row-vector ViewProj +
    // posAdjust (Gribb-Hartmann). Index 0 = Near (replaced with always-inside when clampedPancake is true),
    // 1 = Far, 2 = Left, 3 = Right, 4 = Top, 5 = Bottom.
    [[nodiscard]] static bool ExtractCascadeWorldPlanes(const DirectX::XMFLOAT4X4& viewProjRel,
                                                        const DirectX::XMFLOAT3& posAdjust, bool clampedPancake,
                                                        DirectX::XMFLOAT4 (&outPlanes)[6]);

  private:
    struct ExteriorUpload;
    struct UploadSettings {
        std::uint32_t pool{}, budget{};
        bool disk{}, grass{}, land{}, lights{}, masks{};
        Config::HalfTextures half{};
        explicit UploadSettings(const Config& c)
            : pool(c.geometryPoolMB), budget(c.streamBudgetMBPerFrame),
              disk(c.diskBackedStreaming), grass(c.enableDistantGrass), land(c.landSurface),
              lights(c.staticLights), masks(c.surfaceMasks), half(c.halfTextures) {}
        bool operator==(const UploadSettings&) const = default;
    };
    struct Dataset {
        explicit Dataset(const Config& config) : settings(config) {}
        UploadSettings settings;
        std::uint32_t worldspaceFormId{};
        std::uint64_t generation{};
        viewer::Scene scene;
        world::TerrainHeightfield terrain, mountainCasters;
        std::unique_ptr<viewer::LandPass> land;
        pipeline::AtlasUpload atlas, normals, pbr;
        std::vector<std::vector<std::uint8_t>> glowBlobs;
        std::size_t glowMappedMaterials{};
        SgrsGrassCache grass;
        pipeline::GrassLod grassLod;
        std::vector<std::uint32_t> grassSlices;
        std::shared_ptr<const ExteriorUpload> upload;
        std::unique_ptr<viewer::D3D11NaniteRenderer> staged;
        pipeline::AtlasViews diffuseViews, normalViews, pbrViews, maskViews;
        std::unique_ptr<viewer::SurfaceMasks> masks;
        std::unique_ptr<viewer::LightGrid> lamps;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> lampView;
        std::shared_ptr<viewer::PhotoCatalog> sourceCatalog;
        std::unordered_map<std::string, std::uint32_t> atlasSlices;
        bool reuse{};
        bool restart{};
        bool hasGrass{};
        double loadMs{};
        bool Prepare(viewer::D3D11NaniteRenderer& target, std::stop_token stop = {});
    };
    void StartLoad(std::uint32_t worldspaceFormId, const Config& settings,
                   std::shared_ptr<const ExteriorUpload> suspended = {});
    void StopLoaders();
    void ReleaseExterior();
    void UploadPendingDataset(const Config& settings); // render thread only
    void Render(const SkyrimFrameSnapshot& frame, bool reflection);

    [[nodiscard]] pipeline::SourceMatch Match() const {
        return cacheRoot_.empty() ? pipeline::SourceMatch::Exact : pipeline::SourceMatch::SizeAndTime;
    }
    std::filesystem::path dataDir_;
    std::filesystem::path cacheRoot_; // Empty reads <dataDir>/Cache.
    std::function<void(const std::string&)> stale_;
    std::vector<std::string> fullPlugins_, lightPlugins_;
    std::filesystem::path captureDir_;
    std::uint32_t lastCapture_{};
    std::uint32_t imageTraceId_{};
    viewer::D3D11NaniteRenderer renderer_;
    photo::SourceSession photoSources_;
    std::shared_ptr<const viewer::PhotoCatalog> sourceCatalog_;
    viewer::ShadowCascadeBatcher shadowBatcher_;
    std::unordered_map<std::string, std::uint32_t> atlasSlices_;
    bool initialized_{};
    bool shadowInitialized_{};
    bool resumedReady_{};
    std::atomic<bool> ready_{};
    std::atomic<bool> shadowReady_{};
    std::atomic<bool> shaderReloadPending_{};
    std::atomic<std::uint64_t> generation_{};
    std::uint32_t requestedWorld_{};
    std::string season_;
    std::uint32_t uploadedWorld_{};
    // The renderer has a single scene. This is its verification record,
    // never a second copy of the geometry, grass or atlases.
    std::shared_ptr<const ExteriorUpload> upload_;
    std::shared_ptr<const world::ParentCatalog> parents_;
    std::shared_ptr<const world::EmittanceCatalog> emittance_;
    std::array<DirectX::XMFLOAT4, 256> emittancePalette_{};
    float animTimeSeconds_{0.0f};
    std::chrono::steady_clock::time_point lastAnimClock_{};
    bool hasAnimClock_{false};
    // Capacity overflow is not fatal: raise the effective error threshold, keep the
    // dataset resident and ease back once the observed GPU load has ample headroom.
    static constexpr float kAdaptiveThresholdStep = 1.6f;
    static constexpr float kAdaptiveThresholdMaxScale = 16.0f;
    static constexpr float kAdaptiveRecoveryStep = 0.9f;
    static constexpr std::uint32_t kAdaptiveRecoveryCleanFrames = 180;
    float adaptiveThresholdScale_{1.0f};
    std::uint32_t adaptiveCleanFrames_{0};
    std::uint64_t adaptiveOverflowCount_{0};
    mutable std::mutex pendingLock_;
    std::unique_ptr<Dataset> pending_;
    bool discardSuspended_{};
    WorldLoader loader_;
    std::uint64_t mainPasses_{}, reflectionPasses_{}, failedPasses_{}, completedUploads_{};
    DistantHandoff handoff_;
    std::uint64_t firstPublicFrame_{}, privateStart_{}, privatePasses_{};
    std::array<std::uint64_t, kMaxShadowCascades> shadowPasses_{};
    std::array<std::uint64_t, kMaxShadowCascades> shadowSuppressedTotal_{};
    std::uint64_t shadowEvictionsTotal_{};
    bool gpuStatsLogged_{};
    bool grassFallbackLogged_{};
    bool terrainActive_{};
    bool lastReflectionSucceeded_{true};
    bool hasHiddenFormIds_{false};
    std::vector<std::uint32_t> lastHiddenFormIds_;
};
} // namespace snan::skse
