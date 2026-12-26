// SkyrimNanite Stage 3a-A - headless D3D11 GPU tests for the static shadow cascade batcher.
//
// Correctness tests request the D3D11 debug layer. The opt-in CPU submission benchmark uses a retail device.

#include "viewer/ShadowCascadeBatcher.h"
#include "viewer/StandaloneD3D11.h"

#include <catch2/catch_test_macros.hpp>

#include <d3dcompiler.h>
#include <dxgi.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <vector>

#ifndef SNAN_SHADOW_SHADER_DIR
#error "SNAN_SHADOW_SHADER_DIR must point at src/viewer/Shaders"
#endif

using Microsoft::WRL::ComPtr;
using namespace DirectX;
using namespace snan;
using namespace snan::viewer;

namespace
{
    constexpr UINT kAtlasSize = 2048;
    constexpr UINT kQuadSize = 1024;

    // -----------------------------------------------------------------------------------------------
    // Device + debug layer
    // -----------------------------------------------------------------------------------------------
    struct Gpu
    {
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11DeviceContext> ctx;
        ComPtr<ID3D11InfoQueue> infoQueue;
        bool debugLayer = false;
        std::string adapter;
    };

    struct DebugCounts
    {
        std::uint64_t corruption = 0;
        std::uint64_t errors = 0;
        std::uint64_t warnings = 0;
        std::uint64_t info = 0;
        std::vector<std::string> text;
        std::uint64_t Bad() const { return corruption + errors + warnings; }
    };

    std::uint64_t g_totalDebugBad = 0;
    std::uint64_t g_totalDebugInfo = 0;

    Gpu MakeGpu(bool requestDebug = true)
    {
        Gpu g;
        UINT flags = requestDebug ? D3D11_CREATE_DEVICE_DEBUG : 0u;
        const HRESULT hr = CreateStandaloneDevice(flags, g.device.GetAddressOf(), g.ctx.GetAddressOf());
        REQUIRE(hr != DXGI_ERROR_NOT_FOUND);
        if (FAILED(hr)) {
            SKIP("No hardware D3D11 adapter available.");
        }
        g.debugLayer = (flags & D3D11_CREATE_DEVICE_DEBUG) != 0;
        if (g.debugLayer && SUCCEEDED(g.device.As(&g.infoQueue))) {
            g.infoQueue->SetMessageCountLimit(4096);
            g.infoQueue->ClearStoredMessages();
        }
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(g.device.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter))) {
            DXGI_ADAPTER_DESC desc{};
            if (SUCCEEDED(adapter->GetDesc(&desc))) {
                char name[128]{};
                std::snprintf(name, sizeof(name), "%ls", desc.Description);
                g.adapter = name;
            }
        }
        std::printf("[gpu] adapter: %s, debug layer: %s\n", g.adapter.c_str(), g.debugLayer ? "ON" : (requestDebug ? "UNAVAILABLE" : "OFF"));
        return g;
    }

    DebugCounts DrainDebug(Gpu& g)
    {
        DebugCounts c;
        if (!g.infoQueue) {
            return c;
        }
        const UINT64 n = g.infoQueue->GetNumStoredMessages();
        for (UINT64 i = 0; i < n; ++i) {
            SIZE_T len = 0;
            if (FAILED(g.infoQueue->GetMessage(i, nullptr, &len)) || len == 0) {
                continue;
            }
            std::vector<std::uint8_t> storage(len);
            auto* msg = reinterpret_cast<D3D11_MESSAGE*>(storage.data());
            if (FAILED(g.infoQueue->GetMessage(i, msg, &len))) {
                continue;
            }
            switch (msg->Severity) {
            case D3D11_MESSAGE_SEVERITY_CORRUPTION: ++c.corruption; break;
            case D3D11_MESSAGE_SEVERITY_ERROR: ++c.errors; break;
            case D3D11_MESSAGE_SEVERITY_WARNING: ++c.warnings; break;
            default: ++c.info; break;
            }
            if (msg->Severity <= D3D11_MESSAGE_SEVERITY_WARNING) {
                c.text.emplace_back(msg->pDescription, msg->DescriptionByteLength > 0 ? msg->DescriptionByteLength - 1 : 0);
            }
        }
        g.infoQueue->ClearStoredMessages();
        g_totalDebugBad += c.Bad();
        g_totalDebugInfo += c.info;
        return c;
    }

    void RequireCleanDebugLayer(Gpu& g, const char* label)
    {
        const DebugCounts c = DrainDebug(g);
        for (const std::string& t : c.text) {
            std::printf("[debug-layer] %s\n", t.c_str());
        }
        std::printf("[%s] debug layer: corruption=%llu errors=%llu warnings=%llu info=%llu (running total bad=%llu)\n", label,
            static_cast<unsigned long long>(c.corruption), static_cast<unsigned long long>(c.errors),
            static_cast<unsigned long long>(c.warnings), static_cast<unsigned long long>(c.info),
            static_cast<unsigned long long>(g_totalDebugBad));
        CHECK(c.Bad() == 0u);
    }

    void InitBatcherOrFail(Gpu& g, ShadowCascadeBatcher& b)
    {
        std::string err;
        const bool ok = b.Initialize(g.device.Get(), g.ctx.Get(), StandaloneShaders(SNAN_SHADOW_SHADER_DIR), &err);
        INFO(err);
        REQUIRE(ok);
        REQUIRE(b.IsInitialized());
    }

    // -----------------------------------------------------------------------------------------------
    // 2048x2048 R32_TYPELESS / D32_FLOAT shadow atlas
    // -----------------------------------------------------------------------------------------------
    struct Atlas
    {
        ComPtr<ID3D11Texture2D> tex;
        ComPtr<ID3D11Texture2D> staging;
        ComPtr<ID3D11DepthStencilView> dsv;

        void Create(ID3D11Device* dev)
        {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = kAtlasSize;
            td.Height = kAtlasSize;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R32_TYPELESS;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
            REQUIRE(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, tex.ReleaseAndGetAddressOf())));
            D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
            dd.Format = DXGI_FORMAT_D32_FLOAT;
            dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
            REQUIRE(SUCCEEDED(dev->CreateDepthStencilView(tex.Get(), &dd, dsv.ReleaseAndGetAddressOf())));
            td.Usage = D3D11_USAGE_STAGING;
            td.BindFlags = 0;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            REQUIRE(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, staging.ReleaseAndGetAddressOf())));
        }

        void Clear(ID3D11DeviceContext* ctx) const { ctx->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0); }

        std::vector<float> Read(ID3D11DeviceContext* ctx) const
        {
            ctx->CopyResource(staging.Get(), tex.Get());
            D3D11_MAPPED_SUBRESOURCE m{};
            REQUIRE(SUCCEEDED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)));
            std::vector<float> out(static_cast<std::size_t>(kAtlasSize) * kAtlasSize);
            for (UINT y = 0; y < kAtlasSize; ++y) {
                std::memcpy(&out[static_cast<std::size_t>(y) * kAtlasSize], static_cast<const std::uint8_t*>(m.pData) + static_cast<std::size_t>(y) * m.RowPitch,
                    kAtlasSize * sizeof(float));
            }
            ctx->Unmap(staging.Get(), 0);
            return out;
        }
    };

    float At(const std::vector<float>& d, UINT x, UINT y) { return d[static_cast<std::size_t>(y) * kAtlasSize + x]; }

    D3D11_VIEWPORT QuadrantViewport(std::uint32_t q)
    {
        D3D11_VIEWPORT vp{};
        vp.TopLeftX = static_cast<float>((q & 1u) * kQuadSize);
        vp.TopLeftY = static_cast<float>((q >> 1u) * kQuadSize);
        vp.Width = static_cast<float>(kQuadSize);
        vp.Height = static_cast<float>(kQuadSize);
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        return vp;
    }

    D3D11_RECT QuadrantRect(std::uint32_t q)
    {
        const LONG x = static_cast<LONG>((q & 1u) * kQuadSize);
        const LONG y = static_cast<LONG>((q >> 1u) * kQuadSize);
        return D3D11_RECT{ x, y, x + static_cast<LONG>(kQuadSize), y + static_cast<LONG>(kQuadSize) };
    }

    std::uint32_t QuadrantOf(UINT x, UINT y) { return (x >= kQuadSize ? 1u : 0u) + (y >= kQuadSize ? 2u : 0u); }

    // -----------------------------------------------------------------------------------------------
    // Geometry
    // -----------------------------------------------------------------------------------------------
    // Tessellated box (-0.5,-0.5,0)..(0.5,0.5,1), n x n quads per face, outward-facing clockwise (LH, D3D default) winding.
    ShadowMeshData MakeBoxMesh(int n, bool doubleSided)
    {
        ShadowMeshData m;
        const XMFLOAT3 center{ 0.0f, 0.0f, 0.5f };
        struct Face
        {
            XMFLOAT3 origin, du, dv;
        };
        const Face faces[6] = {
            { { -0.5f, -0.5f, 1.0f }, { 1, 0, 0 }, { 0, 1, 0 } },   // top
            { { -0.5f, -0.5f, 0.0f }, { 1, 0, 0 }, { 0, 1, 0 } },   // bottom
            { { -0.5f, -0.5f, 0.0f }, { 1, 0, 0 }, { 0, 0, 1 } },   // -y
            { { -0.5f, 0.5f, 0.0f }, { 1, 0, 0 }, { 0, 0, 1 } },    // +y
            { { -0.5f, -0.5f, 0.0f }, { 0, 1, 0 }, { 0, 0, 1 } },   // -x
            { { 0.5f, -0.5f, 0.0f }, { 0, 1, 0 }, { 0, 0, 1 } },    // +x
        };
        for (const Face& f : faces) {
            const auto base = static_cast<std::uint32_t>(m.vertices.size());
            for (int j = 0; j <= n; ++j) {
                for (int i = 0; i <= n; ++i) {
                    const float u = static_cast<float>(i) / static_cast<float>(n);
                    const float v = static_cast<float>(j) / static_cast<float>(n);
                    ShadowVertex vert{};
                    vert.x = f.origin.x + f.du.x * u + f.dv.x * v;
                    vert.y = f.origin.y + f.du.y * u + f.dv.y * v;
                    vert.z = f.origin.z + f.du.z * u + f.dv.z * v;
                    vert.u = u;
                    vert.v = v;
                    m.vertices.push_back(vert);
                }
            }
            for (int j = 0; j < n; ++j) {
                for (int i = 0; i < n; ++i) {
                    const std::uint32_t a = base + static_cast<std::uint32_t>(j * (n + 1) + i);
                    const std::uint32_t b = a + 1u;
                    const std::uint32_t c = a + static_cast<std::uint32_t>(n + 1);
                    const std::uint32_t d = c + 1u;
                    for (std::array<std::uint32_t, 3> t : { std::array<std::uint32_t, 3>{ a, b, d }, std::array<std::uint32_t, 3>{ a, d, c } }) {
                        const XMVECTOR p0 = XMVectorSet(m.vertices[t[0]].x, m.vertices[t[0]].y, m.vertices[t[0]].z, 0.0f);
                        const XMVECTOR p1 = XMVectorSet(m.vertices[t[1]].x, m.vertices[t[1]].y, m.vertices[t[1]].z, 0.0f);
                        const XMVECTOR p2 = XMVectorSet(m.vertices[t[2]].x, m.vertices[t[2]].y, m.vertices[t[2]].z, 0.0f);
                        const XMVECTOR nrm = XMVector3Cross(XMVectorSubtract(p1, p0), XMVectorSubtract(p2, p0));
                        const XMVECTOR out = XMVectorSubtract(XMVectorScale(XMVectorAdd(XMVectorAdd(p0, p1), p2), 1.0f / 3.0f), XMLoadFloat3(&center));
                        if (XMVectorGetX(XMVector3Dot(nrm, out)) < 0.0f) {
                            std::swap(t[1], t[2]);   // LH + clockwise-front: cross(b-a, c-a) must point outward
                        }
                        m.indices.insert(m.indices.end(), t.begin(), t.end());
                    }
                }
            }
        }
        m.localSphere = { 0.0f, 0.0f, 0.5f, std::sqrt(0.75f) };
        m.isDoubleSided = doubleSided;
        return m;
    }

    // Unit quad (0,0,0)..(1,1,0), uv = xy.
    ShadowMeshData MakeQuadMesh()
    {
        ShadowMeshData m;
        m.vertices = { { 0, 0, 0, 0, 0 }, { 1, 0, 0, 1, 0 }, { 0, 1, 0, 0, 1 }, { 1, 1, 0, 1, 1 } };
        m.indices = { 0, 1, 3, 0, 3, 2 };
        m.localSphere = { 0.5f, 0.5f, 0.0f, std::sqrt(0.5f) };
        return m;
    }

    struct Xform
    {
        double tx = 0, ty = 0, tz = 0;
        float yaw = 0;
        float sx = 1, sy = 1, sz = 1;
    };

    ShadowInstanceData MakeInstance(std::uint32_t meshIndex, const ShadowMeshData& mesh, const Xform& x, std::uint32_t flags = kShadowFlagNone)
    {
        ShadowInstanceData inst;
        inst.meshIndex = meshIndex;
        const float c = std::cos(x.yaw);
        const float s = std::sin(x.yaw);
        inst.worldRow0 = { c * x.sx, -s * x.sy, 0.0f, static_cast<float>(x.tx) };
        inst.worldRow1 = { s * x.sx, c * x.sy, 0.0f, static_cast<float>(x.ty) };
        inst.worldRow2 = { 0.0f, 0.0f, x.sz, static_cast<float>(x.tz) };
        const auto& ls = mesh.localSphere;
        inst.worldSphere = { inst.worldRow0[0] * ls[0] + inst.worldRow0[1] * ls[1] + inst.worldRow0[2] * ls[2] + inst.worldRow0[3],
            inst.worldRow1[0] * ls[0] + inst.worldRow1[1] * ls[1] + inst.worldRow1[2] * ls[2] + inst.worldRow1[3],
            inst.worldRow2[0] * ls[0] + inst.worldRow2[1] * ls[1] + inst.worldRow2[2] * ls[2] + inst.worldRow2[3],
            ls[3] * std::max({ x.sx, x.sy, x.sz }) };
        inst.flags = flags;
        return inst;
    }

    // -----------------------------------------------------------------------------------------------
    // Directional cascade setup (orthographic, camera-relative)
    // -----------------------------------------------------------------------------------------------
    struct CascadeSetup
    {
        XMFLOAT4X4 viewProjRel{};
        XMFLOAT3 posAdjust{};
        XMFLOAT4 planes[6]{};   // left, right, bottom, top, near, far
    };

    CascadeSetup MakeCascade(const std::array<double, 3>& center, XMFLOAT3 lightDir, float width, float eyeDistance, float zNear, float zFar,
        const std::array<double, 3>& posAdjust, XMFLOAT3 up = { 0.0f, 1.0f, 0.0f })
    {
        CascadeSetup cs;
        cs.posAdjust = { static_cast<float>(posAdjust[0]), static_cast<float>(posAdjust[1]), static_cast<float>(posAdjust[2]) };
        const XMVECTOR dir = XMVector3Normalize(XMLoadFloat3(&lightDir));
        const XMFLOAT3 centerRel{ static_cast<float>(center[0] - posAdjust[0]), static_cast<float>(center[1] - posAdjust[1]),
            static_cast<float>(center[2] - posAdjust[2]) };
        const XMVECTOR target = XMLoadFloat3(&centerRel);
        const XMVECTOR eye = XMVectorSubtract(target, XMVectorScale(dir, eyeDistance));
        const XMMATRIX view = XMMatrixLookAtLH(eye, target, XMLoadFloat3(&up));
        const XMMATRIX proj = XMMatrixOrthographicLH(width, width, zNear, zFar);
        XMStoreFloat4x4(&cs.viewProjRel, XMMatrixMultiply(view, proj));

        // World-space planes (double precision): clip_j = sum_i (p_i - P_i) * M[i][j] + M[3][j].
        const XMFLOAT4X4& M = cs.viewProjRel;
        auto col = [&](int j, double out[4]) {
            for (int i = 0; i < 3; ++i) {
                out[i] = M.m[i][j];
            }
            out[3] = static_cast<double>(M.m[3][j]) - (posAdjust[0] * M.m[0][j] + posAdjust[1] * M.m[1][j] + posAdjust[2] * M.m[2][j]);
        };
        double c0[4], c1[4], c2[4], c3[4];
        col(0, c0);
        col(1, c1);
        col(2, c2);
        col(3, c3);
        double p[6][4];
        for (int k = 0; k < 4; ++k) {
            p[0][k] = c3[k] + c0[k];
            p[1][k] = c3[k] - c0[k];
            p[2][k] = c3[k] + c1[k];
            p[3][k] = c3[k] - c1[k];
            p[4][k] = c2[k];
            p[5][k] = c3[k] - c2[k];
        }
        for (int i = 0; i < 6; ++i) {
            const double len = std::sqrt(p[i][0] * p[i][0] + p[i][1] * p[i][1] + p[i][2] * p[i][2]);
            cs.planes[i] = { static_cast<float>(p[i][0] / len), static_cast<float>(p[i][1] / len), static_cast<float>(p[i][2] / len),
                static_cast<float>(p[i][3] / len) };
        }
        return cs;
    }

    ShadowCascadeDesc MakeDesc(const CascadeSetup& cs, std::uint32_t cascadeIndex, std::uint32_t quadrant, ID3D11DepthStencilView* dsv,
        ID3D11RasterizerState* liveRS = nullptr, bool clamped = true)
    {
        ShadowCascadeDesc d;
        d.cascadeIndex = cascadeIndex;
        d.viewProjRel = cs.viewProjRel;
        d.posAdjust = cs.posAdjust;
        for (int i = 0; i < 6; ++i) {
            d.clipPlanes[i] = cs.planes[i];
        }
        d.hasClipPlanes = true;
        d.viewport = QuadrantViewport(quadrant);
        d.scissorRect = QuadrantRect(quadrant);
        d.shadowDSV = dsv;
        d.liveCascadeRS = liveRS;
        d.clampedPancake = clamped;
        return d;
    }

    // -----------------------------------------------------------------------------------------------
    // Reference renderer: one DrawIndexed per instance, identical transform math.
    // -----------------------------------------------------------------------------------------------
    const char* kReferenceHlsl = R"(
cbuffer RefCascade : register(b0)
{
    row_major float4x4 VP;
    float3 PosAdjust;
    uint   Clamped;
};
cbuffer RefInstance : register(b1)
{
    float4 Row0;
    float4 Row1;
    float4 Row2;
};
float4 VSRef(float3 pos : POSITION) : SV_Position
{
    const float3 rel = float3(dot(pos, Row0.xyz) + (Row0.w - PosAdjust.x),
                              dot(pos, Row1.xyz) + (Row1.w - PosAdjust.y),
                              dot(pos, Row2.xyz) + (Row2.w - PosAdjust.z));
    float4 clip = mul(float4(rel, 1.0f), VP);
    if (Clamped != 0)
    {
        clip.z = max(clip.z, 0.0f);
    }
    return clip;
}
)";

    struct ReferenceRenderer
    {
        ComPtr<ID3D11VertexShader> vs;
        ComPtr<ID3D11InputLayout> layout;
        ComPtr<ID3D11Buffer> cascadeCB;
        ComPtr<ID3D11Buffer> instanceCB;
        ComPtr<ID3D11DepthStencilState> dss;
        std::vector<ComPtr<ID3D11Buffer>> vbs;
        std::vector<ComPtr<ID3D11Buffer>> ibs;
        std::vector<UINT> indexCounts;
        std::uint64_t drawCalls = 0;

        void Init(ID3D11Device* dev, const std::vector<ShadowMeshData>& meshes)
        {
            ComPtr<ID3DBlob> blob;
            ComPtr<ID3DBlob> errors;
            const HRESULT hr = D3DCompile(kReferenceHlsl, std::strlen(kReferenceHlsl), "RefShadow", nullptr, nullptr, "VSRef", "vs_5_0",
                D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, blob.GetAddressOf(), errors.GetAddressOf());
            INFO((errors ? std::string(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize()) : std::string()));
            REQUIRE(SUCCEEDED(hr));
            REQUIRE(SUCCEEDED(dev->CreateVertexShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, vs.GetAddressOf())));
            const D3D11_INPUT_ELEMENT_DESC ie{ "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 };
            REQUIRE(SUCCEEDED(dev->CreateInputLayout(&ie, 1, blob->GetBufferPointer(), blob->GetBufferSize(), layout.GetAddressOf())));
            D3D11_BUFFER_DESC bd{};
            bd.Usage = D3D11_USAGE_DYNAMIC;
            bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            bd.ByteWidth = 96;
            REQUIRE(SUCCEEDED(dev->CreateBuffer(&bd, nullptr, cascadeCB.GetAddressOf())));
            bd.ByteWidth = 48;
            REQUIRE(SUCCEEDED(dev->CreateBuffer(&bd, nullptr, instanceCB.GetAddressOf())));
            D3D11_DEPTH_STENCIL_DESC dd{};
            dd.DepthEnable = TRUE;
            dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
            dd.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
            REQUIRE(SUCCEEDED(dev->CreateDepthStencilState(&dd, dss.GetAddressOf())));
            for (const ShadowMeshData& m : meshes) {
                D3D11_BUFFER_DESC vb{};
                vb.Usage = D3D11_USAGE_IMMUTABLE;
                vb.BindFlags = D3D11_BIND_VERTEX_BUFFER;
                vb.ByteWidth = static_cast<UINT>(m.vertices.size() * sizeof(ShadowVertex));
                D3D11_SUBRESOURCE_DATA init{ m.vertices.data(), 0, 0 };
                ComPtr<ID3D11Buffer> v;
                REQUIRE(SUCCEEDED(dev->CreateBuffer(&vb, &init, v.GetAddressOf())));
                vb.BindFlags = D3D11_BIND_INDEX_BUFFER;
                vb.ByteWidth = static_cast<UINT>(m.indices.size() * sizeof(std::uint32_t));
                init.pSysMem = m.indices.data();
                ComPtr<ID3D11Buffer> i;
                REQUIRE(SUCCEEDED(dev->CreateBuffer(&vb, &init, i.GetAddressOf())));
                vbs.push_back(v);
                ibs.push_back(i);
                indexCounts.push_back(static_cast<UINT>(m.indices.size()));
            }
        }

        // rsBack / rsNone must replicate the batcher's cloned states (ScissorEnable = TRUE).
        // Keep Catch2 reporting outside the measured per-draw loop.
        [[nodiscard]] bool RenderCascade(ID3D11DeviceContext* ctx, const ShadowCascadeDesc& d, const std::vector<ShadowMeshData>& meshes,
            const std::vector<ShadowInstanceData>& instances, ID3D11RasterizerState* rsBack, ID3D11RasterizerState* rsNone)
        {
            D3D11_MAPPED_SUBRESOURCE m{};
            if (FAILED(ctx->Map(cascadeCB.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                return false;
            }
            std::uint8_t cb[96]{};
            std::memcpy(cb, &d.viewProjRel, 64);
            std::memcpy(cb + 64, &d.posAdjust, 12);
            const std::uint32_t clamped = d.clampedPancake ? 1u : 0u;
            std::memcpy(cb + 76, &clamped, 4);
            std::memcpy(m.pData, cb, sizeof(cb));
            ctx->Unmap(cascadeCB.Get(), 0);

            ctx->IASetInputLayout(layout.Get());
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx->VSSetShader(vs.Get(), nullptr, 0);
            ID3D11Buffer* cbs[2] = { cascadeCB.Get(), instanceCB.Get() };
            ctx->VSSetConstantBuffers(0, 2, cbs);
            ctx->PSSetShader(nullptr, nullptr, 0);
            ctx->RSSetViewports(1, &d.viewport);
            ctx->RSSetScissorRects(1, &d.scissorRect);
            ctx->OMSetDepthStencilState(dss.Get(), 0);
            ctx->OMSetRenderTargets(0, nullptr, d.shadowDSV);
            for (const ShadowInstanceData& inst : instances) {
                if (inst.flags & kShadowFlagHidden) {
                    continue;
                }
                const ShadowMeshData& mesh = meshes[inst.meshIndex];
                const bool doubleSided = mesh.isDoubleSided || (inst.flags & kShadowFlagDoubleSided);
                ctx->RSSetState(doubleSided ? rsNone : rsBack);
                if (FAILED(ctx->Map(instanceCB.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                    ctx->OMSetRenderTargets(0, nullptr, nullptr);
                    return false;
                }
                float rows[12];
                std::memcpy(rows, inst.worldRow0.data(), 16);
                std::memcpy(rows + 4, inst.worldRow1.data(), 16);
                std::memcpy(rows + 8, inst.worldRow2.data(), 16);
                std::memcpy(m.pData, rows, sizeof(rows));
                ctx->Unmap(instanceCB.Get(), 0);
                const UINT stride = sizeof(ShadowVertex);
                const UINT offset = 0;
                ctx->IASetVertexBuffers(0, 1, vbs[inst.meshIndex].GetAddressOf(), &stride, &offset);
                ctx->IASetIndexBuffer(ibs[inst.meshIndex].Get(), DXGI_FORMAT_R32_UINT, 0);
                ctx->DrawIndexed(indexCounts[inst.meshIndex], 0, 0);
                ++drawCalls;
            }
            ctx->OMSetRenderTargets(0, nullptr, nullptr);
            return true;
        }
    };

    struct GpuTimer
    {
        ComPtr<ID3D11Query> disjoint, begin, end;
        void Init(ID3D11Device* dev)
        {
            D3D11_QUERY_DESC qd{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
            REQUIRE(SUCCEEDED(dev->CreateQuery(&qd, disjoint.GetAddressOf())));
            qd.Query = D3D11_QUERY_TIMESTAMP;
            REQUIRE(SUCCEEDED(dev->CreateQuery(&qd, begin.GetAddressOf())));
            REQUIRE(SUCCEEDED(dev->CreateQuery(&qd, end.GetAddressOf())));
        }
        void Begin(ID3D11DeviceContext* ctx)
        {
            ctx->Begin(disjoint.Get());
            ctx->End(begin.Get());
        }
        double EndMs(ID3D11DeviceContext* ctx)
        {
            ctx->End(end.Get());
            ctx->End(disjoint.Get());
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
            UINT64 t0 = 0, t1 = 0;
            while (ctx->GetData(disjoint.Get(), &dj, sizeof(dj), 0) == S_FALSE) {
                std::this_thread::yield();
            }
            while (ctx->GetData(begin.Get(), &t0, sizeof(t0), 0) == S_FALSE) {
                std::this_thread::yield();
            }
            while (ctx->GetData(end.Get(), &t1, sizeof(t1), 0) == S_FALSE) {
                std::this_thread::yield();
            }
            return dj.Disjoint || dj.Frequency == 0 ? 0.0 : static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(dj.Frequency);
        }
    };

    D3D11_RASTERIZER_DESC ClonedRasterizerDesc(const D3D11_RASTERIZER_DESC& live, D3D11_CULL_MODE cull)
    {
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = cull;
        rd.FrontCounterClockwise = live.FrontCounterClockwise;
        rd.DepthBias = live.DepthBias;
        rd.DepthBiasClamp = live.DepthBiasClamp;
        rd.SlopeScaledDepthBias = live.SlopeScaledDepthBias;
        rd.DepthClipEnable = live.DepthClipEnable;
        rd.ScissorEnable = TRUE;
        return rd;
    }

    ComPtr<ID3D11RasterizerState> MakeLiveRS(ID3D11Device* dev, INT depthBias, float slope, float clampValue, BOOL depthClip, BOOL scissor)
    {
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_FRONT;   // deliberately "wrong": the batcher must only clone bias / clip / winding
        rd.DepthBias = depthBias;
        rd.SlopeScaledDepthBias = slope;
        rd.DepthBiasClamp = clampValue;
        rd.DepthClipEnable = depthClip;
        rd.ScissorEnable = scissor;
        ComPtr<ID3D11RasterizerState> rs;
        REQUIRE(SUCCEEDED(dev->CreateRasterizerState(&rd, rs.GetAddressOf())));
        return rs;
    }

    // Pixel center of a world point projected through a cascade into its quadrant.
    bool ProjectToPixel(const CascadeSetup& cs, std::uint32_t quadrant, const std::array<double, 3>& world, int& px, int& py, float& depth)
    {
        const XMFLOAT3 rel{ static_cast<float>(world[0] - cs.posAdjust.x), static_cast<float>(world[1] - cs.posAdjust.y),
            static_cast<float>(world[2] - cs.posAdjust.z) };
        const XMVECTOR clip = XMVector4Transform(XMVectorSet(rel.x, rel.y, rel.z, 1.0f), XMLoadFloat4x4(&cs.viewProjRel));
        const float w = XMVectorGetW(clip);
        const float nx = XMVectorGetX(clip) / w;
        const float ny = XMVectorGetY(clip) / w;
        depth = XMVectorGetZ(clip) / w;
        const D3D11_VIEWPORT vp = QuadrantViewport(quadrant);
        px = static_cast<int>(std::floor(vp.TopLeftX + (nx * 0.5f + 0.5f) * vp.Width));
        py = static_cast<int>(std::floor(vp.TopLeftY + (0.5f - ny * 0.5f) * vp.Height));
        return px >= static_cast<int>(vp.TopLeftX) && px < static_cast<int>(vp.TopLeftX + vp.Width) && py >= static_cast<int>(vp.TopLeftY) &&
            py < static_cast<int>(vp.TopLeftY + vp.Height);
    }
}

// =================================================================================================
// 0. Debug-layer canary: proves the info queue really captures hazards, so "0 messages" below is meaningful
// =================================================================================================
TEST_CASE("Stage3a: debug layer canary captures a deliberate SRV/UAV hazard", "[stage3a][gpu][shadow][canary]")
{
    Gpu g = MakeGpu();
    if (!g.infoQueue) {
        WARN("D3D11 debug layer unavailable: debug-message assertions in this suite are vacuous.");
        return;
    }
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 64;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = 4;
    ComPtr<ID3D11Buffer> buf;
    REQUIRE(SUCCEEDED(g.device->CreateBuffer(&bd, nullptr, buf.GetAddressOf())));
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    REQUIRE(SUCCEEDED(g.device->CreateShaderResourceView(buf.Get(), nullptr, srv.GetAddressOf())));
    REQUIRE(SUCCEEDED(g.device->CreateUnorderedAccessView(buf.Get(), nullptr, uav.GetAddressOf())));
    g.ctx->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr);
    g.ctx->CSSetShaderResources(0, 1, srv.GetAddressOf());   // hazard: still bound as a CS UAV
    ID3D11UnorderedAccessView* nullUav = nullptr;
    g.ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
    const UINT64 stored = g.infoQueue->GetNumStoredMessages();
    std::printf("[canary] deliberate hazard produced %llu stored debug-layer message(s)\n", static_cast<unsigned long long>(stored));
    CHECK(stored >= 1u);
    g.infoQueue->ClearStoredMessages();   // not counted in the suite totals
}

// =================================================================================================
// 1. 3-cascade 2x2 atlas parity: 2,048 instances, reference DrawIndexed vs <= 6 indirect draws
// =================================================================================================
TEST_CASE("Stage3a: 3-cascade 2x2 atlas depth parity, 2048 instances -> <= 6 indirect draws", "[stage3a][gpu][shadow]")
{
    Gpu g = MakeGpu();
    ShadowCascadeBatcher batcher;
    InitBatcherOrFail(g, batcher);

    std::vector<ShadowMeshData> meshes;
    meshes.push_back(MakeBoxMesh(1, false));   // 12 tris, 1 chunk
    meshes.push_back(MakeBoxMesh(5, false));   // 300 tris, 5 chunks (last chunk 44 tris: degenerate tail)
    meshes.push_back(MakeBoxMesh(2, true));    // 48 tris, double-sided mesh flag

    const std::array<double, 3> origin{ 120000.0, -80000.0, 2000.0 };   // large Skyrim-like world coordinates
    std::vector<ShadowInstanceData> instances;
    std::mt19937 rng(1234u);
    std::uniform_real_distribution<float> u01(0.0f, 1.0f);
    for (int j = 0; j < 32; ++j) {
        for (int i = 0; i < 64; ++i) {
            const int k = j * 64 + i;
            Xform x;
            x.tx = origin[0] + i * 90.0 + u01(rng) * 20.0;
            x.ty = origin[1] + j * 90.0 + u01(rng) * 20.0;
            x.tz = origin[2] + u01(rng) * 40.0;
            x.yaw = u01(rng) * 6.2831853f;
            x.sx = 20.0f + 40.0f * u01(rng);
            x.sy = 20.0f + 40.0f * u01(rng);
            x.sz = 30.0f + 370.0f * u01(rng);
            std::uint32_t mesh = (k % 3 == 0) ? 1u : 0u;
            std::uint32_t flags = kShadowFlagNone;
            if (k % 16 == 5) {
                mesh = 2u;                       // double-sided via mesh flag
            } else if (k % 16 == 11) {
                flags = kShadowFlagDoubleSided;  // double-sided via instance flag
            }
            instances.push_back(MakeInstance(mesh, meshes[mesh], x, flags));
        }
    }
    REQUIRE(instances.size() == 2048u);

    std::string err;
    REQUIRE(batcher.UploadScene(meshes, instances, &err));
    REQUIRE(batcher.HasScene());
    CHECK(batcher.InstanceCount() == 2048u);
    CHECK(batcher.MeshCount() == 3u);
    CHECK(batcher.BucketInstanceCount(2) == 0u);
    CHECK(batcher.BucketInstanceCount(1) == 256u);
    std::printf("[parity] buckets: opaque=%u (%u chunks) doubleSided=%u (%u chunks) alpha=%u, GPU bytes=%llu\n", batcher.BucketInstanceCount(0),
        batcher.BucketChunkCapacity(0), batcher.BucketInstanceCount(1), batcher.BucketChunkCapacity(1), batcher.BucketInstanceCount(2),
        static_cast<unsigned long long>(batcher.GpuBytes()));

    const std::array<double, 3> sceneCenter{ origin[0] + 2880.0, origin[1] + 1440.0, origin[2] };
    const std::array<double, 3> posAdjust{ origin[0] + 2100.0, origin[1] + 1300.0, origin[2] + 150.0 };   // "camera"
    const XMFLOAT3 lightDir{ 0.35f, 0.2f, -1.0f };
    const std::array<CascadeSetup, 3> cascades = {
        MakeCascade({ posAdjust[0], posAdjust[1], origin[2] }, lightDir, 1400.0f, 4000.0f, 1.0f, 8000.0f, posAdjust),
        MakeCascade({ posAdjust[0] + 300.0, posAdjust[1], origin[2] }, lightDir, 3600.0f, 4000.0f, 1.0f, 8000.0f, posAdjust),
        MakeCascade(sceneCenter, lightDir, 7200.0f, 4000.0f, 1.0f, 8000.0f, posAdjust),
    };

    ComPtr<ID3D11RasterizerState> liveRS = MakeLiveRS(g.device.Get(), 40, 1.5f, 0.01f, TRUE, FALSE);
    D3D11_RASTERIZER_DESC liveDesc{};
    liveRS->GetDesc(&liveDesc);
    ComPtr<ID3D11RasterizerState> refBack, refNone;
    D3D11_RASTERIZER_DESC rd = ClonedRasterizerDesc(liveDesc, D3D11_CULL_BACK);
    REQUIRE(SUCCEEDED(g.device->CreateRasterizerState(&rd, refBack.GetAddressOf())));
    rd = ClonedRasterizerDesc(liveDesc, D3D11_CULL_NONE);
    REQUIRE(SUCCEEDED(g.device->CreateRasterizerState(&rd, refNone.GetAddressOf())));

    Atlas refAtlas, batchAtlas;
    refAtlas.Create(g.device.Get());
    batchAtlas.Create(g.device.Get());

    // ---- reference: one DrawIndexed per instance per cascade ----
    ReferenceRenderer ref;
    ref.Init(g.device.Get(), meshes);
    GpuTimer timer;
    timer.Init(g.device.Get());
    refAtlas.Clear(g.ctx.Get());
    std::array<double, 3> refMs{};
    for (std::uint32_t c = 0; c < 3; ++c) {
        const ShadowCascadeDesc d = MakeDesc(cascades[c], c, c, refAtlas.dsv.Get(), liveRS.Get());
        timer.Begin(g.ctx.Get());
        REQUIRE(ref.RenderCascade(g.ctx.Get(), d, meshes, instances, refBack.Get(), refNone.Get()));
        refMs[c] = timer.EndMs(g.ctx.Get());
    }

    // ---- batcher: warm up, then measure ----
    std::array<ShadowCascadeStats, 3> stats{};
    std::array<double, 3> batchMsSum{};
    constexpr int kIterations = 32;
    for (int it = 0; it < kIterations + 4; ++it) {
        batchAtlas.Clear(g.ctx.Get());
        for (std::uint32_t c = 0; c < 3; ++c) {
            const ShadowCascadeDesc d = MakeDesc(cascades[c], c, c, batchAtlas.dsv.Get(), liveRS.Get());
            REQUIRE(batcher.RenderCascade(d, &stats[c]));
            REQUIRE(stats[c].valid);
            if (it >= 4) {
                batchMsSum[c] += stats[c].gpuMs;
            }
        }
    }

    std::uint32_t totalIndirectDraws = 0;
    for (std::uint32_t c = 0; c < 3; ++c) {
        const ShadowCascadeStats& s = stats[c];
        totalIndirectDraws += s.indirectDraws;
        std::printf("[parity] cascade %u: visible opaque=%u ds=%u alpha=%u | chunks opaque=%u ds=%u alpha=%u | draws=%u overflow=%u | "
                    "batched GPU %.4f ms (avg of %d) vs reference %llu-DrawIndexed GPU %.4f ms\n",
            c, s.visibleOpaqueInstances, s.visibleDoubleSidedInstances, s.visibleAlphaTestInstances, s.opaqueChunks, s.doubleSidedChunks,
            s.alphaTestChunks, s.indirectDraws, s.overflowFlags, batchMsSum[c] / kIterations, kIterations,
            static_cast<unsigned long long>(instances.size()), refMs[c]);
        CHECK(s.totalInstances == 2048u);
        CHECK(s.overflowFlags == 0u);
        CHECK(s.indirectDraws <= 2u);
        CHECK(s.visibleOpaqueInstances + s.visibleDoubleSidedInstances > 0u);
        CHECK(batcher.LatestCascadeGpuMs(c) > 0.0);
    }
    // Culling must actually reject instances in the narrow cascades.
    CHECK(stats[0].visibleOpaqueInstances + stats[0].visibleDoubleSidedInstances < 2048u);
    CHECK(stats[2].visibleOpaqueInstances + stats[2].visibleDoubleSidedInstances == 2048u);
    std::printf("[parity] draw-call collapse: %llu reference DrawIndexed -> %u DrawInstancedIndirect (3 cascades)\n",
        static_cast<unsigned long long>(ref.drawCalls), totalIndirectDraws);
    CHECK(ref.drawCalls == 3u * 2048u);
    CHECK(totalIndirectDraws <= 6u);

    // ---- depth parity ----
    const std::vector<float> a = refAtlas.Read(g.ctx.Get());
    const std::vector<float> b = batchAtlas.Read(g.ctx.Get());
    std::array<double, 4> maxDiff{};
    std::array<std::uint64_t, 4> coverageMismatch{};
    std::array<std::uint64_t, 4> covered{};
    for (UINT y = 0; y < kAtlasSize; ++y) {
        for (UINT x = 0; x < kAtlasSize; ++x) {
            const std::uint32_t q = QuadrantOf(x, y);
            const float ra = At(a, x, y);
            const float rb = At(b, x, y);
            maxDiff[q] = std::max(maxDiff[q], static_cast<double>(std::fabs(ra - rb)));
            if ((ra < 1.0f) != (rb < 1.0f)) {
                ++coverageMismatch[q];
            }
            if (rb < 1.0f) {
                ++covered[q];
            }
        }
    }
    for (std::uint32_t q = 0; q < 4; ++q) {
        std::printf("[parity] quadrant %u: covered=%llu px, max |ref - batched| = %.3g, coverage mismatches = %llu\n", q,
            static_cast<unsigned long long>(covered[q]), maxDiff[q], static_cast<unsigned long long>(coverageMismatch[q]));
        CHECK(maxDiff[q] < 1e-5);
        CHECK(coverageMismatch[q] == 0u);
    }
    for (std::uint32_t q = 0; q < 3; ++q) {
        CHECK(covered[q] > 50000u);
    }
    CHECK(covered[3] == 0u);

    batcher.Shutdown();
    RequireCleanDebugLayer(g, "parity");
}

// =================================================================================================
// 2. Zero quadrant bleed (ScissorEnable forced + scissor rect)
// =================================================================================================
TEST_CASE("Stage3a: huge casters never bleed outside their atlas quadrant", "[stage3a][gpu][shadow]")
{
    Gpu g = MakeGpu();
    ShadowCascadeBatcher batcher;
    InitBatcherOrFail(g, batcher);

    std::vector<ShadowMeshData> meshes{ MakeBoxMesh(3, false) };
    const std::array<double, 3> c{ 50000.0, 50000.0, 0.0 };
    Xform x;
    x.tx = c[0];
    x.ty = c[1];
    x.tz = c[2];
    x.sx = 200000.0f;   // far larger than any cascade footprint, crossing every quadrant edge
    x.sy = 200000.0f;
    x.sz = 100.0f;
    std::vector<ShadowInstanceData> instances{ MakeInstance(0, meshes[0], x) };
    std::string err;
    REQUIRE(batcher.UploadScene(meshes, instances, &err));

    // Live Skyrim-like state: depth clip OFF (pancaking) and the game's own ScissorEnable = FALSE -> must be forced on.
    ComPtr<ID3D11RasterizerState> liveRS = MakeLiveRS(g.device.Get(), 0, 0.0f, 0.0f, FALSE, FALSE);
    Atlas atlas;
    atlas.Create(g.device.Get());

    struct Variant
    {
        const char* name;
        bool oversizedViewport;
        bool emptyScissor;
    };
    const Variant variants[] = {
        { "exact viewport + explicit scissor", false, false },
        { "exact viewport + derived scissor", false, true },
        { "oversized viewport + quadrant scissor", true, false },
    };
    std::uint64_t totalLeaks = 0;
    for (const Variant& v : variants) {
        for (std::uint32_t q = 0; q < 3; ++q) {
            const CascadeSetup cs = MakeCascade(c, { 0.2f, -0.1f, -1.0f }, 3000.0f + 1000.0f * static_cast<float>(q), 5000.0f, 1.0f, 10000.0f,
                { c[0] + 10.0, c[1] - 20.0, c[2] + 5.0 });
            ShadowCascadeDesc d = MakeDesc(cs, q, q, atlas.dsv.Get(), liveRS.Get());
            if (v.oversizedViewport) {
                d.viewport.TopLeftX -= 256.0f;
                d.viewport.TopLeftY -= 256.0f;
                d.viewport.Width += 512.0f;
                d.viewport.Height += 512.0f;
            }
            if (v.emptyScissor) {
                d.scissorRect = {};
            }
            atlas.Clear(g.ctx.Get());
            ShadowCascadeStats st{};
            REQUIRE(batcher.RenderCascade(d, &st));
            REQUIRE(st.indirectDraws == 1u);
            const std::vector<float> depth = atlas.Read(g.ctx.Get());
            std::uint64_t leaks = 0;
            std::uint64_t inside = 0;
            for (UINT y = 0; y < kAtlasSize; ++y) {
                for (UINT xx = 0; xx < kAtlasSize; ++xx) {
                    const bool written = At(depth, xx, y) != 1.0f;
                    if (QuadrantOf(xx, y) == q) {
                        inside += written ? 1u : 0u;
                    } else if (written) {
                        ++leaks;
                    }
                }
            }
            std::printf("[bleed] %-38s quadrant %u: written inside=%llu / %u, leaked outside=%llu\n", v.name, q,
                static_cast<unsigned long long>(inside), kQuadSize * kQuadSize, static_cast<unsigned long long>(leaks));
            CHECK(inside == static_cast<std::uint64_t>(kQuadSize) * kQuadSize);   // caster fills its whole quadrant
            CHECK(leaks == 0u);
            totalLeaks += leaks;
        }
    }
    std::printf("[bleed] total leaked pixels: %llu\n", static_cast<unsigned long long>(totalLeaks));

    batcher.Shutdown();
    RequireCleanDebugLayer(g, "bleed");
}

// =================================================================================================
// 3. Pancake clamp (kShadowMapClamped)
// =================================================================================================
TEST_CASE("Stage3a: pancake clamp flattens casters behind the shadow near plane onto depth 0", "[stage3a][gpu][shadow]")
{
    Gpu g = MakeGpu();
    ShadowCascadeBatcher batcher;
    InitBatcherOrFail(g, batcher);

    // Light straight down. Eye at z = 1000 (eyeDistance 1000 above ground z = 0), near = 100 -> view z < 100 is
    // "behind" the near plane. Caster A floats between the eye and the light (view z in [-300, -100] < 0).
    // Caster B is a normal caster (view z ~ 900) used as a sanity control.
    std::vector<ShadowMeshData> meshes{ MakeBoxMesh(1, false) };
    const std::array<double, 3> ground{ 0.0, 0.0, 0.0 };
    Xform a;
    a.tx = -200.0;
    a.ty = 0.0;
    a.tz = 1100.0;
    a.sx = a.sy = 150.0f;
    a.sz = 200.0f;
    Xform b;
    b.tx = 250.0;
    b.ty = 0.0;
    b.tz = 0.0;
    b.sx = b.sy = 150.0f;
    b.sz = 100.0f;
    std::vector<ShadowInstanceData> instances{ MakeInstance(0, meshes[0], a), MakeInstance(0, meshes[0], b) };
    std::string err;
    REQUIRE(batcher.UploadScene(meshes, instances, &err));

    const CascadeSetup cs = MakeCascade(ground, { 0.0f, 0.0f, -1.0f }, 1024.0f, 1000.0f, 100.0f, 2100.0f, { 30.0, -40.0, 10.0 });
    Atlas atlas;
    atlas.Create(g.device.Get());

    auto renderAndSample = [&](bool clamped, float& depthA, float& depthB) {
        ShadowCascadeDesc d = MakeDesc(cs, 0, 0, atlas.dsv.Get(), nullptr, clamped);
        if (clamped) {
            d.clipPlanes[4] = { 0.0f, 0.0f, 0.0f, 1.0f };   // pancake: no near-plane culling
        } else {
            d.hasClipPlanes = false;                         // prove the HARDWARE depth clip removes it, not the CS
        }
        atlas.Clear(g.ctx.Get());
        ShadowCascadeStats st{};
        REQUIRE(batcher.RenderCascade(d, &st));
        CHECK(st.visibleOpaqueInstances == 2u);
        const std::vector<float> depth = atlas.Read(g.ctx.Get());
        int px, py;
        float ndcDepth;
        REQUIRE(ProjectToPixel(cs, 0, { a.tx, a.ty, a.tz + a.sz }, px, py, ndcDepth));
        CHECK(ndcDepth < 0.0f);
        depthA = At(depth, static_cast<UINT>(px), static_cast<UINT>(py));
        REQUIRE(ProjectToPixel(cs, 0, { b.tx, b.ty, b.tz + b.sz }, px, py, ndcDepth));
        depthB = At(depth, static_cast<UINT>(px), static_cast<UINT>(py));
        const float expectedB = ndcDepth;   // top face of the control caster
        CHECK(std::fabs(depthB - expectedB) < 1e-4f);
    };

    float clampedA = -1.0f, clampedB = -1.0f, unclampedA = -1.0f, unclampedB = -1.0f;
    renderAndSample(true, clampedA, clampedB);
    renderAndSample(false, unclampedA, unclampedB);
    std::printf("[pancake] caster behind near plane: clamped depth=%.6f, unclamped depth=%.6f | control caster: %.6f / %.6f\n", clampedA,
        unclampedA, clampedB, unclampedB);
    CHECK(clampedA == 0.0f);
    CHECK(unclampedA == 1.0f);
    CHECK(clampedB == unclampedB);

    batcher.Shutdown();
    RequireCleanDebugLayer(g, "pancake");
}

// =================================================================================================
// 4. Dynamic eviction via SetInstanceHidden (no scene re-upload)
// =================================================================================================
TEST_CASE("Stage3a: SetInstanceHidden evicts a caster on the very next RenderCascade without re-upload", "[stage3a][gpu][shadow]")
{
    Gpu g = MakeGpu();
    ShadowCascadeBatcher batcher;
    InitBatcherOrFail(g, batcher);

    std::vector<ShadowMeshData> meshes{ MakeBoxMesh(1, false) };
    std::vector<ShadowInstanceData> instances;
    const std::array<double, 2> xy[3] = { { -250.0, 0.0 }, { 250.0, 0.0 }, { 0.0, 300.0 } };
    for (int i = 0; i < 3; ++i) {
        Xform x;
        x.tx = 8000.0 + xy[i][0];
        x.ty = -6000.0 + xy[i][1];
        x.tz = 0.0;
        x.sx = x.sy = 120.0f;
        x.sz = 100.0f + 100.0f * static_cast<float>(i);
        instances.push_back(MakeInstance(0, meshes[0], x, i == 2 ? kShadowFlagHidden : kShadowFlagNone));   // #2 uploaded hidden
    }
    std::string err;
    REQUIRE(batcher.UploadScene(meshes, instances, &err));
    CHECK(batcher.IsInstanceHidden(2));
    CHECK_FALSE(batcher.SetInstanceHidden(3, true));
    const std::uint64_t bytesAfterUpload = batcher.GpuBytes();

    const CascadeSetup cs = MakeCascade({ 8000.0, -6000.0, 0.0 }, { 0.0f, 0.0f, -1.0f }, 1024.0f, 1000.0f, 10.0f, 2000.0f, { 8100.0, -5900.0, 50.0 });
    Atlas atlas;
    atlas.Create(g.device.Get());

    auto topDepth = [&](const std::vector<float>& depth, int i, float& expected) {
        int px, py;
        REQUIRE(ProjectToPixel(cs, 1, { instances[static_cast<std::size_t>(i)].worldRow0[3], instances[static_cast<std::size_t>(i)].worldRow1[3],
                                          instances[static_cast<std::size_t>(i)].worldRow2[2] + instances[static_cast<std::size_t>(i)].worldRow2[3] }, px, py, expected));
        return At(depth, static_cast<UINT>(px), static_cast<UINT>(py));
    };
    auto render = [&](ShadowCascadeStats& st) {
        atlas.Clear(g.ctx.Get());
        REQUIRE(batcher.RenderCascade(MakeDesc(cs, 1, 1, atlas.dsv.Get()), &st));
        return atlas.Read(g.ctx.Get());
    };

    ShadowCascadeStats st{};
    std::vector<float> d0 = render(st);
    float e0, e1, e2;
    const float before0 = topDepth(d0, 0, e0);
    const float before1 = topDepth(d0, 1, e1);
    const float before2 = topDepth(d0, 2, e2);
    CHECK(st.visibleOpaqueInstances == 2u);
    CHECK(std::fabs(before0 - e0) < 1e-4f);   // top face (outward winding + CULL_BACK keeps the near face)
    CHECK(std::fabs(before1 - e1) < 1e-4f);
    CHECK(before2 == 1.0f);                    // uploaded with kShadowFlagHidden

    REQUIRE(batcher.SetInstanceHidden(0, true));
    std::vector<float> d1 = render(st);
    const float after0 = topDepth(d1, 0, e0);
    const float after1 = topDepth(d1, 1, e1);
    CHECK(st.visibleOpaqueInstances == 1u);
    CHECK(after0 == 1.0f);
    CHECK(after1 == before1);

    REQUIRE(batcher.SetInstanceHidden(0, false));
    REQUIRE(batcher.SetInstanceHidden(2, false));
    std::vector<float> d2 = render(st);
    CHECK(st.visibleOpaqueInstances == 3u);
    CHECK(topDepth(d2, 0, e0) == before0);
    CHECK(std::fabs(topDepth(d2, 2, e2) - e2) < 1e-4f);
    CHECK(batcher.GpuBytes() == bytesAfterUpload);
    CHECK(batcher.InstanceCount() == 3u);
    std::printf("[evict] depth before=%.6f, hidden=%.6f, restored=%.6f (no re-upload, GPU bytes %llu unchanged)\n", before0, after0,
        topDepth(d2, 0, e0), static_cast<unsigned long long>(batcher.GpuBytes()));

    batcher.Shutdown();
    RequireCleanDebugLayer(g, "evict");
}

// =================================================================================================
// 5. Alpha-tested checkerboard shadow
// =================================================================================================
TEST_CASE("Stage3a: alpha-tested quad casts a checkerboard shadow", "[stage3a][gpu][shadow]")
{
    Gpu g = MakeGpu();
    ShadowCascadeBatcher batcher;
    InitBatcherOrFail(g, batcher);

    // 2-slice 8x8 Texture2DArray: slice 0 opaque white, slice 1 alpha checkerboard.
    constexpr UINT kTex = 8;
    std::vector<std::uint32_t> texels(kTex * kTex * 2u, 0xFFFFFFFFu);
    for (UINT y = 0; y < kTex; ++y) {
        for (UINT x = 0; x < kTex; ++x) {
            texels[kTex * kTex + y * kTex + x] = ((x + y) & 1u) ? 0x00FFFFFFu : 0xFFFFFFFFu;
        }
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = kTex;
    td.Height = kTex;
    td.MipLevels = 1;
    td.ArraySize = 2;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA init[2] = { { texels.data(), kTex * 4u, kTex * kTex * 4u }, { texels.data() + kTex * kTex, kTex * 4u, kTex * kTex * 4u } };
    ComPtr<ID3D11Texture2D> tex;
    REQUIRE(SUCCEEDED(g.device->CreateTexture2D(&td, init, tex.GetAddressOf())));
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = td.Format;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    sd.Texture2DArray.MipLevels = 1;
    sd.Texture2DArray.ArraySize = 2;
    ComPtr<ID3D11ShaderResourceView> srv;
    REQUIRE(SUCCEEDED(g.device->CreateShaderResourceView(tex.Get(), &sd, srv.GetAddressOf())));
    bool overflow = false;
    SECTION("Primary checkerboard") {}
    SECTION("Overflow checkerboard") { overflow = true; }
    batcher.SetDiffuseAtlas(overflow ? nullptr : srv.Get(), overflow ? srv.Get() : nullptr);

    ShadowMeshData quad = MakeQuadMesh();
    quad.isAlphaTest = true;
    quad.isDoubleSided = true;
    quad.diffuseAtlasSlice = overflow ? D3D11_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION + 1u : 1u;
    quad.alphaThreshold = 0.5f;
    std::vector<ShadowMeshData> meshes{ quad, MakeBoxMesh(1, false) };
    const double S = 1000.0;
    const std::array<double, 3> q0{ -30000.0, 42000.0, 500.0 };
    Xform xq;
    xq.tx = q0[0];
    xq.ty = q0[1];
    xq.tz = q0[2];
    xq.sx = xq.sy = static_cast<float>(S);
    Xform xb;   // opaque box far outside the quad's footprint -> second bucket draw
    xb.tx = q0[0] + 1100.0;
    xb.ty = q0[1] + 1100.0;
    xb.sx = xb.sy = xb.sz = 40.0f;
    std::vector<ShadowInstanceData> instances{ MakeInstance(0, meshes[0], xq), MakeInstance(1, meshes[1], xb) };
    std::string err;
    REQUIRE(batcher.UploadScene(meshes, instances, &err));
    CHECK(batcher.BucketInstanceCount(2) == 1u);
    CHECK(batcher.BucketInstanceCount(0) == 1u);

    const CascadeSetup cs = MakeCascade({ q0[0] + S * 0.5, q0[1] + S * 0.5, 0.0 }, { 0.0f, 0.0f, -1.0f }, 1024.0f, 2000.0f, 10.0f, 4000.0f,
        { q0[0], q0[1], 0.0 });
    Atlas atlas;
    atlas.Create(g.device.Get());
    atlas.Clear(g.ctx.Get());
    ShadowCascadeStats st{};
    REQUIRE(batcher.RenderCascade(MakeDesc(cs, 2, 2, atlas.dsv.Get()), &st));
    CHECK(st.indirectDraws == 2u);
    CHECK(st.visibleAlphaTestInstances == 1u);
    CHECK(st.alphaTestChunks == 1u);
    const std::vector<float> depth = atlas.Read(g.ctx.Get());

    // Every checker cell: sample an 21x21 pixel block around its centre (cells are ~125 px wide).
    std::uint64_t mismatches = 0;
    std::uint64_t opaqueCells = 0;
    for (UINT cy = 0; cy < kTex; ++cy) {
        for (UINT cx = 0; cx < kTex; ++cx) {
            const bool opaque = ((cx + cy) & 1u) == 0u;
            opaqueCells += opaque ? 1u : 0u;
            int px, py;
            float expectedDepth;
            REQUIRE(ProjectToPixel(cs, 2, { q0[0] + (cx + 0.5) / kTex * S, q0[1] + (cy + 0.5) / kTex * S, q0[2] }, px, py, expectedDepth));
            for (int dy = -10; dy <= 10; ++dy) {
                for (int dx = -10; dx <= 10; ++dx) {
                    const float dval = At(depth, static_cast<UINT>(px + dx), static_cast<UINT>(py + dy));
                    const bool ok = opaque ? std::fabs(dval - expectedDepth) < 1e-4f : dval == 1.0f;
                    mismatches += ok ? 0u : 1u;
                }
            }
        }
    }
    // Whole-quadrant coverage should be ~half of the quad's 1000x1000 px footprint.
    std::uint64_t covered = 0;
    for (UINT y = kQuadSize; y < kAtlasSize; ++y) {
        for (UINT x = 0; x < kQuadSize; ++x) {
            covered += At(depth, x, y) < 1.0f ? 1u : 0u;
        }
    }
    const double quadPx = (S / 1024.0 * kQuadSize) * (S / 1024.0 * kQuadSize);
    std::printf("[alpha] checker cells: %llu opaque / 64, sampled-pixel mismatches = %llu, coverage = %.1f%% of quad footprint\n",
        static_cast<unsigned long long>(opaqueCells), static_cast<unsigned long long>(mismatches), 100.0 * static_cast<double>(covered) / quadPx);
    CHECK(mismatches == 0u);
    CHECK(std::fabs(static_cast<double>(covered) / quadPx - 0.5) < 0.02);

    // Without an atlas the internal 1x1 white fallback is opaque everywhere -> the full quad casts.
    batcher.SetDiffuseAtlas(nullptr);
    atlas.Clear(g.ctx.Get());
    REQUIRE(batcher.RenderCascade(MakeDesc(cs, 2, 2, atlas.dsv.Get()), &st));
    const std::vector<float> full = atlas.Read(g.ctx.Get());
    std::uint64_t fullCovered = 0;
    for (UINT y = kQuadSize; y < kAtlasSize; ++y) {
        for (UINT x = 0; x < kQuadSize; ++x) {
            fullCovered += At(full, x, y) < 1.0f ? 1u : 0u;
        }
    }
    std::printf("[alpha] fallback white atlas coverage = %.1f%% of quad footprint\n", 100.0 * static_cast<double>(fullCovered) / quadPx);
    CHECK(std::fabs(static_cast<double>(fullCovered) / quadPx - 1.0) < 0.01);

    batcher.Shutdown();
    RequireCleanDebugLayer(g, "alpha");
}

// =================================================================================================
// 7. Exact suppressed-instance list: renders ONLY the explicitly supplied subset, bit-exact
// =================================================================================================
TEST_CASE("Stage3a: activeInstanceIndices renders only the suppressed subset bit-exact", "[stage3a][gpu][shadow][subset]")
{
    Gpu g = MakeGpu();
    ShadowCascadeBatcher batcher;
    InitBatcherOrFail(g, batcher);

    std::vector<ShadowMeshData> meshes{ MakeBoxMesh(1, false) };
    std::vector<ShadowInstanceData> instances;
    const std::array<double, 3> origin{ 10000.0, -5000.0, 200.0 };
    for (int i = 0; i < 16; ++i) {
        Xform xf;
        xf.tx = origin[0] + static_cast<double>((i % 4) * 180 - 270);
        xf.ty = origin[1] + static_cast<double>((i / 4) * 180 - 270);
        xf.tz = origin[2] + static_cast<double>(i * 8);
        xf.sx = xf.sy = xf.sz = 45.0f;
        instances.push_back(MakeInstance(0, meshes[0], xf));
    }
    std::string err;
    REQUIRE(batcher.UploadScene(meshes, instances, &err));

    const CascadeSetup cs = MakeCascade(origin, { 0.2f, -0.3f, -1.0f }, 600.0f, 1500.0f, 10.0f, 3000.0f, origin);
    const std::vector<std::uint32_t> subset{ 1u, 4u, 7u, 11u, 14u };

    Atlas batchedAtlas, refAtlas;
    batchedAtlas.Create(g.device.Get());
    refAtlas.Create(g.device.Get());
    batchedAtlas.Clear(g.ctx.Get());
    refAtlas.Clear(g.ctx.Get());

    // Batched path using explicit activeInstanceIndices.
    ShadowCascadeDesc desc = MakeDesc(cs, 0, 0, batchedAtlas.dsv.Get());
    desc.activeInstanceIndices = subset;
    desc.sourceFrame = 1234;
    desc.sourcePass = 17;
    ShadowCascadeStats st{};
    REQUIRE(batcher.RenderCascade(desc, &st));
    REQUIRE(st.valid);
    CHECK(st.sourceFrame == desc.sourceFrame);
    CHECK(st.sourcePass == 17);
    CHECK(st.activeCount == subset.size());
    CHECK(st.visibleOpaqueInstances == static_cast<std::uint32_t>(subset.size()));
    CHECK(st.overflowFlags == 0u);

    // Reference path: hide every instance NOT in subset and render via full scene path.
    for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(instances.size()); ++i) {
        const bool inSubset = std::find(subset.begin(), subset.end(), i) != subset.end();
        REQUIRE(batcher.SetInstanceHidden(i, !inSubset));
    }
    ShadowCascadeDesc refDesc = MakeDesc(cs, 0, 0, refAtlas.dsv.Get());
    refDesc.sourceFrame = desc.sourceFrame;
    refDesc.sourcePass = 18;
    ShadowCascadeStats refSt{};
    REQUIRE(batcher.RenderCascade(refDesc, &refSt));
    CHECK(refSt.activeCount == 0);
    CHECK(batcher.ReadbackLatestStats(0).sourcePass == 18);
    CHECK(refSt.visibleOpaqueInstances == static_cast<std::uint32_t>(subset.size()));

    const std::vector<float> a = batchedAtlas.Read(g.ctx.Get());
    const std::vector<float> b = refAtlas.Read(g.ctx.Get());
    REQUIRE(a.size() == b.size());
    std::uint64_t diffs = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        diffs += (a[i] != b[i]) ? 1u : 0u;
    }
    CHECK(diffs == 0u);

    REQUIRE(batcher.RenderCascade(desc));
    batcher.ClearScene();
    CHECK_FALSE(batcher.ReadbackLatestStats(0).valid);
    batcher.Shutdown();
    RequireCleanDebugLayer(g, "subset");
}

// =================================================================================================
// 8. Stage 3b: Perspective frustum spotlight (slot 4) + dual-paraboloid omni hemispheres (slots 8/9)
// =================================================================================================
TEST_CASE("Stage3b: frustum spotlight and dual-paraboloid omni shadows match reference", "[stage3b][gpu][shadow][local]")
{
    Gpu g = MakeGpu();
    ShadowCascadeBatcher batcher;
    InitBatcherOrFail(g, batcher);

    std::vector<ShadowMeshData> meshes{ MakeBoxMesh(2, false) };
    std::vector<ShadowInstanceData> instances;
    const std::array<double, 3> lightPos{ 4000.0, -2500.0, 300.0 };
    // Place boxes in BOTH front (+Z) and back (-Z) hemispheres around the point light.
    const std::array<std::array<double, 3>, 8> offsets{{
        { -140.0,  -90.0,  220.0 },
        {  130.0,   80.0,  260.0 },
        {    0.0, -160.0,  190.0 },
        {  180.0, -120.0,  310.0 },
        { -150.0,  110.0, -230.0 },
        {  120.0,  -80.0, -250.0 },
        {   40.0,  150.0, -190.0 },
        { -170.0, -130.0, -280.0 },
    }};
    for (std::size_t i = 0; i < offsets.size(); ++i) {
        Xform xf;
        xf.tx = lightPos[0] + offsets[i][0];
        xf.ty = lightPos[1] + offsets[i][1];
        xf.tz = lightPos[2] + offsets[i][2];
        xf.yaw = static_cast<float>(i) * 0.45f;
        xf.sx = xf.sy = xf.sz = 48.0f;
        instances.push_back(MakeInstance(0, meshes[0], xf));
    }
    std::string err;
    REQUIRE(batcher.UploadScene(meshes, instances, &err));

    // ---- Part A: Perspective frustum spotlight (slot 4, clampedPancake=false) ----
    const XMMATRIX spotView = XMMatrixLookAtLH(XMVectorSet(0.f, 0.f, 0.f, 1.f), XMVectorSet(0.f, 0.f, 1.f, 1.f),
        XMVectorSet(0.f, 1.f, 0.f, 0.f));
    const XMMATRIX spotProj = XMMatrixPerspectiveFovLH(XMConvertToRadians(95.0f), 1.0f, 15.0f, 900.0f);
    XMFLOAT4X4 spotVP{};
    XMStoreFloat4x4(&spotVP, XMMatrixMultiply(spotView, spotProj));

    Atlas batchAtlas, refAtlas;
    batchAtlas.Create(g.device.Get());
    refAtlas.Create(g.device.Get());
    batchAtlas.Clear(g.ctx.Get());
    refAtlas.Clear(g.ctx.Get());

    ShadowCascadeDesc spotDesc{};
    spotDesc.cascadeIndex = 4u;
    spotDesc.viewProjRel = spotVP;
    spotDesc.posAdjust = { static_cast<float>(lightPos[0]), static_cast<float>(lightPos[1]), static_cast<float>(lightPos[2]) };
    spotDesc.hasClipPlanes = false;
    spotDesc.clampedPancake = false;
    spotDesc.isParabolic = false;
    spotDesc.viewport = QuadrantViewport(0);
    spotDesc.scissorRect = QuadrantRect(0);
    spotDesc.shadowDSV = batchAtlas.dsv.Get();
    const std::vector<std::uint32_t> frontSubset{ 0u, 1u, 2u, 3u };
    spotDesc.activeInstanceIndices = frontSubset;

    ShadowCascadeStats spotStats{};
    REQUIRE(batcher.RenderCascade(spotDesc, &spotStats));
    CHECK(spotStats.valid);
    CHECK(spotStats.visibleOpaqueInstances == 4u);
    CHECK(spotStats.overflowFlags == 0u);

    ReferenceRenderer ref;
    ref.Init(g.device.Get(), meshes);
    ComPtr<ID3D11RasterizerState> refBack, refNone;
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_BACK;
    rd.DepthClipEnable = TRUE;
    rd.ScissorEnable = TRUE;
    REQUIRE(SUCCEEDED(g.device->CreateRasterizerState(&rd, refBack.GetAddressOf())));
    rd.CullMode = D3D11_CULL_NONE;
    REQUIRE(SUCCEEDED(g.device->CreateRasterizerState(&rd, refNone.GetAddressOf())));
    ShadowCascadeDesc refSpot = spotDesc;
    refSpot.shadowDSV = refAtlas.dsv.Get();
    std::vector<ShadowInstanceData> frontOnly(instances.begin(), instances.begin() + 4);
    REQUIRE(ref.RenderCascade(g.ctx.Get(), refSpot, meshes, frontOnly, refBack.Get(), refNone.Get()));

    {
        const auto a = batchAtlas.Read(g.ctx.Get());
        const auto b = refAtlas.Read(g.ctx.Get());
        std::uint64_t spotDiffs = 0, spotCovered = 0;
        for (UINT y = 0; y < kQuadSize; ++y) {
            for (UINT x = 0; x < kQuadSize; ++x) {
                const float va = At(a, x, y), vb = At(b, x, y);
                if (va < 1.0f)
                    ++spotCovered;
                if (std::fabs(va - vb) > 1e-5f)
                    ++spotDiffs;
            }
        }
        CHECK(spotCovered > 10000u);
        CHECK(spotDiffs == 0u);
    }

    // ---- Part B: Dual-paraboloid omni point light (front slot 8 + back slot 9) vs Skyrim Utility.hlsl PS-discard reference ----
    static constexpr const char* kRefParabolicHlsl = R"(
cbuffer RefPbCB : register(b0)
{
    row_major float4x4 VP;
    float3 PosAdjust;
    float  InvRadius;
    float  HemiSign;
    float3 Pad;
};
cbuffer RefInst : register(b1)
{
    float4 Row0;
    float4 Row1;
    float4 Row2;
};
struct VSOut
{
    float4 pos : SV_Position;
    float  hemi : TEXCOORD0;
};
VSOut VSPb(float3 p : POSITION)
{
    VSOut o;
    const float3 rel = float3(dot(p, Row0.xyz) + (Row0.w - PosAdjust.x),
                              dot(p, Row1.xyz) + (Row1.w - PosAdjust.y),
                              dot(p, Row2.xyz) + (Row2.w - PosAdjust.z));
    float4 positionCS = mul(float4(rel, 1.0f), VP);
    float3 positionCSPerspective = positionCS.xyz / positionCS.w;
    float3 shadowDirection = normalize(normalize(positionCSPerspective) + float3(0, 0, HemiSign));
    o.pos.xy = shadowDirection.xy / shadowDirection.z;
    o.pos.z = InvRadius * length(positionCSPerspective);
    o.pos.w = positionCS.w;
    o.hemi = (HemiSign * positionCS.z) * 0.5f + 0.5f;
    return o;
}
void PSPb(VSOut i)
{
    if (i.hemi < 0.0f)
        discard;
}
)";
    ComPtr<ID3DBlob> vsBlob, psBlob, errBlob;
    REQUIRE(SUCCEEDED(D3DCompile(kRefParabolicHlsl, std::strlen(kRefParabolicHlsl), "RefPb", nullptr, nullptr, "VSPb",
        "vs_5_0", D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsBlob, &errBlob)));
    REQUIRE(SUCCEEDED(D3DCompile(kRefParabolicHlsl, std::strlen(kRefParabolicHlsl), "RefPb", nullptr, nullptr, "PSPb",
        "ps_5_0", D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psBlob, &errBlob)));
    ComPtr<ID3D11VertexShader> refPbVs;
    ComPtr<ID3D11PixelShader> refPbPs;
    REQUIRE(SUCCEEDED(g.device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &refPbVs)));
    REQUIRE(SUCCEEDED(g.device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &refPbPs)));

    XMFLOAT4X4 lightView{};
    XMStoreFloat4x4(&lightView, XMMatrixIdentity()); // camera-relative == light-relative when posAdjust == lightPos
    const float invRadius = 1.0f / 800.0f;

    batchAtlas.Clear(g.ctx.Get());
    refAtlas.Clear(g.ctx.Get());

    const std::vector<std::uint32_t> allIndices{ 0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u };
    for (std::uint32_t h = 0; h < 2; ++h) {
        const float hemiSign = h == 0 ? 1.0f : -1.0f;
        const std::uint32_t quad = h + 1u;
        ShadowCascadeDesc pbDesc{};
        pbDesc.cascadeIndex = 8u + h;
        pbDesc.viewProjRel = lightView;
        pbDesc.posAdjust = spotDesc.posAdjust;
        pbDesc.hasClipPlanes = false;
        pbDesc.clampedPancake = false;
        pbDesc.isParabolic = true;
        pbDesc.parabolaParam = { invRadius, hemiSign };
        pbDesc.viewport = QuadrantViewport(quad);
        pbDesc.scissorRect = QuadrantRect(quad);
        pbDesc.shadowDSV = batchAtlas.dsv.Get();
        pbDesc.activeInstanceIndices = allIndices;
        ShadowCascadeStats pbStats{};
        REQUIRE(batcher.RenderCascade(pbDesc, &pbStats));
        CHECK(pbStats.valid);
        CHECK(pbStats.visibleOpaqueInstances == 8u);
        CHECK(pbStats.overflowFlags == 0u);

        // Render reference Utility.hlsl paraboloid pass.
        D3D11_MAPPED_SUBRESOURCE m{};
        REQUIRE(SUCCEEDED(g.ctx->Map(ref.cascadeCB.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)));
        std::uint8_t cb[96]{};
        std::memcpy(cb, &lightView, 64);
        std::memcpy(cb + 64, &pbDesc.posAdjust, 12);
        std::memcpy(cb + 76, &invRadius, 4);
        std::memcpy(cb + 80, &hemiSign, 4);
        std::memcpy(m.pData, cb, sizeof(cb));
        g.ctx->Unmap(ref.cascadeCB.Get(), 0);

        g.ctx->IASetInputLayout(ref.layout.Get());
        g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        g.ctx->VSSetShader(refPbVs.Get(), nullptr, 0);
        ID3D11Buffer* cbs[2] = { ref.cascadeCB.Get(), ref.instanceCB.Get() };
        g.ctx->VSSetConstantBuffers(0, 2, cbs);
        g.ctx->PSSetShader(refPbPs.Get(), nullptr, 0);
        g.ctx->RSSetViewports(1, &pbDesc.viewport);
        g.ctx->RSSetScissorRects(1, &pbDesc.scissorRect);
        g.ctx->RSSetState(refBack.Get());
        g.ctx->OMSetDepthStencilState(ref.dss.Get(), 0);
        g.ctx->OMSetRenderTargets(0, nullptr, refAtlas.dsv.Get());
        for (const ShadowInstanceData& inst : instances) {
            REQUIRE(SUCCEEDED(g.ctx->Map(ref.instanceCB.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)));
            float rows[12];
            std::memcpy(rows, inst.worldRow0.data(), 16);
            std::memcpy(rows + 4, inst.worldRow1.data(), 16);
            std::memcpy(rows + 8, inst.worldRow2.data(), 16);
            std::memcpy(m.pData, rows, sizeof(rows));
            g.ctx->Unmap(ref.instanceCB.Get(), 0);
            const UINT stride = sizeof(ShadowVertex), offset = 0;
            g.ctx->IASetVertexBuffers(0, 1, ref.vbs[0].GetAddressOf(), &stride, &offset);
            g.ctx->IASetIndexBuffer(ref.ibs[0].Get(), DXGI_FORMAT_R32_UINT, 0);
            g.ctx->DrawIndexed(ref.indexCounts[0], 0, 0);
        }
        g.ctx->OMSetRenderTargets(0, nullptr, nullptr);
    }

    const auto pbBatch = batchAtlas.Read(g.ctx.Get());
    const auto pbRef = refAtlas.Read(g.ctx.Get());
    for (std::uint32_t h = 0; h < 2; ++h) {
        const D3D11_RECT q = QuadrantRect(h + 1u);
        std::uint64_t covered = 0, diffs = 0;
        for (LONG y = q.top; y < q.bottom; ++y) {
            for (LONG x = q.left; x < q.right; ++x) {
                const float va = At(pbBatch, static_cast<UINT>(x), static_cast<UINT>(y));
                const float vb = At(pbRef, static_cast<UINT>(x), static_cast<UINT>(y));
                if (va < 1.0f)
                    ++covered;
                if (std::fabs(va - vb) > 1e-4f)
                    ++diffs;
            }
        }
        CHECK(covered > 10000u);
        CHECK(diffs == 0u);
    }

    batcher.Shutdown();
    RequireCleanDebugLayer(g, "stage3b-local");
}

// Opt-in because timing on a debug device, or while running the normal test suite, is misleading.
TEST_CASE("CPU submit time for a fixed caster subset, indexed vs indirect", "[.][cpu-submit]")
{
    using Clock = std::chrono::steady_clock;
    constexpr unsigned warmup = 8, samples = 64;
    Gpu g = MakeGpu(false);
    auto* ctx = g.ctx.Get();
    auto* dev = g.device.Get();
    ShadowCascadeBatcher batcher;
    InitBatcherOrFail(g, batcher);
    const std::vector<ShadowMeshData> meshes{ MakeBoxMesh(1, false), MakeBoxMesh(2, true) };
    ReferenceRenderer ref;
    ref.Init(dev, meshes);

    // A fixed registry with a varying active subset, in one 1024x1024 cascade. All boxes are in view
    // and non-overlapping so extra or missing casters cannot hide behind another object's shadow.
    constexpr std::uint32_t side = 48, registered = side * side;
    std::vector<ShadowInstanceData> registry;
    for (std::uint32_t i = 0; i < registered; ++i) {
        Xform x;
        x.tx = (i % side) * 20.0 - 470.0;
        x.ty = (i / side) * 20.0 - 470.0;
        x.tz = i % 23u;
        x.sx = x.sy = x.sz = 12.0f;
        const auto mesh = i % 8u == 0 ? 1u : 0u;
        registry.push_back(MakeInstance(mesh, meshes[mesh], x));
    }
    std::string err;
    REQUIRE(batcher.UploadScene(meshes, registry, &err));
    Atlas atlas;
    atlas.Create(dev);
    const auto cs = MakeCascade({}, { 0.0f, 0.0f, -1.0f }, 1024.0f, 1024.0f, 1.0f, 2048.0f, {});
    const auto live = MakeLiveRS(dev, 0, 0.0f, 0.0f, TRUE, FALSE);
    D3D11_RASTERIZER_DESC rd{};
    live->GetDesc(&rd);
    const auto back = ClonedRasterizerDesc(rd, D3D11_CULL_BACK);
    const auto none = ClonedRasterizerDesc(rd, D3D11_CULL_NONE);
    ComPtr<ID3D11RasterizerState> refBack, refNone;
    REQUIRE(SUCCEEDED(dev->CreateRasterizerState(&back, refBack.GetAddressOf())));
    REQUIRE(SUCCEEDED(dev->CreateRasterizerState(&none, refNone.GetAddressOf())));
    const auto desc = MakeDesc(cs, 0, 0, atlas.dsv.Get(), live.Get());

    // Drain the previous sample and this clear before starting the CPU clock. A timeout or device
    // failure invalidates the run. Neither the drain nor depth readback contributes to submit_us.
    D3D11_QUERY_DESC eventDesc{ D3D11_QUERY_EVENT, 0 };
    ComPtr<ID3D11Query> done;
    REQUIRE(SUCCEEDED(dev->CreateQuery(&eventDesc, done.GetAddressOf())));
    auto prepare = [&] {
        ctx->ClearState();
        atlas.Clear(ctx);
        ctx->End(done.Get());
        ctx->Flush();
        const auto deadline = Clock::now() + std::chrono::seconds(10);
        HRESULT hr;
        while ((hr = ctx->GetData(done.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH)) == S_FALSE && Clock::now() < deadline) {
            std::this_thread::yield();
        }
        REQUIRE(hr == S_OK);
    };

    for (const auto count : { 16u, 128u, 512u, 1024u, 2048u }) {
        CAPTURE(count);
        std::vector<ShadowInstanceData> direct;
        std::vector<std::uint32_t> raw;
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto index = (i * 137u) % registered; // coprime stride for repeatable, non-sorted submission
            raw.push_back(index);
            direct.push_back(registry[index]);
        }
        auto active = raw;
        auto batchDesc = desc;
        auto indexed = [&] { return ref.RenderCascade(ctx, desc, meshes, direct, refBack.Get(), refNone.Get()); };
        auto indirect = [&](ShadowCascadeStats* stats) {
            // Include the exact-list sort and deduplication performed by the live Finish hook.
            std::sort(active.begin(), active.end());
            active.erase(std::unique(active.begin(), active.end()), active.end());
            batchDesc.activeInstanceIndices = active;
            return batcher.RenderCascade(batchDesc, stats);
        };

        // Blocking counters and full depth readbacks are confined to the untimed correctness check.
        prepare();
        ref.drawCalls = 0;
        REQUIRE(indexed());
        REQUIRE(ref.drawCalls == count);
        const auto a = atlas.Read(ctx);
        prepare();
        ShadowCascadeStats stats;
        REQUIRE(indirect(&stats));
        REQUIRE(stats.valid);
        REQUIRE(stats.overflowFlags == 0u);
        REQUIRE(stats.indirectDraws == 2u);
        REQUIRE(stats.visibleOpaqueInstances + stats.visibleDoubleSidedInstances == count);
        const auto b = atlas.Read(ctx);
        REQUIRE(std::count_if(a.begin(), a.end(), [](float z) { return z < 1.0f; }) == 144u * count);
        REQUIRE(std::equal(a.begin(), a.end(), b.begin(), [](float x, float y) {
            return (x < 1.0f) == (y < 1.0f) && std::fabs(x - y) < 1e-5f;
        }));

        auto measure = [&](bool batch) {
            prepare();
            active = raw;
            const auto start = Clock::now();
            const bool ok = batch ? indirect(nullptr) : indexed();
            const auto end = Clock::now();
            REQUIRE(ok);
            return std::chrono::duration<double, std::micro>(end - start).count();
        };
        std::array<double, samples> refUs{}, batchUs{}, savedUs{};
        for (unsigned i = 0; i < warmup + samples; ++i) {
            const bool batchFirst = (i & 1u) != 0;
            const auto first = measure(batchFirst);
            const auto second = measure(!batchFirst);
            if (i >= warmup) {
                const auto j = i - warmup;
                refUs[j] = batchFirst ? second : first;
                batchUs[j] = batchFirst ? first : second;
                savedUs[j] = refUs[j] - batchUs[j];
            }
        }
        std::sort(refUs.begin(), refUs.end());
        std::sort(batchUs.begin(), batchUs.end());
        std::sort(savedUs.begin(), savedUs.end());
        constexpr auto p95 = (samples * 95 + 99) / 100 - 1;
        auto median = [](const auto& v) { return 0.5 * (v[v.size() / 2 - 1] + v[v.size() / 2]); };
        std::printf("[cpu-submit] registered=%u active=%u pairs=%u indexed_draws=%u indirect_draws=%u "
                    "indexed_p50_us=%.3f indexed_p95_us=%.3f indirect_p50_us=%.3f indirect_p95_us=%.3f paired_saved_p50_us=%.3f\n",
            registered, count, samples, count, stats.indirectDraws, median(refUs), refUs[p95], median(batchUs), batchUs[p95], median(savedUs));
    }
    prepare(); // complete the final sample before releasing the device
}
