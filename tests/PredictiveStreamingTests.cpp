#include "viewer/D3D11NaniteRenderer.h"
#include "viewer/StandaloneD3D11.h"
#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <array>

using namespace snan;
using namespace snan::viewer;
using namespace DirectX;

TEST_CASE("Predictive streaming refines the first visible frame of a camera turn",
          "[gpu][external][streaming][predictive]")
{
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    UINT flags = D3D11_CREATE_DEVICE_DEBUG;
    if (FAILED(CreateStandaloneDevice(flags, &dev, &ctx))) SKIP("No D3D11 adapter");
    constexpr UINT size = 128;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = size;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> color;
    ComPtr<ID3D11RenderTargetView> rtv;
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&desc, nullptr, &color)));
    REQUIRE(SUCCEEDED(dev->CreateRenderTargetView(color.Get(), nullptr, &rtv)));

    D3D11NaniteRenderer r;
    RendererConfig cfg;
    cfg.width = cfg.height = size;
    cfg.chunkCapacity = cfg.candidateCapacity = cfg.survivorCapacity = cfg.visibleTriangleCapacity = 256;
    cfg.geometryPoolMB = cfg.streamBudgetMBPerFrame = 1;
    std::string err;
    REQUIRE(r.InitializeExternal(dev.Get(), ctx.Get(), cfg, StandaloneShaders(SNAN_SHADER_DIR), &err));

    // One pinned triangle refines to a quad. Each placement has independent residency.
    SnanAsset asset;
    asset.materials.emplace_back().flags = kMaterialFlagDoubleSided;
    for (UINT i = 0; i < 2; ++i) {
        auto& g = asset.groups.emplace_back();
        g.depth = g.clusterOffset = i;
        g.clusterCount = 1;
        g.error = i ? 1.e20f : 96.f;
        auto& c = asset.clusters.emplace_back();
        c.parentGroup = i;
        c.refinedGroup = i ? 0 : -1;
        c.radius = g.radius = 48;
        c.aabbMin[0] = c.aabbMin[2] = -32;
        c.aabbMax[0] = c.aabbMax[2] = 32;
        c.vertexOffset = i * 4;
        c.triangleOffset = i * 2;
        c.packedCounts = i ? PackClusterCounts(3, 1) : PackClusterCounts(4, 2);
        c.packedMeta = PackClusterMeta(0, static_cast<std::uint8_t>(i), kClusterFlagDoubleSided);
        c.packedCone = 0x7f000000u;
        for (UINT j = 0; j < UnpackClusterVertexCount(c.packedCounts); ++j) {
            auto& v = asset.vertices.emplace_back();
            v.pos[0] = j & 1u ? 32.f : -32.f;
            v.pos[2] = j & 2u ? 32.f : -32.f;
            v.colorRgba8 = 0xffffffffu;
        }
    }
    asset.packedTriangles = {0x020100u, 0x020301u, 0x020100u};
    auto place = [&](float x, float z, UINT cell, UINT condition = 0) {
        XMFLOAT4X4 world;
        XMStoreFloat4x4(&world, XMMatrixTranslation(x, 1000, z));
        r.AddInstance(r.AddAsset(asset), world, cell, {}, condition);
    };
    // The right plane is x = y. The first sphere misses it by 48 units, the
    // second by 235. Only the first is inside the stationary 5% margin.
    place(1136, 0, 1);
    place(1400, 0, 1);
    place(1136, 160, 2);     // hidden cell
    place(1136, -160, 1, 1); // hidden condition
    // Hidden at first. The pressure case exposes these three behind the camera turn.
    place(-900, 0, 2);
    place(-700, 0, 2);
    place(-500, 0, 2);
    asset.groups[0].error = 1;
    place(-1136, 0, 1);      // inside the left margin but below the error threshold

    ExternalRenderParams p;
    p.mainRTV = rtv.Get();
    p.rtWidth = p.rtHeight = size;
    p.viewport = {0, 0, float(size), float(size), 0, 1};
    p.enableHiZ = p.enableBackfaceCone = false;
    p.errorThresholdPx = 2;
    const auto projection = XMMatrixPerspectiveFovRH(XM_PIDIV2, 1, p.zNear, p.zFar);
    p.projY = XMVectorGetY(projection.r[1]);
    auto draw = [&](float turn) {
        CAPTURE(turn);
        const auto view = XMMatrixLookToRH(XMVectorZero(), XMVectorSet(turn, 1, 0, 0), XMVectorSet(0, 0, 1, 0));
        XMStoreFloat4x4(&p.view, view);
        XMStoreFloat4x4(&p.viewProj, view * projection);
        p.viewProjUnjittered = p.viewProj;
        ++p.mainFrameNumber;
        p.mainFrameSeconds = double(p.mainFrameNumber) / 60;
        REQUIRE(r.RenderIntoExternalTargets(p));
        const auto frame = r.ReadbackLastFrameStats();
        REQUIRE(frame.valid);
        REQUIRE(frame.OverflowFlags() == 0);
        r.FlushStreamingSync();
        CHECK(r.ValidateStreamingInvariants().empty());
        p.prevViewProj = p.prevViewProjUnjittered = p.viewProj;
        return frame.VisibleTriangles();
    };

    for (bool predict : {false, true}) {
        CAPTURE(predict);
        REQUIRE(r.CommitScene(&err, std::array{0u}));
        r.SetCellVisible(2, false);
        p.predictiveStreaming = predict;
        p.prevViewProj = p.prevViewProjUnjittered = {};
        const auto& s = r.StreamingStats();
        REQUIRE(s.pinnedRootGroups == 8);
        CHECK(draw(0) == 0);
        CHECK(draw(0) == 0);
        CHECK(s.totalPrefetched == (predict ? 1u : 0u));
        CHECK(draw(.02f) == 0); // still outside both spheres, now approaching the second
        CHECK(s.totalPrefetched == (predict ? 2u : 0u));
        CHECK(s.poolSlotsUsed == (predict ? 2u : 0u));
        CHECK(s.totalPrefetchHits == 0);
        CHECK(draw(.35f) == (predict ? 4u : 2u));
        CHECK(s.totalPrefetchHits == (predict ? 2u : 0u));
        CHECK(draw(.35f) == 4);
        CHECK(s.totalPrefetchHits == (predict ? 2u : 0u));
        CHECK(s.poolSlotsUsed == 2);
        CHECK(s.prefetchDiscards == 0);
        CHECK(s.totalEvicted == 0);
    }

    // A wrong turn must yield space to a real request. A one-byte setting
    // selects the minimum four slots on this one-cluster-per-group fixture.
    r.SetGeometryStreaming(1, 1u << 20u);
    REQUIRE(r.CommitScene(&err, std::array{0u}));
    const auto& s = r.StreamingStats();
    REQUIRE(s.poolSlotsTotal == 4);
    r.SetCellVisible(2, false);
    p.predictiveStreaming = true;
    CHECK(draw(0) == 0);
    CHECK(draw(.02f) == 0);
    REQUIRE(s.totalPrefetched == 2);
    r.SetCellVisible(2, true);
    draw(-.9f);
    draw(-.9f);
    CHECK(s.prefetchDiscards == 1);
    CHECK(s.totalPrefetchHits == 0);
    CHECK(s.poolSlotsUsed == 4);
    CHECK_FALSE(s.poolBlockedThisFrame);
    CHECK(s.pendingRequests == 0);
    CHECK(s.totalEvicted == 1);
}
