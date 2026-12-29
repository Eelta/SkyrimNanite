#pragma once

#include "ActiveCellPass.h"
#include <wrl/client.h>

namespace snan::skse::activecell {
using Microsoft::WRL::ComPtr;
using ColorViews = std::array<ComPtr<ID3D11RenderTargetView>, 8>;

// The descriptions of an existing D3D11 view and texture are immutable.
// Keep one owning tuple only until the end of this frame, so a recycled
// address cannot impersonate a view. Every draw still reads the actual
// bindings and compares them with the current Skyrim targets.
struct FrameOutputs {
    ColorViews color;
    ComPtr<ID3D11DepthStencilView> depth;
    std::uintptr_t resource{};
    std::array<DXGI_FORMAT, 8> formats{};
    DXGI_FORMAT depthFormat{};
    unsigned width{}, height{}, hits{};
    bool singleSample{};

    void Clear() noexcept {
        for (auto& c : color) c.Reset();
        depth.Reset();
        resource = 0;
        hits = 0;
    }

    bool Read(const ColorViews& current, ID3D11DepthStencilView* dsv, ID3D11Resource* expected,
              Outputs& out) noexcept {
        if (!dsv || dsv != depth.Get() || !expected || reinterpret_cast<std::uintptr_t>(expected) != resource)
            return false;
        for (unsigned i = 0; i < color.size(); ++i)
            if (!current[i] || current[i].Get() != color[i].Get()) return false;
        out.format = formats;
        out.depth = depthFormat;
        out.width = width;
        out.height = height;
        out.singleSample = singleSample;
        out.mainDepth = out.sameTargets = true;
        ++hits;
        return true;
    }

    void Remember(const ColorViews& current, ID3D11DepthStencilView* dsv, ID3D11Resource* expected,
                  const Outputs& out) noexcept {
        color = current;
        depth = dsv;
        resource = reinterpret_cast<std::uintptr_t>(expected);
        formats = out.format;
        depthFormat = out.depth;
        width = out.width;
        height = out.height;
        singleSample = out.singleSample;
    }
};

struct Bindings {
    ColorViews rt;
    ComPtr<ID3D11DepthStencilView> dsv;
    ComPtr<ID3D11DepthStencilState> dss;
    ComPtr<ID3D11BlendState> blend;
    ComPtr<ID3D11RasterizerState> raster;
    ComPtr<ID3D11Buffer> vb, ib;
    D3D11_DEPTH_STENCIL_DESC ds{};
    D3D11_RASTERIZER_DESC rs{};
    UINT stencil{}, stride{}, vertexOffset{}, indexOffset{};
    UINT sampleMask{};
    std::array<float, 4> blendFactor{};
    DXGI_FORMAT indexFormat{};
    D3D11_PRIMITIVE_TOPOLOGY topology{};
    Outputs outputs{};

    bool Read(ID3D11DeviceContext& ctx, bool depthOnly = false, FrameOutputs* frameOutputs = nullptr);
    MaterialKey Key(ID3D11DeviceContext& ctx, std::uint32_t technique, const void* material) const;
};
} // namespace snan::skse::activecell
