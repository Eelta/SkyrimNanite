#include "viewer/LandPass.h"
#include "viewer/D3D11NaniteRenderer.h"
#include "viewer/StandaloneD3D11.h"
#include "pipeline/DistantTextureAtlas.h"
#include "world/LandSurface.h"
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <random>
#include <thread>

namespace {
using namespace snan;
using namespace snan::viewer;
using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

struct LandTestFiles {
    fs::path root;
    LandTestFiles() {
        do {
            root = fs::temp_directory_path() / ("snan-land-" + std::to_string(std::random_device{}()));
        } while (!fs::create_directory(root));
    }
    ~LandTestFiles() {
        std::error_code ec;
        fs::remove(root / "world.land", ec);
        fs::remove(root / "land.satl", ec);
        fs::remove(root, ec);
    }
};
} // namespace

TEST_CASE("LAND pass draws painted quadrants while preserving near depth, native cells and uncovered pixels",
          "[stage1][gpu][land-surface]") {
    LandTestFiles files;
    pipeline::SnanTextureAtlas atlas;
    atlas.sliceSize = 1;
    atlas.paths = {"", "textures\\landscape\\red.dds", "textures\\landscape\\green.dds"};
    atlas.pixels = {255,255,255,255, 255,0,0,255, 0,255,0,255};
    atlas.Save(files.root / "land.satl");
    world::LandSurface land;
    land.diffuse = {{1, atlas.paths[1]}, {2, atlas.paths[2]}};
    auto& tile = land.tiles[{0, 0}];
    for (auto& v : tile.samples) {
        v.normal = {0, 0, 127};
        v.height = 32768;
        v.color = {255, 128, 255};
    }
    // Interior extrema must be included even when the four corners are flat.
    tile.samples[8 * 33 + 8].height -= 128;
    tile.samples[24 * 33 + 24].height += 128;
    for (uint32_t i : {0u, 3u}) {
        auto& q = tile.quads[i];
        q.layers[0] = 1;
        q.layers[1] = 2;
        for (auto& w : q.weights) w[1] = 64;
    }
    REQUIRE(world::SaveLandSurface(files.root / "world.land", land, {atlas.paths, atlas.pixels}, 60, 17) == 2);
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    UINT flags = 0;
    if (FAILED(CreateStandaloneDevice(flags, &dev, &ctx))) SKIP("No hardware D3D11 adapter");
    auto pass = LandPass::Load(dev.Get(), StandaloneShaders(SNAN_SHADER_DIR), files.root, 60, 17);
    REQUIRE(pass);
    constexpr UINT side = 64;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = td.Height = side;
    td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_D32_FLOAT;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    ComPtr<ID3D11Texture2D> depth, color, normal, copy;
    ComPtr<ID3D11DepthStencilView> dsv;
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &depth)));
    REQUIRE(SUCCEEDED(dev->CreateDepthStencilView(depth.Get(), nullptr, &dsv)));
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11RenderTargetView> rtv, normals;
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &color)));
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &normal)));
    REQUIRE(SUCCEEDED(dev->CreateRenderTargetView(color.Get(), nullptr, &rtv)));
    REQUIRE(SUCCEEDED(dev->CreateRenderTargetView(normal.Get(), nullptr, &normals)));
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &copy)));
    D3D11_DEPTH_STENCIL_DESC dd{};
    dd.DepthEnable = TRUE;
    dd.DepthFunc = D3D11_COMPARISON_GREATER;
    dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    ComPtr<ID3D11DepthStencilState> state;
    REQUIRE(SUCCEEDED(dev->CreateDepthStencilState(&dd, &state)));
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(NaniteFrameConstants);
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ComPtr<ID3D11Buffer> cb;
    REQUIRE(SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &cb)));
    NaniteFrameConstants frame{};
    frame.viewProj = DirectX::XMFLOAT4X4(1.f/2048,0,0,0, 0,1.f/2048,0,0, 0,0,0,0, -1,-1,0.5f,1);
    frame.sunDir = {0,0,1};
    frame.sunColor = {1,1,1};
    ID3D11RenderTargetView* outputs[] = {rtv.Get(), normals.Get()};
    std::array<uint32_t, kCellMaskWords> mask;
    mask.fill(~0u);
    const auto bit = CellGridIndex(0, 0);
    ComPtr<ID3D11Query> query;
    const D3D11_QUERY_DESC queryDesc{D3D11_QUERY_PIPELINE_STATISTICS, 0};
    REQUIRE(SUCCEEDED(dev->CreateQuery(&queryDesc, &query)));
    D3D11_QUERY_DATA_PIPELINE_STATISTICS stats{};
    constexpr UINT trianglesPerQuad = 16 * 16 * 2;
    using Pixel = std::array<uint8_t, 4>;
    auto render = [&](float camX, float nearest, const DirectX::XMFLOAT4* planes = nullptr) {
        frame.cameraPos = {camX, 2048, 2048};
        ctx->UpdateSubresource(cb.Get(), 0, nullptr, &frame, 0, 0);
        const float clear[4]{};
        ctx->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, nearest, 0);
        ctx->ClearRenderTargetView(rtv.Get(), clear);
        ctx->ClearRenderTargetView(normals.Get(), clear);
        ctx->Begin(query.Get());
        pass->Draw(ctx.Get(), outputs, 2, dsv.Get(), state.Get(), {0,0,side,side,0,1},
                   cb.Get(), frame.cameraPos, {}, mask, planes);
        ctx->End(query.Get());
        ctx->CopyResource(copy.Get(), color.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        REQUIRE(SUCCEEDED(ctx->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &m)));
        std::array<Pixel, side * side> pixels{};
        for (UINT y = 0; y < side; ++y)
            std::memcpy(pixels.data() + y * side, static_cast<const uint8_t*>(m.pData) + y * m.RowPitch, side * 4);
        ctx->Unmap(copy.Get(), 0);
        HRESULT result;
        while ((result = ctx->GetData(query.Get(), &stats, sizeof(stats), 0)) == S_FALSE) std::this_thread::yield();
        REQUIRE(result == S_OK);
        return pixels;
    };
    const auto filled = render(2048, 0);
    CHECK(stats.IAPrimitives == 2 * trianglesPerQuad);
    auto coverage = [](const auto& pixels) { return std::ranges::count_if(pixels, [](Pixel p) { return p[3] != 0; }); };
    CHECK(coverage(filled) == side * side / 2);
    const auto sample = filled[48 * side + 16];
    CHECK(std::abs(int(sample[0]) - 191) <= 1);
    CHECK(std::abs(int(sample[1]) - 32) <= 1);
    CHECK(sample[2] == 0);
    CHECK(sample[3] == 255);
    CHECK(filled[16 * side + 16][3] == 0);
    CHECK(coverage(render(2048, 0.75f)) == 0);
    mask[bit >> 5] &= ~(1u << (bit & 31u));
    CHECK(coverage(render(2048, 0)) == 0);
    mask[bit >> 5] |= 1u << (bit & 31u);
    CHECK((render(2048, 0) == filled));
    const auto partial = render(23552, 0);
    CHECK(coverage(partial) > 0);
    CHECK(coverage(partial) < coverage(filled));
    CHECK((render(23552, 0) == partial));

    // Same camera cell. First touch the outer fade radius, then move past
    // the first quadrant, then past both. The nearest edge controls culling.
    CHECK(coverage(render(24576, 0)) > 0);
    CHECK(stats.IAPrimitives == 2 * trianglesPerQuad);
    const auto edge = render(24832, 0);
    CHECK(coverage(edge) > 0);
    CHECK(stats.IAPrimitives == trianglesPerQuad);
    CHECK(coverage(render(27136, 0)) == 0);
    CHECK(stats.IAPrimitives == 0);
    CHECK((render(24832, 0) == edge));
    CHECK((render(2048, 0) == filled));

    // Pan across the same VB. Changing the selected slot must replace the
    // indices even when the count stays fixed. Compare against hardware clip.
    const auto original = frame.viewProj;
    auto compareView = [&] {
        const auto reference = render(2048, 0);
        REQUIRE(coverage(reference) > 0);
        CHECK(stats.IAPrimitives == 2 * trianglesPerQuad);
        CHECK((render(2048, 0, frame.frustumPlanes) == reference));
        CHECK(stats.IAPrimitives == trianglesPerQuad);
        CHECK((render(2048, 0, frame.frustumPlanes) == reference));
    };
    frame.viewProj._41 = -2.5f;
    frame.frustumPlanes[0] = {1, 0, 0, -3072};
    compareView();
    frame.viewProj._41 = 0.5f;
    frame.frustumPlanes[0] = {};
    frame.frustumPlanes[1] = {-1, 0, 0, 1024};
    compareView();

    frame.viewProj = original;
    frame.viewProj._43 = -0.25f;
    frame.frustumPlanes[1] = {};
    for (const float sign : {1.f, -1.f}) {
        frame.viewProj._33 = sign / 256.f;
        frame.frustumPlanes[4] = {0, 0, sign, -64};
        compareView();
    }
}
