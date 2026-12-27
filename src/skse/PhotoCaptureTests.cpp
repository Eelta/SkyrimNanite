#include "PhotoCapture.h"
#include "NaniteRuntimeBackend.h"
#include "viewer/ReplayFrame.h"
#include "world/EnableParents.h"
#include <catch2/generators/catch_generators.hpp>
#include <catch2/catch_test_macros.hpp>
#include <Windows.h>
#include <wrl/client.h>
#include <array>
#include <format>
#include <fstream>
#include <iterator>

using namespace snan::skse;
using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

TEST_CASE("Photo frames pass the real grass grid independently of the object handoff", "[photo][controls]") {
    ActiveCellMask objects, real;
    objects.Exclude(0, 0);
    real.Exclude(0, 0);
    real.Exclude(-1, 0);
    SkyrimFrameSnapshot frame;
    frame.activeCells = &objects;
    CHECK(NaniteRuntimeBackend::MakeRenderParams(frame, false).grassCellVisibleBitmask.empty());
    frame.grassActiveCells = &real;
    const auto params = NaniteRuntimeBackend::MakeRenderParams(frame, false);
    REQUIRE(params.cellVisibleBitmask.size() == snan::viewer::kCellMaskWords);
    REQUIRE(params.grassCellVisibleBitmask.size() == snan::viewer::kCellMaskWords);
    const auto bit = snan::viewer::CellGridIndex(-1, 0);
    const auto mask = 1u << (bit % 32);
    CHECK((params.cellVisibleBitmask[bit / 32] & mask) != 0);
    CHECK((params.grassCellVisibleBitmask[bit / 32] & mask) == 0);
}

TEST_CASE("A photo spot is a complete, same-frame pair or stays unpublished", "[photo][capture]") {
    const bool reverse = GENERATE(false, true);
    CAPTURE(reverse);
    const auto temp = fs::temp_directory_path() /
                      std::format("snan-spot-{}-{}", GetCurrentProcessId(), GetTickCount64());
    REQUIRE(fs::create_directory(temp));
    const auto root = temp / "SkyrimNanite-Spots";
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                        D3D11_SDK_VERSION, &device, nullptr, &context)));
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = 3;
    desc.Height = 2;
    desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> color, depth;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11DepthStencilView> dsv;
    REQUIRE(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &color)));
    REQUIRE(SUCCEEDED(device->CreateRenderTargetView(color.Get(), nullptr, &rtv)));
    desc.Format = reverse ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : DXGI_FORMAT_D24_UNORM_S8_UINT;
    desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    REQUIRE(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &depth)));
    REQUIRE(SUCCEEDED(device->CreateDepthStencilView(depth.Get(), nullptr, &dsv)));

    SkyrimFrameSnapshot f;
    f.frameNumber = 41;
    f.worldspaceFormId = 0x3c;
    f.settings.directionalSnowStrength = 0.3f;
    f.settings.grassBrightness = 1.25f;
    f.settings.treeCanopyFadeDistance = 8145.f;
    f.context = context.Get();
    f.mainRTV = rtv.Get();
    f.mainDSV = dsv.Get();
    snan::viewer::ExternalRenderParams p;
    p.rtWidth = desc.Width;
    p.rtHeight = desc.Height;
    p.viewport = {0, 0, 3, 2, 0, 1};
    p.mainRTV = f.mainRTV;
    p.skyrimDSV = f.mainDSV;
    p.cameraWorldPos = {15, -25, 10};
    if (reverse) {
        DirectX::XMStoreFloat4x4(&p.viewProj, DirectX::XMMatrixPerspectiveFovLH(1.f, 1.5f, 353840.f, 15.f));
        p.hostRemapsDepthTest = true;
    }
    p.wideDetail = true;
    const std::array<std::uint32_t, 2> cells = {2, 7};
    p.cellVisibleBitmask = cells;
    const float before[] = {1, 0, 0, 1}, after[] = {0, 1, 0, 1};
    context->ClearRenderTargetView(f.mainRTV, before);
    context->ClearDepthStencilView(f.mainDSV, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, reverse ? .25f : 1.f, 7);
    {
        photo::SpotCapture invalid;
        CHECK_THROWS(invalid.Finish(f, p));
        CHECK_THROWS(invalid.Begin({}, f, p, false, false));
        p.isWaterReflection = true;
        CHECK_THROWS(invalid.Begin(temp, f, p, false, false));
        p.isWaterReflection = false;
        CHECK_FALSE(fs::exists(root));
    }
    snan::world::ParentCatalog parents;
    parents.worldspaceFormId = f.worldspaceFormId;
    parents.loadOrderHash = 123;
    parents.parents.push_back({0x123, 0x234, 0});
    const std::array mask{2u};
    {
        photo::SpotCapture stale;
        stale.Begin(temp, f, p, false, false, &parents, mask);
        REQUIRE_FALSE(fs::exists(root / stale.Name() / "spot.json"));
        ++f.frameNumber;
        CHECK_THROWS(stale.Finish(f, p));
    }
    REQUIRE(fs::is_empty(root));
    fs::path dir;
    {
        photo::SpotCapture collision;
        collision.Begin(temp, f, p, false, false);
        dir = root / collision.Name();
        std::ofstream(dir / "live.rgba16f", std::ios::binary | std::ios::noreplace) << "keep";
        CHECK_THROWS(collision.Finish(f, p));
    }
    CHECK_FALSE(fs::exists(dir / "spot.json"));
    CHECK(fs::file_size(dir / "live.rgba16f") == 4);
    CHECK(fs::remove(dir / "live.rgba16f"));
    CHECK(fs::remove(dir));
    {
        photo::SpotCapture spot;
        spot.Begin(temp, f, p, true, false, &parents, mask);
        dir = root / spot.Name();
        CHECK_FALSE(fs::exists(dir / "spot.json"));
        CHECK_FALSE(fs::exists(dir / "live.rgba16f"));
        CHECK_THROWS(spot.Begin(temp, f, p, true, false));
        context->ClearRenderTargetView(f.mainRTV, after);
        context->ClearDepthStencilView(f.mainDSV, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.f, 0);
        spot.Finish(f, p);
        CHECK_THROWS(spot.Finish(f, p));
    }
    const auto replay = snan::viewer::ReadReplay(dir / "view.snview");
    CHECK(replay.world == f.worldspaceFormId);
    CHECK(replay.params.cameraWorldPos.y == -25.f);
    CHECK(replay.depthFormat == (reverse ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_D24_UNORM_S8_UINT));
    CHECK(replay.params.ReversedSceneDepth() == reverse);
    CHECK_FALSE(replay.params.hostRemapsDepthTest);
    CHECK(replay.depth == std::vector<std::uint32_t>(6, reverse ? 0x3e800000u : 0x07ffffffu));
    CHECK(replay.cellMask == std::vector<std::uint32_t>(cells.begin(), cells.end()));
    auto checkColor = [&](const char* name, std::array<std::uint16_t, 4> expected) {
        REQUIRE(fs::file_size(dir / name) == 48);
        std::ifstream in(dir / name, std::ios::binary);
        for (unsigned i = 0; i < 6; ++i) {
            std::array<std::uint16_t, 4> pixel{};
            REQUIRE(in.read(reinterpret_cast<char*>(pixel.data()), sizeof(pixel)).good());
            CHECK(pixel == expected);
        }
    };
    checkColor("view.rgba16f", {0x3c00, 0, 0, 0x3c00});
    checkColor("live.rgba16f", {0, 0x3c00, 0, 0x3c00});
    {
        std::ifstream in(dir / "spot.json");
        const std::string metadata{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        CHECK(metadata.contains(R"("geometry": "full")"));
        CHECK(metadata.contains(R"("finerNeedles": false)"));
        CHECK(metadata.contains(R"("sourceDDS": false)"));
        CHECK(metadata.contains(R"("wideDetail": true)"));
        CHECK(metadata.contains(R"("predictiveStreaming": false)"));
        CHECK(metadata.contains(R"("directionalSnowStrength": 0.3,)"));
        CHECK(metadata.contains(R"("grassBrightness": 1.25,)"));
        CHECK(metadata.contains(R"("treeCanopyFadeDistance": 8145,)"));
        CHECK(metadata.contains(R"("frame": 42)"));
        CHECK(metadata.contains(R"("parentMask": true)"));
    }
    const auto bits = dir / "view.parents";
    CHECK(snan::world::LoadParentVisibility(bits, parents) == std::vector<unsigned>{2u});
    auto different = parents;
    different.parents.front().formId++;
    CHECK_THROWS(snan::world::LoadParentVisibility(bits, different));
    different = parents;
    different.worldspaceFormId++;
    CHECK_THROWS(snan::world::LoadParentVisibility(bits, different));
    CHECK_THROWS(snan::world::SaveParentVisibility(bits, parents, mask));
    std::fstream(bits, std::ios::binary | std::ios::in | std::ios::out).seekp(-4, std::ios::end).put(1);
    CHECK_THROWS(snan::world::LoadParentVisibility(bits, parents));
    fs::resize_file(bits, 10);
    CHECK_THROWS(snan::world::LoadParentVisibility(bits, parents));
    for (auto file : {"view.snview", "view.rgba16f", "live.rgba16f", "spot.json", "view.parents"})
        CHECK(fs::remove(dir / file));
    CHECK(fs::remove(dir));
    CHECK(fs::remove(root));
    CHECK(fs::remove(temp));
}
