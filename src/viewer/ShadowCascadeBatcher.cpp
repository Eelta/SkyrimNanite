#include "viewer/ShadowCascadeBatcher.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>

namespace snan::viewer
{
    namespace
    {
        // GPU mirrors of the HLSL structs (NaniteShadowCS.hlsl / NaniteShadowDraw.hlsl).
        struct ShadowInstanceGpu
        {
            float worldRow0[4];
            float worldRow1[4];
            float worldRow2[4];
            float worldSphere[4];
            std::uint32_t meshIndex;
            std::uint32_t flags;
            std::uint32_t chunkCount;
            std::uint32_t pad;
        };
        static_assert(sizeof(ShadowInstanceGpu) == 80);

        struct ShadowMeshGpu
        {
            std::uint32_t vertexOffset;
            std::uint32_t indexOffset;
            std::uint32_t triangleCount;
            std::uint32_t chunkCount;
            std::uint32_t diffuseSlice;
            float alphaThreshold;
            std::uint32_t flags;
            std::uint32_t pad;
        };
        static_assert(sizeof(ShadowMeshGpu) == 32);

        struct ShadowSceneCB
        {
            std::uint32_t instanceCount;
            std::uint32_t dispatchRowGroups;
            std::uint32_t meshCount;
            std::uint32_t pad;
            std::uint32_t bucketBase[4];
            std::uint32_t bucketCapacity[4];
        };
        static_assert(sizeof(ShadowSceneCB) == 48);

        struct ShadowCascadeCB
        {
            DirectX::XMFLOAT4X4 viewProjRel;
            float posAdjust[3];
            std::uint32_t clampedPancake;
            DirectX::XMFLOAT4 clipPlanes[6];
            std::uint32_t hasClipPlanes;
            std::uint32_t activeIndexCount;
            std::uint32_t activeDispatchRowGroups;
            std::uint32_t isParabolic;
            float parabolaParam[4];
        };
        static_assert(sizeof(ShadowCascadeCB) == 208);

        struct ShadowDrawCB
        {
            std::uint32_t bucketBase;
            std::uint32_t bucketCapacity;
            std::uint32_t bucketIndex;
            std::uint32_t pad;
        };
        static_assert(sizeof(ShadowDrawCB) == 16);

        constexpr std::uint32_t kCounterBytes = 32u;       // chunks[3], overflow, visible[3], pad
        constexpr std::uint32_t kArgsBytes = 16u * ShadowCascadeBatcher::kBucketCount;
        constexpr std::uint32_t kMaxDispatchGroups = 65535u;
        constexpr std::uint64_t kMaxChunkRecords = 1ull << 26;   // 512 MB of uint2 records: hard sanity cap

        void SetError(std::string* outError, const std::string& msg)
        {
            if (outError) {
                *outError = msg;
            }
        }

        std::string HrToString(HRESULT hr)
        {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned>(hr));
            return buf;
        }

        template <class T>
        using ComPtr = Microsoft::WRL::ComPtr<T>;

        HRESULT CreateStructured(ID3D11Device* device, UINT stride, UINT count, const void* data, bool uav,
            ComPtr<ID3D11Buffer>& buffer, ComPtr<ID3D11ShaderResourceView>& srv, ComPtr<ID3D11UnorderedAccessView>* outUav)
        {
            count = std::max(count, 1u);
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = stride * count;
            bd.Usage = D3D11_USAGE_DEFAULT;
            bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | (uav ? D3D11_BIND_UNORDERED_ACCESS : 0u);
            bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
            bd.StructureByteStride = stride;
            D3D11_SUBRESOURCE_DATA init{};
            init.pSysMem = data;
            HRESULT hr = device->CreateBuffer(&bd, data ? &init : nullptr, buffer.ReleaseAndGetAddressOf());
            if (FAILED(hr)) {
                return hr;
            }
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = DXGI_FORMAT_UNKNOWN;
            sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
            sd.Buffer.FirstElement = 0;
            sd.Buffer.NumElements = count;
            hr = device->CreateShaderResourceView(buffer.Get(), &sd, srv.ReleaseAndGetAddressOf());
            if (FAILED(hr) || !uav || !outUav) {
                return hr;
            }
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = DXGI_FORMAT_UNKNOWN;
            ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
            ud.Buffer.FirstElement = 0;
            ud.Buffer.NumElements = count;
            return device->CreateUnorderedAccessView(buffer.Get(), &ud, outUav->ReleaseAndGetAddressOf());
        }

        HRESULT CreateConstantBuffer(ID3D11Device* device, UINT bytes, const void* data, bool dynamic, ComPtr<ID3D11Buffer>& out)
        {
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = bytes;
            bd.Usage = dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_IMMUTABLE;
            bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            bd.CPUAccessFlags = dynamic ? D3D11_CPU_ACCESS_WRITE : 0u;
            D3D11_SUBRESOURCE_DATA init{};
            init.pSysMem = data;
            return device->CreateBuffer(&bd, data ? &init : nullptr, out.ReleaseAndGetAddressOf());
        }

        HRESULT CreateRawUavBuffer(ID3D11Device* device, UINT bytes, UINT extraMisc, ComPtr<ID3D11Buffer>& buffer,
            ComPtr<ID3D11UnorderedAccessView>& uav)
        {
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = bytes;
            bd.Usage = D3D11_USAGE_DEFAULT;
            bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
            bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | extraMisc;
            HRESULT hr = device->CreateBuffer(&bd, nullptr, buffer.ReleaseAndGetAddressOf());
            if (FAILED(hr)) {
                return hr;
            }
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = DXGI_FORMAT_R32_TYPELESS;
            ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
            ud.Buffer.FirstElement = 0;
            ud.Buffer.NumElements = bytes / 4u;
            ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
            return device->CreateUnorderedAccessView(buffer.Get(), &ud, uav.ReleaseAndGetAddressOf());
        }

        bool RectEmpty(const D3D11_RECT& r) noexcept
        {
            return r.right <= r.left || r.bottom <= r.top;
        }
    }

    ShadowCascadeBatcher::~ShadowCascadeBatcher()
    {
        Shutdown();
    }

    // =========================================================================================
    // Lifetime
    // =========================================================================================
    bool ShadowCascadeBatcher::Initialize(ID3D11Device* device, ID3D11DeviceContext* context, const std::filesystem::path& shaderDir,
        std::string* outError)
    {
        Shutdown();
        if (!device || !context) {
            SetError(outError, "ShadowCascadeBatcher::Initialize requires a device and an immediate context.");
            return false;
        }
        if (device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) {
            SetError(outError, "ShadowCascadeBatcher requires feature level 11_0 (DrawInstancedIndirect + cs_5_0).");
            return false;
        }
        m_device = device;
        m_context = context;
        if (!CompileShaders(shaderDir, outError) || !CreateStaticResources(outError)) {
            Shutdown();
            return false;
        }
        m_initialized = true;
        m_gpuBytes = m_staticBytes;
        return true;
    }

    void ShadowCascadeBatcher::Shutdown()
    {
        ClearScene();
        m_rsCache.clear();
        m_rings = {};
        m_csCull.Reset();
        m_csArgs.Reset();
        m_vsDepth.Reset();
        m_vsAlpha.Reset();
        m_vsParabolicDepth.Reset();
        m_vsParabolicAlpha.Reset();
        m_psAlpha.Reset();
        m_cascadeCB.Reset();
        m_counters.Reset();
        m_countersUav.Reset();
        m_args.Reset();
        m_argsUav.Reset();
        m_sampler.Reset();
        m_defaultDss.Reset();
        m_whiteAtlas.Reset();
        m_whiteAtlasSrv.Reset();
        m_atlasSrv.Reset();
        m_overflowAtlasSrv.Reset();
        m_activeIndices.Reset();
        m_activeIndicesSrv.Reset();
        m_activeIndicesCapacity = 0;
        m_context.Reset();
        m_device.Reset();
        m_staticBytes = 0;
        m_gpuBytes = 0;
        m_initialized = false;
    }

    bool ShadowCascadeBatcher::CompileShaders(const std::filesystem::path& shaderDir, std::string* outError)
    {
        auto compile = [&](const wchar_t* file, const char* entry, const char* target, const D3D_SHADER_MACRO* macros,
                           ComPtr<ID3DBlob>& blob) -> bool {
            const std::filesystem::path path = shaderDir / file;
            const UINT flags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_WARNINGS_ARE_ERRORS | D3DCOMPILE_OPTIMIZATION_LEVEL3;
            ComPtr<ID3DBlob> errors;
            const HRESULT hr = D3DCompileFromFile(path.c_str(), macros, D3D_COMPILE_STANDARD_FILE_INCLUDE, entry, target, flags, 0,
                blob.ReleaseAndGetAddressOf(), errors.GetAddressOf());
            if (FAILED(hr)) {
                std::string msg = "Shader compilation failed: " + path.string() + " [" + entry + " / " + target + "] " + HrToString(hr);
                if (errors) {
                    msg += "\n";
                    msg.append(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize());
                }
                SetError(outError, msg);
                return false;
            }
            return true;
        };

        const D3D_SHADER_MACRO depthOnly[] = { { "SHADOW_ALPHA_TEST", "0" }, { "SHADOW_PARABOLOID", "0" }, { nullptr, nullptr } };
        const D3D_SHADER_MACRO alphaTest[] = { { "SHADOW_ALPHA_TEST", "1" }, { "SHADOW_PARABOLOID", "0" }, { nullptr, nullptr } };
        const D3D_SHADER_MACRO pbDepthOnly[] = { { "SHADOW_ALPHA_TEST", "0" }, { "SHADOW_PARABOLOID", "1" }, { nullptr, nullptr } };
        const D3D_SHADER_MACRO pbAlphaTest[] = { { "SHADOW_ALPHA_TEST", "1" }, { "SHADOW_PARABOLOID", "1" }, { nullptr, nullptr } };

        ComPtr<ID3DBlob> blob;
        if (!compile(L"NaniteShadowCS.hlsl", "CSShadowCull", "cs_5_0", nullptr, blob) ||
            FAILED(m_device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, m_csCull.ReleaseAndGetAddressOf()))) {
            if (outError && outError->empty()) {
                SetError(outError, "CreateComputeShader(CSShadowCull) failed.");
            }
            return false;
        }
        if (!compile(L"NaniteShadowCS.hlsl", "CSShadowArgs", "cs_5_0", nullptr, blob) ||
            FAILED(m_device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, m_csArgs.ReleaseAndGetAddressOf()))) {
            if (outError && outError->empty()) {
                SetError(outError, "CreateComputeShader(CSShadowArgs) failed.");
            }
            return false;
        }
        if (!compile(L"NaniteShadowDraw.hlsl", "VSShadowMain", "vs_5_0", depthOnly, blob) ||
            FAILED(m_device->CreateVertexShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, m_vsDepth.ReleaseAndGetAddressOf()))) {
            if (outError && outError->empty()) {
                SetError(outError, "CreateVertexShader(VSShadowMain) failed.");
            }
            return false;
        }
        if (!compile(L"NaniteShadowDraw.hlsl", "VSShadowMain", "vs_5_0", alphaTest, blob) ||
            FAILED(m_device->CreateVertexShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, m_vsAlpha.ReleaseAndGetAddressOf()))) {
            if (outError && outError->empty()) {
                SetError(outError, "CreateVertexShader(VSShadowMain, SHADOW_ALPHA_TEST) failed.");
            }
            return false;
        }
        if (!compile(L"NaniteShadowDraw.hlsl", "VSShadowMain", "vs_5_0", pbDepthOnly, blob) ||
            FAILED(m_device->CreateVertexShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, m_vsParabolicDepth.ReleaseAndGetAddressOf()))) {
            if (outError && outError->empty()) {
                SetError(outError, "CreateVertexShader(VSShadowMain, SHADOW_PARABOLOID) failed.");
            }
            return false;
        }
        if (!compile(L"NaniteShadowDraw.hlsl", "VSShadowMain", "vs_5_0", pbAlphaTest, blob) ||
            FAILED(m_device->CreateVertexShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, m_vsParabolicAlpha.ReleaseAndGetAddressOf()))) {
            if (outError && outError->empty()) {
                SetError(outError, "CreateVertexShader(VSShadowMain, SHADOW_PARABOLOID|SHADOW_ALPHA_TEST) failed.");
            }
            return false;
        }
        if (!compile(L"NaniteShadowDraw.hlsl", "PSShadowAlphaTest", "ps_5_0", alphaTest, blob) ||
            FAILED(m_device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, m_psAlpha.ReleaseAndGetAddressOf()))) {
            if (outError && outError->empty()) {
                SetError(outError, "CreatePixelShader(PSShadowAlphaTest) failed.");
            }
            return false;
        }
        return true;
    }

    bool ShadowCascadeBatcher::CreateStaticResources(std::string* outError)
    {
        ID3D11Device* dev = m_device.Get();
        HRESULT hr = CreateConstantBuffer(dev, sizeof(ShadowCascadeCB), nullptr, true, m_cascadeCB);
        if (FAILED(hr)) {
            SetError(outError, "CreateBuffer(ShadowCascadeCB) failed: " + HrToString(hr));
            return false;
        }
        hr = CreateRawUavBuffer(dev, kCounterBytes, 0u, m_counters, m_countersUav);
        if (FAILED(hr)) {
            SetError(outError, "CreateBuffer(BucketCounters) failed: " + HrToString(hr));
            return false;
        }
        hr = CreateRawUavBuffer(dev, kArgsBytes, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, m_args, m_argsUav);
        if (FAILED(hr)) {
            SetError(outError, "CreateBuffer(ShadowArgs) failed: " + HrToString(hr));
            return false;
        }

        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
        sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        hr = dev->CreateSamplerState(&sd, m_sampler.ReleaseAndGetAddressOf());
        if (FAILED(hr)) {
            SetError(outError, "CreateSamplerState failed: " + HrToString(hr));
            return false;
        }

        D3D11_DEPTH_STENCIL_DESC dd{};
        dd.DepthEnable = TRUE;
        dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        dd.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
        dd.StencilEnable = FALSE;
        dd.StencilReadMask = D3D11_DEFAULT_STENCIL_READ_MASK;
        dd.StencilWriteMask = D3D11_DEFAULT_STENCIL_WRITE_MASK;
        dd.FrontFace = { D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_ALWAYS };
        dd.BackFace = dd.FrontFace;
        hr = dev->CreateDepthStencilState(&dd, m_defaultDss.ReleaseAndGetAddressOf());
        if (FAILED(hr)) {
            SetError(outError, "CreateDepthStencilState failed: " + HrToString(hr));
            return false;
        }

        const std::uint32_t white = 0xFFFFFFFFu;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = 1;
        td.Height = 1;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_IMMUTABLE;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{ &white, 4u, 4u };
        hr = dev->CreateTexture2D(&td, &init, m_whiteAtlas.ReleaseAndGetAddressOf());
        if (SUCCEEDED(hr)) {
            D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
            vd.Format = td.Format;
            vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            vd.Texture2DArray.MostDetailedMip = 0;
            vd.Texture2DArray.MipLevels = 1;
            vd.Texture2DArray.FirstArraySlice = 0;
            vd.Texture2DArray.ArraySize = 1;
            hr = dev->CreateShaderResourceView(m_whiteAtlas.Get(), &vd, m_whiteAtlasSrv.ReleaseAndGetAddressOf());
        }
        if (FAILED(hr)) {
            SetError(outError, "Failed to create the fallback white Texture2DArray: " + HrToString(hr));
            return false;
        }

        for (CascadeRing& ring : m_rings) {
            for (QuerySlot& slot : ring.slots) {
                D3D11_QUERY_DESC qd{};
                qd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
                hr = dev->CreateQuery(&qd, slot.disjoint.ReleaseAndGetAddressOf());
                qd.Query = D3D11_QUERY_TIMESTAMP;
                if (SUCCEEDED(hr)) {
                    hr = dev->CreateQuery(&qd, slot.begin.ReleaseAndGetAddressOf());
                }
                if (SUCCEEDED(hr)) {
                    hr = dev->CreateQuery(&qd, slot.end.ReleaseAndGetAddressOf());
                }
                if (SUCCEEDED(hr)) {
                    D3D11_BUFFER_DESC bd{};
                    bd.ByteWidth = kCounterBytes;
                    bd.Usage = D3D11_USAGE_STAGING;
                    bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    hr = dev->CreateBuffer(&bd, nullptr, slot.counters.ReleaseAndGetAddressOf());
                }
                if (FAILED(hr)) {
                    SetError(outError, "Failed to create the shadow timestamp query ring: " + HrToString(hr));
                    return false;
                }
            }
        }

        m_staticBytes = sizeof(ShadowCascadeCB) + kCounterBytes + kArgsBytes + 4u;
        return true;
    }

    void ShadowCascadeBatcher::SetDiffuseAtlas(ID3D11ShaderResourceView* atlasSrv, ID3D11ShaderResourceView* overflowSrv)
    {
        m_atlasSrv = atlasSrv;
        m_overflowAtlasSrv = overflowSrv;
    }

    // =========================================================================================
    // Scene
    // =========================================================================================
    void ShadowCascadeBatcher::ClearScene()
    {
        // Let old queries finish without blocking or publishing counts from another cell.
        for (auto& ring : m_rings) {
            ring.latest = {};
            ring.latestSequence = ring.submitted;
        }
        m_sceneCB.Reset();
        for (auto& cb : m_drawCB) {
            cb.Reset();
        }
        m_vertices.Reset();
        m_verticesSrv.Reset();
        m_indices.Reset();
        m_indicesSrv.Reset();
        m_meshes.Reset();
        m_meshesSrv.Reset();
        m_instances.Reset();
        m_instancesSrv.Reset();
        m_hiddenMask.Reset();
        m_hiddenMaskSrv.Reset();
        m_visible.Reset();
        m_visibleSrv.Reset();
        m_visibleUav.Reset();
        m_hiddenBits.clear();
        m_hiddenDirty = false;
        m_bucketInstances = {};
        m_bucketCapacity = {};
        m_bucketBase = {};
        m_meshCount = 0;
        m_instanceCount = 0;
        m_dispatchRowGroups = 1;
        m_dispatchX = 0;
        m_dispatchY = 0;
        m_sceneBytes = 0;
        m_gpuBytes = m_staticBytes;
    }

    bool ShadowCascadeBatcher::UploadScene(std::span<const ShadowMeshData> meshes, std::span<const ShadowInstanceData> instances,
        std::string* outError)
    {
        ClearScene();
        if (!m_initialized) {
            SetError(outError, "ShadowCascadeBatcher::UploadScene called before Initialize.");
            return false;
        }
        if (instances.empty()) {
            return true;
        }
        if (meshes.empty()) {
            SetError(outError, "ShadowCascadeBatcher::UploadScene: instances reference meshes but no mesh was supplied.");
            return false;
        }
        if (meshes.size() > 0xFFFFFFFFull || instances.size() > 0x7FFFFFFFull) {
            SetError(outError, "ShadowCascadeBatcher::UploadScene: scene too large.");
            return false;
        }

        // ---- meshes -> unified vertex / index buffers -----------------------------------------------------
        std::uint64_t totalVertices = 0;
        std::uint64_t totalIndices = 0;
        for (std::size_t m = 0; m < meshes.size(); ++m) {
            const ShadowMeshData& mesh = meshes[m];
            if (mesh.indices.size() % 3u != 0u) {
                SetError(outError, "ShadowCascadeBatcher::UploadScene: mesh " + std::to_string(m) + " index count is not a multiple of 3.");
                return false;
            }
            for (std::uint32_t index : mesh.indices) {
                if (index >= mesh.vertices.size()) {
                    SetError(outError, "ShadowCascadeBatcher::UploadScene: mesh " + std::to_string(m) + " has an out-of-range index.");
                    return false;
                }
            }
            totalVertices += mesh.vertices.size();
            totalIndices += mesh.indices.size();
        }
        if (totalVertices > 0x7FFFFFFFull || totalIndices > 0x7FFFFFFFull) {
            SetError(outError, "ShadowCascadeBatcher::UploadScene: vertex / index totals exceed 2^31.");
            return false;
        }

        std::vector<ShadowVertex> vertices;
        std::vector<std::uint32_t> indices;
        std::vector<ShadowMeshGpu> meshGpu(meshes.size());
        vertices.reserve(static_cast<std::size_t>(totalVertices));
        indices.reserve(static_cast<std::size_t>(totalIndices));
        for (std::size_t m = 0; m < meshes.size(); ++m) {
            const ShadowMeshData& mesh = meshes[m];
            ShadowMeshGpu& g = meshGpu[m];
            const auto triangles = static_cast<std::uint32_t>(mesh.indices.size() / 3u);
            g.vertexOffset = static_cast<std::uint32_t>(vertices.size());
            g.indexOffset = static_cast<std::uint32_t>(indices.size());
            g.triangleCount = triangles;
            g.chunkCount = (triangles + kShadowChunkTriangles - 1u) / kShadowChunkTriangles;
            g.diffuseSlice = mesh.diffuseAtlasSlice;
            g.alphaThreshold = mesh.alphaThreshold;
            g.flags = (mesh.isAlphaTest ? kShadowFlagAlphaTest : 0u) | (mesh.isDoubleSided ? kShadowFlagDoubleSided : 0u);
            g.pad = 0;
            vertices.insert(vertices.end(), mesh.vertices.begin(), mesh.vertices.end());
            indices.insert(indices.end(), mesh.indices.begin(), mesh.indices.end());
        }

        // ---- instances, buckets, hidden mask --------------------------------------------------------------
        std::vector<ShadowInstanceGpu> instGpu(instances.size());
        std::array<std::uint64_t, kBucketCount> capacity{};
        const auto instanceCount = static_cast<std::uint32_t>(instances.size());
        m_hiddenBits.assign((instanceCount + 31u) / 32u, 0u);
        for (std::uint32_t i = 0; i < instanceCount; ++i) {
            const ShadowInstanceData& src = instances[i];
            if (src.meshIndex >= meshes.size()) {
                ClearScene();
                SetError(outError, "ShadowCascadeBatcher::UploadScene: instance " + std::to_string(i) + " references mesh " +
                    std::to_string(src.meshIndex) + " of " + std::to_string(meshes.size()) + ".");
                return false;
            }
            const ShadowMeshGpu& mesh = meshGpu[src.meshIndex];
            ShadowInstanceGpu& g = instGpu[i];
            std::memcpy(g.worldRow0, src.worldRow0.data(), sizeof(g.worldRow0));
            std::memcpy(g.worldRow1, src.worldRow1.data(), sizeof(g.worldRow1));
            std::memcpy(g.worldRow2, src.worldRow2.data(), sizeof(g.worldRow2));
            std::memcpy(g.worldSphere, src.worldSphere.data(), sizeof(g.worldSphere));
            g.meshIndex = src.meshIndex;
            g.flags = (src.flags | mesh.flags) & (kShadowFlagAlphaTest | kShadowFlagDoubleSided);
            g.chunkCount = mesh.chunkCount;
            g.pad = 0;
            if ((src.flags & kShadowFlagHidden) != 0u) {
                m_hiddenBits[i >> 5u] |= 1u << (i & 31u);
            }
            const std::uint32_t bucket = (g.flags & kShadowFlagAlphaTest) ? 2u : ((g.flags & kShadowFlagDoubleSided) ? 1u : 0u);
            if (g.chunkCount > 0u) {
                ++m_bucketInstances[bucket];
                capacity[bucket] += g.chunkCount;
            }
        }
        const std::uint64_t totalRecords = capacity[0] + capacity[1] + capacity[2];
        if (totalRecords > kMaxChunkRecords) {
            ClearScene();
            SetError(outError, "ShadowCascadeBatcher::UploadScene: " + std::to_string(totalRecords) + " chunk records exceed the cap.");
            return false;
        }
        std::uint32_t base = 0;
        for (std::uint32_t b = 0; b < kBucketCount; ++b) {
            m_bucketBase[b] = base;
            m_bucketCapacity[b] = static_cast<std::uint32_t>(capacity[b]);
            base += m_bucketCapacity[b];
        }

        // ---- GPU buffers ----------------------------------------------------------------------------------
        ID3D11Device* dev = m_device.Get();
        HRESULT hr = CreateStructured(dev, sizeof(ShadowVertex), static_cast<UINT>(vertices.size()), vertices.empty() ? nullptr : vertices.data(),
            false, m_vertices, m_verticesSrv, nullptr);
        if (SUCCEEDED(hr)) {
            hr = CreateStructured(dev, 4u, static_cast<UINT>(indices.size()), indices.empty() ? nullptr : indices.data(), false, m_indices,
                m_indicesSrv, nullptr);
        }
        if (SUCCEEDED(hr)) {
            hr = CreateStructured(dev, sizeof(ShadowMeshGpu), static_cast<UINT>(meshGpu.size()), meshGpu.data(), false, m_meshes, m_meshesSrv, nullptr);
        }
        if (SUCCEEDED(hr)) {
            hr = CreateStructured(dev, sizeof(ShadowInstanceGpu), instanceCount, instGpu.data(), false, m_instances, m_instancesSrv, nullptr);
        }
        if (SUCCEEDED(hr)) {
            hr = CreateStructured(dev, 4u, static_cast<UINT>(m_hiddenBits.size()), m_hiddenBits.data(), false, m_hiddenMask, m_hiddenMaskSrv, nullptr);
        }
        if (SUCCEEDED(hr)) {
            hr = CreateStructured(dev, 8u, static_cast<UINT>(totalRecords), nullptr, true, m_visible, m_visibleSrv, &m_visibleUav);
        }

        const std::uint32_t groups = (instanceCount + 63u) / 64u;
        m_dispatchRowGroups = std::min(groups, kMaxDispatchGroups);
        m_dispatchX = m_dispatchRowGroups;
        m_dispatchY = (groups + m_dispatchRowGroups - 1u) / m_dispatchRowGroups;

        if (SUCCEEDED(hr)) {
            ShadowSceneCB scb{};
            scb.instanceCount = instanceCount;
            scb.dispatchRowGroups = m_dispatchRowGroups;
            scb.meshCount = static_cast<std::uint32_t>(meshes.size());
            for (std::uint32_t b = 0; b < kBucketCount; ++b) {
                scb.bucketBase[b] = m_bucketBase[b];
                scb.bucketCapacity[b] = m_bucketCapacity[b];
            }
            hr = CreateConstantBuffer(dev, sizeof(scb), &scb, false, m_sceneCB);
        }
        for (std::uint32_t b = 0; b < kBucketCount && SUCCEEDED(hr); ++b) {
            const ShadowDrawCB dcb{ m_bucketBase[b], m_bucketCapacity[b], b, 0u };
            hr = CreateConstantBuffer(dev, sizeof(dcb), &dcb, false, m_drawCB[b]);
        }
        if (FAILED(hr)) {
            ClearScene();
            SetError(outError, "ShadowCascadeBatcher::UploadScene: GPU buffer creation failed: " + HrToString(hr));
            return false;
        }

        m_meshCount = static_cast<std::uint32_t>(meshes.size());
        m_instanceCount = instanceCount;
        m_hiddenDirty = false;
        m_sceneBytes = static_cast<std::uint64_t>(std::max<std::size_t>(vertices.size(), 1u)) * sizeof(ShadowVertex) +
            static_cast<std::uint64_t>(std::max<std::size_t>(indices.size(), 1u)) * 4u + meshGpu.size() * sizeof(ShadowMeshGpu) +
            instGpu.size() * sizeof(ShadowInstanceGpu) + m_hiddenBits.size() * 4u + std::max<std::uint64_t>(totalRecords, 1u) * 8u +
            sizeof(ShadowSceneCB) + kBucketCount * sizeof(ShadowDrawCB);
        m_gpuBytes = m_staticBytes + m_sceneBytes;
        return true;
    }

    bool ShadowCascadeBatcher::SetInstanceHidden(std::uint32_t instanceIndex, bool hidden)
    {
        if (instanceIndex >= m_instanceCount) {
            return false;
        }
        std::uint32_t& word = m_hiddenBits[instanceIndex >> 5u];
        const std::uint32_t bit = 1u << (instanceIndex & 31u);
        const std::uint32_t updated = hidden ? (word | bit) : (word & ~bit);
        if (updated != word) {
            word = updated;
            m_hiddenDirty = true;
        }
        return true;
    }

    bool ShadowCascadeBatcher::IsInstanceHidden(std::uint32_t instanceIndex) const noexcept
    {
        return instanceIndex < m_instanceCount && ((m_hiddenBits[instanceIndex >> 5u] >> (instanceIndex & 31u)) & 1u) != 0u;
    }

    void ShadowCascadeBatcher::UploadHiddenMaskIfDirty()
    {
        if (m_hiddenDirty && m_hiddenMask) {
            m_context->UpdateSubresource(m_hiddenMask.Get(), 0, nullptr, m_hiddenBits.data(), 0, 0);
            m_hiddenDirty = false;
        }
    }

    std::uint32_t ShadowCascadeBatcher::BucketInstanceCount(std::uint32_t bucket) const noexcept
    {
        return bucket < kBucketCount ? m_bucketInstances[bucket] : 0u;
    }

    std::uint32_t ShadowCascadeBatcher::BucketChunkCapacity(std::uint32_t bucket) const noexcept
    {
        return bucket < kBucketCount ? m_bucketCapacity[bucket] : 0u;
    }

    // =========================================================================================
    // State
    // =========================================================================================
    ID3D11RasterizerState* ShadowCascadeBatcher::GetRasterizerState(const D3D11_RASTERIZER_DESC& desc)
    {
        for (const auto& [key, state] : m_rsCache) {
            if (std::memcmp(&key, &desc, sizeof(desc)) == 0) {
                return state.Get();
            }
        }
        if (m_rsCache.size() >= 64u) {
            m_rsCache.clear();   // live bias tweaks churned; keep the cache bounded
        }
        ComPtr<ID3D11RasterizerState> state;
        if (FAILED(m_device->CreateRasterizerState(&desc, state.GetAddressOf()))) {
            return nullptr;
        }
        m_rsCache.emplace_back(desc, state);
        return state.Get();
    }

    bool ShadowCascadeBatcher::EnsureActiveIndicesCapacity(std::uint32_t count)
    {
        if (count <= m_activeIndicesCapacity && m_activeIndices && m_activeIndicesSrv) {
            return true;
        }
        std::uint32_t cap = std::max(4096u, m_activeIndicesCapacity);
        while (cap < count) {
            cap *= 2u;
        }
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = cap * sizeof(std::uint32_t);
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        bd.StructureByteStride = sizeof(std::uint32_t);
        ComPtr<ID3D11Buffer> buf;
        if (FAILED(m_device->CreateBuffer(&bd, nullptr, buf.GetAddressOf()))) {
            return false;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_UNKNOWN;
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.FirstElement = 0;
        sd.Buffer.NumElements = cap;
        ComPtr<ID3D11ShaderResourceView> srv;
        if (FAILED(m_device->CreateShaderResourceView(buf.Get(), &sd, srv.GetAddressOf()))) {
            return false;
        }
        m_activeIndices = std::move(buf);
        m_activeIndicesSrv = std::move(srv);
        m_activeIndicesCapacity = cap;
        return true;
    }

    // =========================================================================================
    // Render
    // =========================================================================================
    bool ShadowCascadeBatcher::RenderCascade(const ShadowCascadeDesc& cascade, ShadowCascadeStats* outStats)
    {
        if (outStats) {
            *outStats = {};
        }
        if (!m_initialized || !HasScene() || !cascade.shadowDSV || cascade.cascadeIndex >= kMaxShadowCascades ||
            cascade.viewport.Width <= 0.0f || cascade.viewport.Height <= 0.0f) {
            return false;
        }
        ID3D11DeviceContext* ctx = m_context.Get();

        // ---- rasterizer states (cloned live bias, forced scissor) -----------------------------------------
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_BACK;
        rd.FrontCounterClockwise = FALSE;
        rd.DepthBias = 0;
        rd.DepthBiasClamp = 0.0f;
        rd.SlopeScaledDepthBias = 0.0f;
        rd.DepthClipEnable = TRUE;
        if (cascade.liveCascadeRS) {
            D3D11_RASTERIZER_DESC live{};
            cascade.liveCascadeRS->GetDesc(&live);
            rd.DepthBias = live.DepthBias;
            rd.DepthBiasClamp = live.DepthBiasClamp;
            rd.SlopeScaledDepthBias = live.SlopeScaledDepthBias;
            rd.DepthClipEnable = live.DepthClipEnable;
            rd.FrontCounterClockwise = live.FrontCounterClockwise;
        }
        rd.ScissorEnable = TRUE;
        rd.MultisampleEnable = FALSE;
        rd.AntialiasedLineEnable = FALSE;
        ID3D11RasterizerState* rsBack = GetRasterizerState(rd);
        rd.CullMode = D3D11_CULL_NONE;
        ID3D11RasterizerState* rsNone = GetRasterizerState(rd);
        if (!rsBack || !rsNone) {
            return false;
        }

        D3D11_RECT scissor = cascade.scissorRect;
        if (RectEmpty(scissor)) {
            scissor.left = static_cast<LONG>(std::floor(cascade.viewport.TopLeftX));
            scissor.top = static_cast<LONG>(std::floor(cascade.viewport.TopLeftY));
            scissor.right = static_cast<LONG>(std::ceil(cascade.viewport.TopLeftX + cascade.viewport.Width));
            scissor.bottom = static_cast<LONG>(std::ceil(cascade.viewport.TopLeftY + cascade.viewport.Height));
        }

        UploadHiddenMaskIfDirty();

        // ---- optional exact suppressed-instance subset ---------------------------------------------------
        std::uint32_t activeCount = 0;
        std::uint32_t dispatchRowGroups = m_dispatchRowGroups;
        std::uint32_t dispatchX = m_dispatchX;
        std::uint32_t dispatchY = m_dispatchY;
        if (!cascade.activeInstanceIndices.empty()) {
            const auto req = static_cast<std::uint32_t>(cascade.activeInstanceIndices.size());
            if (EnsureActiveIndicesCapacity(req)) {
                D3D11_MAPPED_SUBRESOURCE am{};
                if (SUCCEEDED(ctx->Map(m_activeIndices.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &am))) {
                    std::memcpy(am.pData, cascade.activeInstanceIndices.data(), req * sizeof(std::uint32_t));
                    ctx->Unmap(m_activeIndices.Get(), 0);
                    activeCount = req;
                    const std::uint32_t groups = (activeCount + 63u) / 64u;
                    dispatchRowGroups = std::min(groups, kMaxDispatchGroups);
                    dispatchX = dispatchRowGroups;
                    dispatchY = (groups + dispatchRowGroups - 1u) / dispatchRowGroups;
                }
            }
        }

        // ---- cascade constants ----------------------------------------------------------------------------
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(ctx->Map(m_cascadeCB.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            return false;
        }
        ShadowCascadeCB ccb{};
        ccb.viewProjRel = cascade.viewProjRel;
        ccb.posAdjust[0] = cascade.posAdjust.x;
        ccb.posAdjust[1] = cascade.posAdjust.y;
        ccb.posAdjust[2] = cascade.posAdjust.z;
        ccb.clampedPancake = cascade.clampedPancake ? 1u : 0u;
        for (int p = 0; p < 6; ++p) {
            ccb.clipPlanes[p] = cascade.clipPlanes[p];
        }
        // When an explicit Skyrim-culled active index list is supplied, every entry already passed Skyrim's own
        // BSCullingProcess for this cascade; skip redundant world-plane rejection so nothing is over-culled.
        ccb.hasClipPlanes = (activeCount == 0 && cascade.hasClipPlanes) ? 1u : 0u;
        ccb.activeIndexCount = activeCount;
        ccb.activeDispatchRowGroups = dispatchRowGroups;
        ccb.isParabolic = cascade.isParabolic ? 1u : 0u;
        ccb.parabolaParam[0] = cascade.parabolaParam.x;
        ccb.parabolaParam[1] = cascade.parabolaParam.y;
        ccb.parabolaParam[2] = 0.0f;
        ccb.parabolaParam[3] = 0.0f;
        std::memcpy(mapped.pData, &ccb, sizeof(ccb));
        ctx->Unmap(m_cascadeCB.Get(), 0);

        // ---- timing / stats slot (never stalls unless outStats was requested) ------------------------------
        CascadeRing& ring = m_rings[cascade.cascadeIndex];
        for (QuerySlot& s : ring.slots) {
            ResolveSlot(cascade.cascadeIndex, s, false);
        }
        QuerySlot* slot = &ring.slots[ring.next];
        if (slot->pending && !ResolveSlot(cascade.cascadeIndex, *slot, outStats != nullptr)) {
            slot = nullptr;   // GPU is > kQueryRingSize cascades behind: skip timing rather than stall
        }
        if (slot) {
            ctx->Begin(slot->disjoint.Get());
            ctx->End(slot->begin.Get());
        }

        // ---- cull + args ----------------------------------------------------------------------------------
        const UINT zero[4] = { 0u, 0u, 0u, 0u };
        ctx->ClearUnorderedAccessViewUint(m_countersUav.Get(), zero);

        ID3D11Buffer* csCbs[2] = { m_sceneCB.Get(), m_cascadeCB.Get() };
        ID3D11ShaderResourceView* csSrvs[7] = { m_instancesSrv.Get(), nullptr, m_hiddenMaskSrv.Get(), nullptr, nullptr,
            nullptr, activeCount > 0 ? m_activeIndicesSrv.Get() : nullptr };
        ID3D11UnorderedAccessView* csUavs[3] = { m_visibleUav.Get(), m_countersUav.Get(), m_argsUav.Get() };
        ctx->CSSetShader(m_csCull.Get(), nullptr, 0);
        ctx->CSSetConstantBuffers(0, 2, csCbs);
        ctx->CSSetShaderResources(0, 7, csSrvs);
        ctx->CSSetUnorderedAccessViews(0, 3, csUavs, nullptr);
        ctx->Dispatch(dispatchX, dispatchY, 1);
        ctx->CSSetShader(m_csArgs.Get(), nullptr, 0);
        ctx->Dispatch(1, 1, 1);

        ID3D11ShaderResourceView* nullSrvs[11] = {};
        ID3D11UnorderedAccessView* nullUavs[3] = {};
        ID3D11Buffer* nullCbs[2] = {};
        ctx->CSSetUnorderedAccessViews(0, 3, nullUavs, nullptr);
        ctx->CSSetShaderResources(0, 7, nullSrvs);
        ctx->CSSetConstantBuffers(0, 2, nullCbs);
        ctx->CSSetShader(nullptr, nullptr, 0);

        // ---- draw -----------------------------------------------------------------------------------------
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->HSSetShader(nullptr, nullptr, 0);
        ctx->DSSetShader(nullptr, nullptr, 0);
        ctx->GSSetShader(nullptr, nullptr, 0);
        ID3D11ShaderResourceView* vsSrvs[6] = { m_instancesSrv.Get(), m_meshesSrv.Get(), nullptr, m_verticesSrv.Get(), m_indicesSrv.Get(),
            m_visibleSrv.Get() };
        ctx->VSSetShaderResources(0, 6, vsSrvs);
        ctx->VSSetConstantBuffers(1, 1, m_cascadeCB.GetAddressOf());
        ctx->RSSetViewports(1, &cascade.viewport);
        ctx->RSSetScissorRects(1, &scissor);
        ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
        ctx->OMSetDepthStencilState(cascade.liveCascadeDSS ? cascade.liveCascadeDSS : m_defaultDss.Get(),
            cascade.liveCascadeDSS ? cascade.stencilRef : 0u);
        ctx->OMSetRenderTargets(0, nullptr, cascade.shadowDSV);

        std::uint32_t draws = 0;
        bool alphaBound = false;
        for (std::uint32_t b = 0; b < kBucketCount; ++b) {
            if (m_bucketCapacity[b] == 0u) {
                continue;   // scene has no instance in this bucket: draw never issued
            }
            ctx->VSSetConstantBuffers(2, 1, m_drawCB[b].GetAddressOf());
            ctx->RSSetState(b == 0u ? rsBack : rsNone);
            if (b == 2u) {
                ID3D11ShaderResourceView* atlas[] = {
                    m_atlasSrv ? m_atlasSrv.Get() : m_whiteAtlasSrv.Get(),
                    m_overflowAtlasSrv ? m_overflowAtlasSrv.Get() : m_whiteAtlasSrv.Get()
                };
                ctx->VSSetShader(cascade.isParabolic ? m_vsParabolicAlpha.Get() : m_vsAlpha.Get(), nullptr, 0);
                ctx->PSSetShader(m_psAlpha.Get(), nullptr, 0);
                ctx->PSSetShaderResources(10, 2, atlas);
                ctx->PSSetSamplers(0, 1, m_sampler.GetAddressOf());
                alphaBound = true;
            } else {
                ctx->VSSetShader(cascade.isParabolic ? m_vsParabolicDepth.Get() : m_vsDepth.Get(), nullptr, 0);
                ctx->PSSetShader(nullptr, nullptr, 0);
            }
            ctx->DrawInstancedIndirect(m_args.Get(), b * 16u);
            ++draws;
        }

        ctx->VSSetShaderResources(0, 6, nullSrvs);
        if (alphaBound) {
            ctx->PSSetShaderResources(10, 2, nullSrvs);
        }
        ctx->OMSetRenderTargets(0, nullptr, nullptr);

        // ---- close the timing slot ------------------------------------------------------------------------
        if (slot) {
            ctx->End(slot->end.Get());
            D3D11_BOX box{ 0u, 0u, 0u, kCounterBytes, 1u, 1u };
            ctx->CopySubresourceRegion(slot->counters.Get(), 0, 0, 0, 0, m_counters.Get(), 0, &box);
            ctx->End(slot->disjoint.Get());
            slot->partial = {};
            slot->partial.sourceFrame = cascade.sourceFrame;
            slot->partial.sourcePass = cascade.sourcePass;
            slot->partial.activeCount = activeCount;
            slot->partial.totalInstances = m_instanceCount;
            slot->partial.indirectDraws = draws;
            slot->sequence = ++ring.submitted;
            slot->pending = true;
            ring.next = (ring.next + 1u) % kQueryRingSize;
        }

        if (outStats) {
            if (slot && ResolveSlot(cascade.cascadeIndex, *slot, true)) {
                *outStats = ring.latest;
            } else {
                outStats->totalInstances = m_instanceCount;
                outStats->indirectDraws = draws;
            }
        }
        return true;
    }

    bool ShadowCascadeBatcher::ResolveSlot(std::uint32_t cascadeIndex, QuerySlot& slot, bool blocking)
    {
        if (!slot.pending) {
            return true;
        }
        ID3D11DeviceContext* ctx = m_context.Get();
        const UINT getFlags = blocking ? 0u : D3D11_ASYNC_GETDATA_DONOTFLUSH;

        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        UINT64 t0 = 0;
        UINT64 t1 = 0;
        auto wait = [&](ID3D11Query* q, void* data, UINT size) -> bool {
            HRESULT hr;
            while ((hr = ctx->GetData(q, data, size, getFlags)) == S_FALSE) {
                if (!blocking) {
                    return false;
                }
                std::this_thread::yield();
            }
            return SUCCEEDED(hr);
        };
        const bool djOk = wait(slot.disjoint.Get(), &dj, sizeof(dj));
        if (!djOk && !blocking) {
            return false;
        }
        const bool t0Ok = wait(slot.begin.Get(), &t0, sizeof(t0));
        const bool t1Ok = wait(slot.end.Get(), &t1, sizeof(t1));
        if (!blocking && (!t0Ok || !t1Ok)) {
            return false;
        }

        D3D11_MAPPED_SUBRESOURCE mapped{};
        HRESULT hr;
        while ((hr = ctx->Map(slot.counters.Get(), 0, D3D11_MAP_READ, blocking ? 0u : D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)) ==
               DXGI_ERROR_WAS_STILL_DRAWING) {
            if (!blocking) {
                return false;
            }
            std::this_thread::yield();
        }
        ShadowCascadeStats st = slot.partial;
        if (SUCCEEDED(hr)) {
            std::uint32_t c[8]{};
            std::memcpy(c, mapped.pData, sizeof(c));
            ctx->Unmap(slot.counters.Get(), 0);
            st.opaqueChunks = std::min(c[0], m_bucketCapacity[0]);
            st.doubleSidedChunks = std::min(c[1], m_bucketCapacity[1]);
            st.alphaTestChunks = std::min(c[2], m_bucketCapacity[2]);
            st.overflowFlags = c[3];
            st.visibleOpaqueInstances = c[4];
            st.visibleDoubleSidedInstances = c[5];
            st.visibleAlphaTestInstances = c[6];
            st.valid = true;
        }
        if (djOk && t0Ok && t1Ok && !dj.Disjoint && dj.Frequency > 0 && t1 >= t0) {
            st.gpuMs = static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(dj.Frequency);
        }
        slot.pending = false;
        CascadeRing& ring = m_rings[cascadeIndex];
        if (st.valid && slot.sequence > ring.latestSequence) {
            ring.latest = st;
            ring.latestSequence = slot.sequence;
        }
        return true;
    }

    ShadowCascadeStats ShadowCascadeBatcher::ReadbackLatestStats(std::uint32_t cascadeIndex)
    {
        if (!m_initialized || cascadeIndex >= kMaxShadowCascades) {
            return {};
        }
        for (QuerySlot& s : m_rings[cascadeIndex].slots) {
            ResolveSlot(cascadeIndex, s, false);
        }
        return m_rings[cascadeIndex].latest;
    }

    double ShadowCascadeBatcher::LatestCascadeGpuMs(std::uint32_t cascadeIndex) const noexcept
    {
        return cascadeIndex < kMaxShadowCascades ? m_rings[cascadeIndex].latest.gpuMs : 0.0;
    }
}
