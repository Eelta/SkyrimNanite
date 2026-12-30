#pragma once
#include "viewer/TerrainLighting.h"
#include "world/VirtualTerrain.h"
#include <filesystem>
#include <memory>
#include <optional>

namespace snan::viewer {
struct NaniteFrameConstants;

struct TerrainView {
    // The real loaded square. Camera position may be unrelated (free cam).
    std::optional<world::LandCoord> grid;
    // Standalone proof only. Flatten the actual selected and morphed
    // triangles into a known XY rectangle, with frustum/Hi-Z disabled.
    float auditHalfWidth{};
    DirectX::XMFLOAT2 auditCenter{};
    bool albedoOnly{};
    bool enbMaterial{};  // Match dry ground only in the ENB exterior lighting path.
};
// CPU metadata retained for replay, native grid validation and audit.
struct TerrainGrid {
    std::uint32_t world{};
    std::uint64_t order{};
    std::size_t clusterCount{};
    std::vector<world::TerrainPerimeter> pages;
};
struct TerrainStats {
    std::uint32_t first{}, deferred{}, rescued{}, resident{}, uploaded{}, stitches{};
    std::uint32_t paintResident{}, paintUploaded{};
    std::uint64_t gpuBytes{};
    float firstSplit{};
    [[nodiscard]] std::uint32_t triangles() const { return (first + rescued) * 128 + 2 * stitches; }
};

// Main-view wall time on the submission thread and timestamp intervals
// on the GPU. A warmed native control can keep the allocated pass idle.
struct TerrainTimings {
    std::uint32_t run{}, samples{}, drawn{}, rejected{};
    std::uint64_t gpuBytes{};
    double mainCpuMs{}, mainGpuMs{}, terrainCpuMs{}, terrainGpuMs{};
    double terrainCheckMs{};  // Before traversal, outside both CPU intervals.

    // Tails use exactly the accepted timestamp frames. terrainThread
    // includes validation and submission, added before ranking each frame.
    struct Distribution { double median{}, p95{}, peak{}; };
    Distribution mainThread, mainGpu, terrainThread, terrainGpu;
    // Only successful nonblocking argument reads contribute to the
    // geometry counters. Page counters cover every accepted terrain draw.
    std::uint32_t readbacks{}, stagingBytes{}, peakTriangles{}, peakResident{}, peakPaint{};
    std::uint64_t triangles{}, rescued{}, stitches{}, uploads{}, paintUploads{};
};

class VirtualTerrainPass {
public:
    static std::unique_ptr<VirtualTerrainPass> Load(ID3D11Device* device, const std::filesystem::path& shaderDir,
        const std::filesystem::path& file, std::uint32_t world = 0, std::uint64_t order = 0);
    ~VirtualTerrainPass();
    void SetView(TerrainView view) noexcept { view_ = view; }
    const TerrainGrid& Data() const noexcept;
    std::span<const world::NativeTerrainHeight> NativeEdges() const noexcept;
    bool HasMaterials() const noexcept;
    // Validate the copied grid and prepare only the joins actually needed
    // by this frame. Called on the render thread before pass registration.
    [[nodiscard]] bool PrepareBoundary(const world::TerrainBoundary& boundary, float& maxError) noexcept;
    // A new nonzero run arms the counter. Read a completed result exactly
    // once. No query allocation or extra timestamps outside a benchmark.
    std::optional<TerrainTimings> Benchmark(ID3D11Device* device, std::uint32_t run,
                                            unsigned warmup, unsigned samples, double checkMs = 0.) noexcept;
    bool Draw(ID3D11DeviceContext* context, bool rescue, ID3D11ShaderResourceView* pyramid,
        ID3D11RenderTargetView* const* rtvs, unsigned count, ID3D11DepthStencilView* dsv,
        ID3D11DepthStencilState* depthState, const D3D11_VIEWPORT& viewport, ID3D11Buffer* frameCb,
        const NaniteFrameConstants& frame, const TerrainLighting::Binding& lighting) noexcept;
    // CPU counters after the most recent submission. No query or GPU readback.
    struct Uploads { unsigned fine{}, paint{}; };
    [[nodiscard]] Uploads LastUploads() const noexcept;
    // Standalone audits and explicit capture requests only. Never map output in the render loop.
    TerrainStats Readback(ID3D11DeviceContext* context, std::vector<world::TerrainCluster>* flatCut = nullptr) const;
    // Standalone readback of the exact rows consumed by the last stitch draw.
    std::vector<world::TerrainStitch> ReadStitches(ID3D11DeviceContext* context) const;
    using Edges = std::array<DirectX::XMFLOAT3, 36>;
    std::vector<Edges> ReadEdges(ID3D11DeviceContext* context) const;
private:
    friend class D3D11NaniteRenderer;
    void ReloadShaders(ID3D11Device* device);
    [[nodiscard]] bool DrewStitches() const noexcept;
    bool BeginSample(std::uint64_t frame) noexcept;
    void BeginPhase(ID3D11DeviceContext* context, bool rescue) noexcept;
    void EndPhase(bool drawn) noexcept;
    void EndSample(ID3D11DeviceContext* context) noexcept;
    void ResolveSample(ID3D11DeviceContext* context, std::uint64_t frame, UINT64 frequency,
                       const std::array<UINT64, 10>& stamps) noexcept;
    VirtualTerrainPass();
    struct State;
    TerrainView view_;
    std::unique_ptr<State> state_;
};
} // namespace snan::viewer
