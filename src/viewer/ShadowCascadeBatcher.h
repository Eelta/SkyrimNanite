#pragma once

// SkyrimNanite Stage 3a-A: GPU-driven active-grid static shadow cascade batcher (D3D11 / SM5.0).
//
// Packs every uploaded static shadow caster into unified structured buffers once (UploadScene). Per cascade
// (RenderCascade) the GPU frustum-culls all instances against the cascade's world-space clip planes, appends
// 64-triangle chunk records into three compact buckets and draws each bucket with ONE DrawInstancedIndirect:
//
//   bucket 0  opaque, back-face culled     PS = nullptr        D3D11_CULL_BACK
//   bucket 1  opaque, double-sided          PS = nullptr        D3D11_CULL_NONE   (only if the scene has any)
//   bucket 2  alpha-tested                  PSShadowAlphaTest   D3D11_CULL_NONE   (only if the scene has any)
//
// So a whole cascade costs at most 3 draw calls regardless of instance count. The pass binds the cascade's
// kSHADOWMAPS DSV, viewport and a MANDATORY scissor rect (ScissorEnable is forced on in the cloned rasterizer
// state), so nothing bleeds into neighbouring atlas quadrants. It does NOT save/restore the caller's pipeline state;
// the SKSE hook wraps it in its own state guard. Shader SRVs/UAVs and the DSV it bound are unbound on exit.

#include "core/ShadowBatchFormat.h"

#include <DirectXMath.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace snan::viewer
{
    struct ShadowCascadeDesc
    {
        std::uint32_t cascadeIndex = 0;              // 0..kMaxShadowCascades-1 (timing ring / stats slot)
        // Row-major camera-relative view-projection: clip = mul(float4(worldPos - posAdjust, 1), viewProjRel).
        DirectX::XMFLOAT4X4 viewProjRel{};
        DirectX::XMFLOAT3 posAdjust{};
        // World-space frustum planes: a sphere is inside a plane when dot(plane.xyz, center) + plane.w >= -radius.
        // NOTE: for clamped (pancake) cascades the caller must NOT pass a near plane that would reject casters
        // behind the shadow near plane; replace it with (0,0,0,1) or set hasClipPlanes = false.
        DirectX::XMFLOAT4 clipPlanes[6]{};
        bool hasClipPlanes = true;
        D3D11_VIEWPORT viewport{};                   // atlas quadrant viewport
        D3D11_RECT scissorRect{};                    // atlas quadrant scissor; empty -> derived from the viewport
        ID3D11DepthStencilView* shadowDSV = nullptr; // kSHADOWMAPS DSV (required)
        ID3D11RasterizerState* liveCascadeRS = nullptr;   // optional: bias / depth clip / winding are cloned from it
        ID3D11DepthStencilState* liveCascadeDSS = nullptr; // optional: default is LESS_EQUAL depth test + write
        UINT stencilRef = 0;                         // stencil reference used with liveCascadeDSS
        bool clampedPancake = true;                  // kShadowMapClamped: clip.z = max(clip.z, 0) in the VS
        bool isParabolic = false;                    // kShadowMapPb: dual-paraboloid omni/hemisphere point light
        DirectX::XMFLOAT2 parabolaParam{ 0.0f, 1.0f }; // x = 1 / radius, y = +1 (front) or -1 (back)
        // Optional exact subset of instance indices suppressed by this cascade (1:1 with Skyrim's own culling).
        // Empty -> cull all uploaded instances against clipPlanes.
        std::span<const std::uint32_t> activeInstanceIndices{};
        // Local lights can reuse a query ring multiple times within a frame.
        std::uint64_t sourceFrame = 0;
        std::uint64_t sourcePass = 0;
    };

    struct ShadowCascadeStats
    {
        std::uint64_t sourceFrame = 0;
        std::uint64_t sourcePass = 0;
        std::uint32_t activeCount = 0; // explicit subset submitted with these GPU counters, zero for full-scene culling
        std::uint32_t totalInstances = 0;
        std::uint32_t visibleOpaqueInstances = 0;
        std::uint32_t visibleDoubleSidedInstances = 0;
        std::uint32_t visibleAlphaTestInstances = 0;
        std::uint32_t opaqueChunks = 0;
        std::uint32_t doubleSidedChunks = 0;
        std::uint32_t alphaTestChunks = 0;
        std::uint32_t indirectDraws = 0;
        std::uint32_t overflowFlags = 0;   // bit b set: bucket b overflowed its chunk capacity
        double gpuMs = 0.0;
        bool valid = false;                // GPU counters / timings resolved for this record
    };

    class ShadowCascadeBatcher
    {
    public:
        ShadowCascadeBatcher() = default;
        ~ShadowCascadeBatcher();
        ShadowCascadeBatcher(const ShadowCascadeBatcher&) = delete;
        ShadowCascadeBatcher& operator=(const ShadowCascadeBatcher&) = delete;

        // Compiles NaniteShadowCS.hlsl / NaniteShadowDraw.hlsl from shaderDir and creates all scene-independent
        // resources. The context must be the immediate context RenderCascade is called on.
        bool Initialize(ID3D11Device* device, ID3D11DeviceContext* context, const std::filesystem::path& shaderDir,
            std::string* outError = nullptr);
        void Shutdown();

        // Texture2DArray SRV of the diffuse atlas used by alpha-tested casters (slice 0 = untextured).
        // nullptr -> internal 1x1 opaque white Texture2DArray.
        void SetDiffuseAtlas(ID3D11ShaderResourceView* atlasSrv, ID3D11ShaderResourceView* overflowSrv = nullptr);

        // Uploads all meshes / instances into unified GPU buffers (replaces any previous scene).
        // An empty instance list clears the scene and succeeds.
        bool UploadScene(std::span<const ShadowMeshData> meshes, std::span<const ShadowInstanceData> instances,
            std::string* outError = nullptr);
        void ClearScene();

        // O(1) CPU update; the 1-bit-per-instance hidden mask is re-uploaded lazily (a few bytes) on the next
        // RenderCascade. Returns false for an out-of-range index or without a scene.
        bool SetInstanceHidden(std::uint32_t instanceIndex, bool hidden);
        bool IsInstanceHidden(std::uint32_t instanceIndex) const noexcept;

        // Culls + draws the static casters into one cascade quadrant. Never blocks unless outStats is non-null,
        // in which case the GPU counters/timestamps of THIS cascade are read back synchronously (tests / debug).
        bool RenderCascade(const ShadowCascadeDesc& cascade, ShadowCascadeStats* outStats = nullptr);

        // Non-blocking: newest resolved stats of a cascade (valid == false until one resolves).
        ShadowCascadeStats ReadbackLatestStats(std::uint32_t cascadeIndex);

        bool IsInitialized() const noexcept { return m_initialized; }
        bool HasScene() const noexcept { return m_instanceCount > 0; }
        std::uint32_t MeshCount() const noexcept { return m_meshCount; }
        std::uint32_t InstanceCount() const noexcept { return m_instanceCount; }
        std::uint64_t GpuBytes() const noexcept { return m_gpuBytes; }
        double LatestCascadeGpuMs(std::uint32_t cascadeIndex) const noexcept;

        // Scene composition (instances per bucket after mesh/instance flag merge, before culling).
        std::uint32_t BucketInstanceCount(std::uint32_t bucket) const noexcept;
        std::uint32_t BucketChunkCapacity(std::uint32_t bucket) const noexcept;

        static constexpr std::uint32_t kBucketCount = 3u;
        static constexpr std::uint32_t kQueryRingSize = 4u;

    private:
        template <class T>
        using ComPtr = Microsoft::WRL::ComPtr<T>;

        struct QuerySlot
        {
            ComPtr<ID3D11Query> disjoint;
            ComPtr<ID3D11Query> begin;
            ComPtr<ID3D11Query> end;
            ComPtr<ID3D11Buffer> counters;   // staging copy of the bucket counters
            ShadowCascadeStats partial{};    // CPU-known fields (total instances, draws)
            std::uint64_t sequence = 0;      // submission order: only a newer slot may replace `latest`
            bool pending = false;
        };

        struct CascadeRing
        {
            std::array<QuerySlot, kQueryRingSize> slots{};
            std::uint32_t next = 0;
            std::uint64_t submitted = 0;
            std::uint64_t latestSequence = 0;
            ShadowCascadeStats latest{};
        };

        bool CompileShaders(const std::filesystem::path& shaderDir, std::string* outError);
        bool CreateStaticResources(std::string* outError);
        bool ResolveSlot(std::uint32_t cascadeIndex, QuerySlot& slot, bool blocking);
        ID3D11RasterizerState* GetRasterizerState(const D3D11_RASTERIZER_DESC& desc);
        void UploadHiddenMaskIfDirty();
        bool EnsureActiveIndicesCapacity(std::uint32_t count);

        ComPtr<ID3D11Device> m_device;
        ComPtr<ID3D11DeviceContext> m_context;

        ComPtr<ID3D11ComputeShader> m_csCull;
        ComPtr<ID3D11ComputeShader> m_csArgs;
        ComPtr<ID3D11VertexShader> m_vsDepth;
        ComPtr<ID3D11VertexShader> m_vsAlpha;
        ComPtr<ID3D11VertexShader> m_vsParabolicDepth;
        ComPtr<ID3D11VertexShader> m_vsParabolicAlpha;
        ComPtr<ID3D11PixelShader> m_psAlpha;

        ComPtr<ID3D11Buffer> m_cascadeCB;
        ComPtr<ID3D11Buffer> m_counters;
        ComPtr<ID3D11UnorderedAccessView> m_countersUav;
        ComPtr<ID3D11Buffer> m_args;
        ComPtr<ID3D11UnorderedAccessView> m_argsUav;
        ComPtr<ID3D11SamplerState> m_sampler;
        ComPtr<ID3D11DepthStencilState> m_defaultDss;
        ComPtr<ID3D11Texture2D> m_whiteAtlas;
        ComPtr<ID3D11ShaderResourceView> m_whiteAtlasSrv;
        ComPtr<ID3D11ShaderResourceView> m_atlasSrv, m_overflowAtlasSrv;
        ComPtr<ID3D11Buffer> m_activeIndices;
        ComPtr<ID3D11ShaderResourceView> m_activeIndicesSrv;
        std::uint32_t m_activeIndicesCapacity = 0;

        // Scene
        ComPtr<ID3D11Buffer> m_sceneCB;
        std::array<ComPtr<ID3D11Buffer>, kBucketCount> m_drawCB{};
        ComPtr<ID3D11Buffer> m_vertices;
        ComPtr<ID3D11ShaderResourceView> m_verticesSrv;
        ComPtr<ID3D11Buffer> m_indices;
        ComPtr<ID3D11ShaderResourceView> m_indicesSrv;
        ComPtr<ID3D11Buffer> m_meshes;
        ComPtr<ID3D11ShaderResourceView> m_meshesSrv;
        ComPtr<ID3D11Buffer> m_instances;
        ComPtr<ID3D11ShaderResourceView> m_instancesSrv;
        ComPtr<ID3D11Buffer> m_hiddenMask;
        ComPtr<ID3D11ShaderResourceView> m_hiddenMaskSrv;
        ComPtr<ID3D11Buffer> m_visible;
        ComPtr<ID3D11ShaderResourceView> m_visibleSrv;
        ComPtr<ID3D11UnorderedAccessView> m_visibleUav;

        std::vector<std::uint32_t> m_hiddenBits;
        bool m_hiddenDirty = false;
        std::array<std::uint32_t, kBucketCount> m_bucketInstances{};
        std::array<std::uint32_t, kBucketCount> m_bucketCapacity{};
        std::array<std::uint32_t, kBucketCount> m_bucketBase{};
        std::uint32_t m_meshCount = 0;
        std::uint32_t m_instanceCount = 0;
        std::uint32_t m_dispatchRowGroups = 1;
        std::uint32_t m_dispatchX = 0;
        std::uint32_t m_dispatchY = 0;
        std::uint64_t m_sceneBytes = 0;
        std::uint64_t m_staticBytes = 0;
        std::uint64_t m_gpuBytes = 0;

        std::vector<std::pair<D3D11_RASTERIZER_DESC, ComPtr<ID3D11RasterizerState>>> m_rsCache;
        std::array<CascadeRing, kMaxShadowCascades> m_rings{};
        bool m_initialized = false;
    };
}
