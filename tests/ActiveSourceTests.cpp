#include <catch2/catch_test_macros.hpp>
#include "ActiveCellSource.h"
#include "ActiveCellExperiment.h"
#include "ActiveCellIdentity.h"
#include <memory>

using Microsoft::WRL::ComPtr;
using namespace snan::skse::activecell;

TEST_CASE("Native source views expose the full resolution and all mips", "[active-cell]") {
    SourceImage diffuse{DXGI_FORMAT_BC7_UNORM, 4096, 4096, 13, 0, 13};
    SourceImage normal{DXGI_FORMAT_BC5_UNORM, 1024, 512, 11, 0, 11};
    CHECK(diffuse.Full());
    CHECK(normal.Full());
    ++diffuse.top;
    --diffuse.count;
    CHECK_FALSE(diffuse.Full());
    --normal.levels;
    --normal.count;
    CHECK_FALSE(normal.Full());
    CHECK_FALSE(SourceImage{}.Full());
}

TEST_CASE("The live source pair is borrowed for one submission without replacing bindings", "[active-cell]") {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                       D3D11_SDK_VERSION, &dev, nullptr, &ctx)));
    D3D11_TEXTURE2D_DESC d{};
    d.Width = d.Height = 64;
    d.MipLevels = 7;
    d.ArraySize = d.SampleDesc.Count = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    d.MiscFlags = D3D11_RESOURCE_MISC_RESOURCE_CLAMP;
    ComPtr<ID3D11Texture2D> tex;
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &tex)));
    ComPtr<ID3D11ShaderResourceView> srgb, unorm, coarse;
    D3D11_SHADER_RESOURCE_VIEW_DESC v{};
    v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    v.Texture2D.MipLevels = d.MipLevels;
    v.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    REQUIRE(SUCCEEDED(dev->CreateShaderResourceView(tex.Get(), &v, &srgb)));
    v.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    REQUIRE(SUCCEEDED(dev->CreateShaderResourceView(tex.Get(), &v, &unorm)));
    ++v.Texture2D.MostDetailedMip;
    --v.Texture2D.MipLevels;
    REQUIRE(SUCCEEDED(dev->CreateShaderResourceView(tex.Get(), &v, &coarse)));

    Sources source;
    CHECK_FALSE(source.Read(*ctx.Get()));
    auto bind = [&](ID3D11ShaderResourceView* first, ID3D11ShaderResourceView* second) {
        ID3D11ShaderResourceView* pair[]{first, second};
        ctx->PSSetShaderResources(0, 2, pair);
    };
    bind(srgb.Get(), unorm.Get());
    REQUIRE(source.Read(*ctx.Get()));
    CHECK(source.images[0].format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
    CHECK(source.images[1].format == DXGI_FORMAT_R8G8B8A8_UNORM);
    CHECK(source.StillBound(*ctx.Get()));
    bind(unorm.Get(), srgb.Get());
    CHECK_FALSE(source.StillBound(*ctx.Get()));
    CHECK(source.Read(*ctx.Get()));
    bind(coarse.Get(), unorm.Get());
    CHECK_FALSE(source.Read(*ctx.Get()));
    bind(srgb.Get(), nullptr);
    CHECK_FALSE(source.Read(*ctx.Get()));
    bind(srgb.Get(), unorm.Get());
    ctx->SetResourceMinLOD(tex.Get(), 2);
    CHECK_FALSE(source.Read(*ctx.Get()));
    ctx->SetResourceMinLOD(tex.Get(), 0);
    CHECK(source.Read(*ctx.Get()));
    CHECK(source.StillBound(*ctx.Get()));

    // A streaming update need not change the view. Check each slot
    // independently, with the other texture unable to clamp.
    d.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> other;
    ComPtr<ID3D11ShaderResourceView> fixed;
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &other)));
    v.Texture2D.MostDetailedMip = 0;
    v.Texture2D.MipLevels = d.MipLevels;
    REQUIRE(SUCCEEDED(dev->CreateShaderResourceView(other.Get(), &v, &fixed)));
    for (bool first : {false, true}) {
        bind(first ? srgb.Get() : fixed.Get(), first ? fixed.Get() : unorm.Get());
        REQUIRE(source.Read(*ctx.Get()));
        REQUIRE(source.StillBound(*ctx.Get()));
        ctx->SetResourceMinLOD(tex.Get(), 1.5f);
        REQUIRE(ctx->GetResourceMinLOD(tex.Get()) > 0);
        CHECK_FALSE(source.StillBound(*ctx.Get()));
        CHECK_FALSE(source.Read(*ctx.Get()));
        ctx->SetResourceMinLOD(tex.Get(), 0);
        CHECK_FALSE(source.StillBound(*ctx.Get()));
        REQUIRE(source.Read(*ctx.Get()));
        CHECK(source.StillBound(*ctx.Get()));
    }

    SECTION("A stationary shape needs two fresh visits after either texture recovers") {
        constexpr unsigned tech = 0x202e;
        constexpr std::uintptr_t shape = 0x12000;
        auto filter = std::make_unique<experiment::Filter>();
        IdentityStamp id{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 0x3b, 1, tech, 30, 20};
        id.transform.back() = 1;
        Stability history;
        const auto start = 808 - (StaticOwners<>::Hash(shape) & 7);
        for (bool first : {false, true}) {
            filter->native.Reset();
            history.Invalidate();
            bind(first ? srgb.Get() : fixed.Get(), first ? fixed.Get() : unorm.Get());
            auto visit = [&](std::uint64_t frame) {
                filter->frame = frame;
                if (!filter->Candidate(shape, tech)) return false;
                if (!source.Read(*ctx.Get())) {
                    history.Invalidate();
                    filter->RejectSource(shape, tech);
                    return false;
                }
                return history.Admit(frame, id) && source.StillBound(*ctx.Get());
            };
            REQUIRE_FALSE(visit(start - 2));
            REQUIRE(visit(start - 1));
            ctx->SetResourceMinLOD(tex.Get(), 1.5f);
            REQUIRE_FALSE(visit(start));
            CHECK_FALSE(history.recorded);
            ctx->SetResourceMinLOD(tex.Get(), 0);
            REQUIRE(source.Read(*ctx.Get()));
            for (unsigned delay = 1; delay < 8; ++delay) {
                CHECK_FALSE(visit(start + delay));
                CHECK_FALSE(history.recorded);
            }
            CHECK_FALSE(visit(start + 8));
            CHECK(history.recorded);
            CHECK(visit(start + 9));
            CHECK(filter->deferred == 0);
        }
    }

    // A single texel has a complete one-level chain. Its writable
    // descriptor must still disqualify the draw in either slot.
    d.Width = d.Height = d.MipLevels = 1;
    d.Usage = D3D11_USAGE_DYNAMIC;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> writable;
    ComPtr<ID3D11ShaderResourceView> dynamic;
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &writable)));
    REQUIRE(SUCCEEDED(dev->CreateShaderResourceView(writable.Get(), nullptr, &dynamic)));
    bind(dynamic.Get(), unorm.Get());
    CHECK_FALSE(source.Read(*ctx.Get()));
    bind(srgb.Get(), dynamic.Get());
    CHECK_FALSE(source.Read(*ctx.Get()));
    CHECK_FALSE(source.StillBound(*ctx.Get()));
    bind(srgb.Get(), unorm.Get());
    CHECK(source.Read(*ctx.Get()));
    CHECK(source.StillBound(*ctx.Get()));
}
