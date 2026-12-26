#include "viewer/D3D11NaniteRenderer.h"
#include "viewer/StandaloneD3D11.h"
#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>

using namespace snan::viewer;
using namespace snan;
using namespace DirectX;

TEST_CASE("The coarse shadow mask releases the incoming row one completed cell at a time", "[cpu][distant-sun]")
{
    NativeSunView view;
    view.loadedOrigin[0] = 0;
    view.loadedOrigin[1] = -7;
    for (int x = 2; x <= 6; ++x) view.MarkAttachedCell(x, -5, false);
    CHECK(view.loadedCells[0] == 0u);
    view.MarkAttachedCell(2, -5, true);
    view.MarkAttachedCell(4, -5, false);
    view.MarkAttachedCell(7, -4, true);
    view.MarkAttachedCell(0, -3, true);
    view.MarkAttachedCell(7, 0, true);
    for (const int x : {-1, 8}) view.MarkAttachedCell(x, -5, true);
    for (const int y : {-8, 1}) view.MarkAttachedCell(2, y, true);
    CHECK(view.loadedCells[0] == ((1u << 18) | (1u << 31)));
    CHECK(view.loadedCells[1] == (1u | (1u << 31)));
}

TEST_CASE("Distant sun holds a stable orthographic light view and rejects invalid lighting", "[stage1][cpu][distant-sun]")
{
    DistantSun::Projection a{}, b{};
    REQUIRE(DistantSun::Project(a, {0, 0, 0}, {0, 0, 1}, nullptr));
    CHECK(a.x.x > 0);
    CHECK(a.y.y > 0);
    CHECK(a.z.z < 0);
    CHECK(a.z.w == 0.5f);
    REQUIRE(DistantSun::Project(b, {11, 22, -3}, {0.0002f, 0, 1}, &a));
    CHECK(std::memcmp(&a, &b, sizeof(a)) == 0);
    REQUIRE(DistantSun::Project(b, {4000, 0, 0}, {0, 0, 1}, &a));
    CHECK(a.x.w != b.x.w);
    const float pixels = (b.x.w - a.x.w) * DistantSun::resolution * 0.5f;
    CHECK(std::abs(pixels - std::round(pixels)) < 0.001f);
    REQUIRE(DistantSun::Project(b, {0, 0, 0}, {-1, 0, 1}, &a));
    CHECK(std::abs(b.x.x - b.x.z) < 1e-9f);
    CHECK(b.z.x > 0);
    CHECK_FALSE(DistantSun::Project(b, {}, {1, 0, 0}, &a));
    CHECK_FALSE(DistantSun::Project(b, {}, {0, 0, -1}, &a));
    CHECK_FALSE(DistantSun::Project(b, {}, {0, 0, std::numeric_limits<float>::quiet_NaN()}, &a));
}

TEST_CASE("Distant sun keeps its texel grid through recentering and small light changes", "[stage1][cpu][distant-sun]")
{
    constexpr float step = 64.0f * DistantSun::texel;
    XMFLOAT3 eye{96 * step, -128 * step, 8192};
    DistantSun::Projection start{}, moved{}, next{};
    REQUIRE(DistantSun::Project(start, eye, {0, 0, 1}, nullptr));
    eye.x += 1.25f * step;
    eye.y -= 0.75f * step; // Outside the nearest snap, still inside the guard.
    eye.z += 12288;
    REQUIRE(DistantSun::Project(moved, eye, {0.0012f, 0, 1}, &start));
    auto expected = start;
    expected.x.w -= step / DistantSun::halfWidth;
    expected.z.w += 12288.0f / (2 * DistantSun::halfDepth);
    CHECK(std::memcmp(&moved, &expected, sizeof(moved)) == 0);
    REQUIRE(DistantSun::Project(next, eye, {0.0012f, 0, 1}, &moved));
    CHECK(std::memcmp(&next, &moved, sizeof(next)) == 0);
    // The two small turns add up against the original light direction.
    REQUIRE(DistantSun::Project(next, eye, {0.0024f, 0, 1}, &moved));
    CHECK(next.z.x != start.z.x);
}

TEST_CASE("Copies far off the original stay loaded for the sun map, and their parents with them", "[stage1][cpu][distant-sun]")
{
    // A chain, finest first: each group was made from the one before it.
    SnanAsset asset;
    for (const float error : {10.0f, 90.0f, 101.0f, 700.0f, std::numeric_limits<float>::max()}) {
        auto& c = asset.clusters.emplace_back();
        c.parentGroup = static_cast<std::uint32_t>(asset.groups.size());
        c.refinedGroup = static_cast<std::int32_t>(asset.groups.size()) - 1;
        auto& g = asset.groups.emplace_back();
        g.error = error;
        g.clusterOffset = c.parentGroup;
        g.clusterCount = 1;
    }
    CHECK(DistantSun::KeptGroups(asset) == std::vector<std::uint8_t>{0, 0, 1, 1, 1});
}

TEST_CASE("Distant sun casts an off-camera cutout, respects ownership and caches its light view", "[stage1][gpu][distant-sun]")
{
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    UINT flags = D3D11_CREATE_DEVICE_DEBUG;
    if (FAILED(CreateStandaloneDevice(flags, &dev, &ctx))) SKIP("No D3D11 adapter");
    constexpr UINT side = 128;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = d.Height = side;
    d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    d.SampleDesc.Count = d.ArraySize = d.MipLevels = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> color, staging;
    ComPtr<ID3D11RenderTargetView> rtv;
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &color)));
    REQUIRE(SUCCEEDED(dev->CreateRenderTargetView(color.Get(), nullptr, &rtv)));
    d.BindFlags = 0;
    d.Usage = D3D11_USAGE_STAGING;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &staging)));
    ComPtr<ID3D11Texture2D> depth;
    ComPtr<ID3D11DepthStencilView> dsv;
    d.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    d.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.CPUAccessFlags = 0;
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &depth)));
    REQUIRE(SUCCEEDED(dev->CreateDepthStencilView(depth.Get(), nullptr, &dsv)));

    D3D11NaniteRenderer renderer;
    RendererConfig cfg;
    cfg.width = cfg.height = side;
    cfg.chunkCapacity = cfg.survivorCapacity = cfg.visibleTriangleCapacity = 4096;
    cfg.candidateCapacity = 32;
    cfg.geometryPoolMB = 1;
    std::string err;
    const bool initialized = renderer.InitializeExternal(dev.Get(), ctx.Get(), cfg, StandaloneShaders(SNAN_SHADER_DIR), &err);
    INFO(err);
    REQUIRE(initialized);
    // A horizontal receiver fills the view. A raised cutout, entirely to the
    // right of the camera frustum, projects onto the receiver along -X/-Z.
    auto board = [&](float h, bool cutout, bool finer = false) {
        SnanAsset asset;
        auto& m = asset.materials.emplace_back();
        m.flags = kMaterialFlagDoubleSided | (cutout ? kMaterialFlagAlphaTest : 0u);
        auto& g = asset.groups.emplace_back();
        g.error = std::numeric_limits<float>::max();
        g.clusterCount = 1;
        auto& c = asset.clusters.emplace_back();
        g.radius = c.radius = h * 1.5f;
        c.refinedGroup = -1;
        c.packedCone = 0x7f000000u;
        c.packedCounts = PackClusterCounts(4, 2);
        c.packedMeta = PackClusterMeta(0, 0, static_cast<std::uint8_t>(m.flags));
        c.aabbMin[0] = c.aabbMin[1] = -h;
        c.aabbMax[0] = c.aabbMax[1] = h;
        for (const auto p : {XMFLOAT2{-h, -h}, XMFLOAT2{h, -h}, XMFLOAT2{h, h}, XMFLOAT2{-h, h}}) {
            auto& v = asset.vertices.emplace_back();
            v.pos[0] = p.x;
            v.pos[1] = p.y;
            v.colorRgba8 = cutout && p.y < 0 ? 0x00ffffffu : 0xffffffffu;
        }
        asset.packedTriangles = {0x020100u, 0x030200u};
        if (finer) { // two pieces this one was made from, too far off to do without them
            auto detail = asset.groups[0];
            detail.error = 300;
            detail.clusterOffset = 1;
            detail.clusterCount = 2;
            asset.groups.push_back(detail);
            asset.clusters.insert(asset.clusters.end(), 2, asset.clusters[0]);
            asset.clusters[0].refinedGroup = 1;
            asset.clusters[1].parentGroup = asset.clusters[2].parentGroup = 1;
        }
        return renderer.AddAsset(std::move(asset));
    };
    XMFLOAT4X4 transform{};
    XMStoreFloat4x4(&transform, XMMatrixIdentity());
    renderer.AddInstance(board(512, false), transform, kInvalidCell);
    XMStoreFloat4x4(&transform, XMMatrixTranslation(800, 0, 800));
    const auto leaves = board(256, true);
    const auto blocker = renderer.AddInstance(leaves, transform, 7, {}, 1);
    for (UINT i = 0; i < 64; ++i)
        renderer.AddInstance(leaves, transform, 8);
    XMStoreFloat4x4(&transform, XMMatrixTranslation(-8000, 0, 0)); // shades nothing in view
    const auto cliff = board(256, false, true);
    for (UINT i = 0; i < 40; ++i)
        renderer.AddInstance(cliff, transform, i < 3 ? 5 : 6);
    const std::array<UINT, 1> enabled{1u}, disabled{0u};
    REQUIRE(renderer.CommitScene(&err, enabled));
    renderer.SetCellVisible(8, false);
    renderer.SetCellVisible(5, false);
    renderer.SetCellVisible(6, false);

    ExternalRenderParams p;
    p.viewport = {0, 0, float(side), float(side), 0, 1};
    p.rtWidth = p.rtHeight = side;
    p.mainRTV = rtv.Get();
    p.skyrimDSV = dsv.Get();
    p.cameraWorldPos = {0, 0, 2048};
    p.zFar = 8192;
    p.projY = 8;
    const auto view = XMMatrixLookToRH(XMLoadFloat3(&p.cameraWorldPos),
                                       XMVectorSet(0, 0, -1, 0), XMVectorSet(0, 1, 0, 0));
    XMStoreFloat4x4(&p.viewProj, view * XMMatrixPerspectiveFovRH(2 * std::atan(1.0f / p.projY), 1, p.zNear, p.zFar));
    p.viewProjUnjittered = p.prevViewProj = p.prevViewProjUnjittered = p.viewProj;
    p.enableHiZ = false;
    p.enableBackfaceCone = false;
    p.sunDir = {1, 0, 1};
    p.sunColor = {1, 0, 0};
    p.skyAmbient = p.groundAmbient = {0, 0.25f, 0};
    std::array<float, 2> edgeRed{};
    auto draw = [&]() {
        const float black[4]{};
        ctx->ClearRenderTargetView(rtv.Get(), black);
        ctx->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
        REQUIRE(renderer.RenderIntoExternalTargets(p));
        ctx->CopyResource(staging.Get(), color.Get());
        D3D11_MAPPED_SUBRESOURCE read{};
        REQUIRE(SUCCEEDED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &read)));
        auto sample = [&](UINT y) {
            return reinterpret_cast<const XMFLOAT4*>(static_cast<const char*>(read.pData) + y * read.RowPitch)[side/2];
        };
        const std::array result{sample(32), sample(96)};
        const auto* row = reinterpret_cast<const XMFLOAT4*>(static_cast<const char*>(read.pData) + 32 * read.RowPitch);
        edgeRed = {row[6].x, row[14].x};
        ctx->Unmap(staging.Get(), 0);
        CHECK(result[0].y == 0.25f);
        CHECK(result[1].y == 0.25f);
        CHECK(result[1].x > 0.65f);
        return result[0].x;
    };
    const float baseline = draw();
    REQUIRE(baseline > 0.65f);
    CHECK_FALSE(renderer.DistantSunReady());
    CHECK(renderer.ReadbackDistantSunChunks() == 0);
    p.distantSunShadows = true;
    REQUIRE(draw() < 0.02f);
    REQUIRE(renderer.DistantSunReady());
    CHECK(renderer.ReadbackDistantSunChunks() == 2);
    CHECK(renderer.DistantSunRefreshes() == 1);
    CHECK(draw() < 0.02f);
    CHECK(renderer.DistantSunRefreshes() == 1);
    renderer.SetCellVisible(7, false);
    CHECK(draw() == baseline);
    CHECK(renderer.ReadbackDistantSunChunks() == 1);
    CHECK(renderer.DistantSunRefreshes() == 2);
    renderer.SetCellVisible(7, true);
    REQUIRE(renderer.SetConditionVisibilityMask(disabled));
    CHECK(draw() == baseline);
    REQUIRE(renderer.SetConditionVisibilityMask(enabled));
    renderer.SetHiddenInstances(std::array{blocker});
    CHECK(draw() == baseline);
    renderer.SetHiddenInstances({});
    CHECK(draw() < 0.02f);
    // Saturating the caster queue must never shadow a random subset.
    renderer.SetCellVisible(8, true);
    CHECK(draw() == baseline);
    CHECK(renderer.ReadbackDistantSunChunks() == UINT32_MAX);
    renderer.SetCellVisible(8, false);
    CHECK(draw() < 0.02f);
    // Finer copies while there is room for them, the coarsest ones when there is not.
    renderer.SetCellVisible(5, true);
    CHECK(draw() < 0.02f);
    CHECK(renderer.ReadbackDistantSunChunks() == 2 + 3 * 2);
    renderer.SetCellVisible(6, true);
    CHECK(draw() < 0.02f);
    CHECK(renderer.ReadbackDistantSunChunks() == 2 + 40);
    renderer.SetCellVisible(5, false);
    renderer.SetCellVisible(6, false);
    CHECK(draw() < 0.02f);
    // A mask upload must redraw the caster set immediately, without resetting
    // the angular threshold. Each turn alone is below it, both together exceed it.
    const auto before = renderer.DistantSunRefreshes();
    p.sunDir.y = 0.0018f;
    renderer.SetCellVisible(7, false);
    CHECK(draw() > 0.65f);
    CHECK(renderer.ReadbackDistantSunChunks() == 1);
    CHECK(renderer.DistantSunRefreshes() == before + 1);
    renderer.SetCellVisible(7, true);
    CHECK(draw() < 0.02f);
    CHECK(renderer.DistantSunRefreshes() == before + 2);
    p.sunDir.y = 0.0036f;
    CHECK(draw() < 0.02f);
    CHECK(renderer.DistantSunRefreshes() == before + 3);
    CHECK(draw() < 0.02f);
    CHECK(renderer.DistantSunRefreshes() == before + 3);
    p.sunDir.y = 0;
    p.distantSunShadows = false;
    CHECK(draw() == baseline);
    // A horizontal grass patch at z=64 intersects the left shadow boundary.
    // The samples near x=-223 and -192 straddle the snapped shadow edge.
    // Applying the terrain-only 32-unit drop to the mesh shadow would put
    // both inside the shadow. Compare with each pixel's own unlit-map control.
    SgrsGrassCache grass;
    auto& mesh = grass.meshes.emplace_back();
    mesh.vertexCount = 4;
    mesh.indexCount = 6;
    mesh.boundingRadius = 100.f;
    grass.vertices = {{{-64,-64,0},0}, {{64,-64,0},0}, {{64,64,0},0}, {{-64,64,0},0}};
    grass.indices = {0,1,2, 0,2,3};
    grass.cells.push_back({-1,0,0,1});
    grass.instances.push_back({{-192,122,64}, PackGrassInstanceMeta(0, 0.f, 1.f, 1.f)});
    REQUIRE(renderer.UploadGrassCache(std::move(grass), std::array<UINT, 1>{0}, &err));
    renderer.SetDistantGrass(true, 12000.f);
    draw();
    const auto unshadowed = edgeRed;
    REQUIRE(renderer.ReadbackGrassStats().Visible() == 1);
    for (const auto red : unshadowed) {
        REQUIRE(red > 0.1f);
        REQUIRE(red < baseline - 0.05f); // sample really hit grass
    }
    p.distantSunShadows = true;
    draw();
    CHECK(edgeRed[0] > 0.55f * unshadowed[0]);
    CHECK(edgeRed[1] < 0.45f * unshadowed[1]);
    // A standalone house with no grid bit crosses x=0. Its caster and its
    // visible copy must both disappear, including with ground shadows on.
    p.enableGrass = false;
    renderer.SetDistantGrass(false, 12000.f);
    p.parentLod = p.groundShadows = true;
    renderer.SetCellVisible(CellGridIndex(-1, 0), false);
    const float clear[4]{};
    ctx->ClearRenderTargetView(rtv.Get(), clear);
    ctx->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1.f, 0);
    REQUIRE(renderer.RenderIntoExternalTargets(p));
    CHECK(renderer.ReadbackDistantSunChunks() == 1); // only the blocker in x=0 remains
    ctx->CopyResource(staging.Get(), color.Get());
    D3D11_MAPPED_SUBRESOURCE read{};
    REQUIRE(SUCCEEDED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &read)));
    const auto* row = reinterpret_cast<const XMFLOAT4*>(static_cast<const char*>(read.pData) + 32 * read.RowPitch);
    CHECK(row[side / 2].y == 0.f);
    ctx->Unmap(staging.Get(), 0);
    renderer.SetCellVisible(CellGridIndex(-1, 0), true);
    CHECK(draw() < 0.02f);
    CHECK(renderer.ReadbackDistantSunChunks() == 2);

    // Rebuild without the overflow stress instances. The coarse receiver
    // ignores the mask even when the same pixel was covered by PSNativeSun.
    renderer.ClearScene();
    XMStoreFloat4x4(&transform, XMMatrixTranslation(800, 0, 800));
    renderer.AddInstance(board(256, true), transform, CellGridIndex(0, 0));
    REQUIRE(renderer.CommitScene(&err));
    REQUIRE(renderer.SetTerrain({-512, -512, 5, 5, std::vector<std::uint16_t>(25, 32768)}, true));
    p.parentLod = false;
    p.terrainShadows = true;
    p.ambientMatrix = AmbientRows{{{0,0,0,0.25f}, {0,0,0,0.25f}, {0,0,0,0.25f}}};
    REQUIRE(renderer.RenderIntoExternalTargets(p));
    REQUIRE(renderer.ReadbackDistantSunChunks() == 1);
    ComPtr<ID3D11Texture2D> flat;
    ComPtr<ID3D11ShaderResourceView> flatSrv;
    d.Format = DXGI_FORMAT_R32_FLOAT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const std::vector<float> z(side * side, .5f);
    const D3D11_SUBRESOURCE_DATA init{z.data(), side * sizeof(float), 0};
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&d, &init, &flat)));
    REQUIRE(SUCCEEDED(dev->CreateShaderResourceView(flat.Get(), nullptr, &flatSrv)));
    NativeSunView ground;
    ground.target = rtv.Get();
    ground.viewport = p.viewport;
    ground.depth = flatSrv.Get();
    ground.nativeRange = 2000.f;
    ground.eye = p.cameraWorldPos;
    XMStoreFloat4x4(&ground.viewProj, XMMatrixOrthographicRH(512, 512, 0, 4096));
    auto shade = [&](float initial) {
        const float src[]{initial, 1.f, 1.f, 1.f};
        ctx->ClearRenderTargetView(rtv.Get(), src);
        REQUIRE(renderer.ShadeNativeSun(ground));
        ctx->CopyResource(staging.Get(), color.Get());
        REQUIRE(SUCCEEDED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &read)));
        const auto pixel = reinterpret_cast<const XMFLOAT4*>(static_cast<const char*>(read.pData) + 32 * read.RowPitch)[side/2];
        ctx->Unmap(staging.Get(), 0);
        CHECK(pixel.y == 1.f);
        return pixel.x;
    };
    CHECK(shade(1.f) < .01f);
    ground.ground = true;
    const float coarse = shade(1.f);
    REQUIRE(coarse > .15f);
    REQUIRE(coarse < .35f);
    ground.MarkAttachedCell(0, 0, false);
    ground.MarkAttachedCell(1, 0, true);
    CHECK(shade(1.f) == coarse);
    ground.MarkAttachedCell(0, 0, true);
    CHECK(shade(coarse) == coarse); // the replacement already received the mask
    CHECK(shade(1.f) == 1.f);
    ground.ground = false;
    CHECK(shade(0.f) == 0.f); // MIN never relights native shade
    for (const auto& message : renderer.DrainDebugMessages()) FAIL_CHECK(message);
}
