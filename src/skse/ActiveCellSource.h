#pragma once
#include <array>
#include <bit>
#include <cstdint>
#include <d3d11.h>
#include <wrl/client.h>

namespace snan::skse::activecell {
// Use the source material in place. The opaque pass has already selected
// all dimensions, color-space views, mips, samplers and texture overrides.
// An unavailable or clamped source remains a native draw.
struct SourceImage {
    DXGI_FORMAT format{};
    UINT width{}, height{}, levels{}, top{}, count{};
    bool operator==(const SourceImage&) const = default;
    bool Full() const noexcept {
        const UINT size = width > height ? width : height;
        return width && height && size <= D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
               format != DXGI_FORMAT_UNKNOWN && levels == unsigned(std::bit_width(size)) && !top && count == levels;
    }
};

struct Sources {
    using View = Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>;
    std::array<View, 2> views;
    std::array<SourceImage, 2> images{};

private:
    std::array<bool, 2> clampable{};
    bool complete{};

public:
    // Keep the references on the submitting thread, only for the scope of
    // this draw. There are no loader calls, staging textures or private SRVs.
    bool Read(ID3D11DeviceContext& ctx) noexcept {
        complete = false;
        ID3D11ShaderResourceView* items[2]{};
        ctx.PSGetShaderResources(0, 2, items);
        for (unsigned i = 0; i < 2; ++i) views[i].Attach(items[i]);
        for (unsigned i = 0; i < 2; ++i) {
            auto* v = views[i].Get();
            if (!v) return false;
            D3D11_SHADER_RESOURCE_VIEW_DESC view{};
            v->GetDesc(&view);
            if (view.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) return false;
            Microsoft::WRL::ComPtr<ID3D11Resource> resource;
            Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
            v->GetResource(&resource);
            if (!resource || FAILED(resource.As(&tex))) return false;
            D3D11_TEXTURE2D_DESC d{};
            tex->GetDesc(&d);
            clampable[i] = (d.MiscFlags & D3D11_RESOURCE_MISC_RESOURCE_CLAMP) != 0;
            if (d.ArraySize != 1 || d.SampleDesc.Count != 1 || d.CPUAccessFlags ||
                (d.Usage != D3D11_USAGE_IMMUTABLE && d.Usage != D3D11_USAGE_DEFAULT) ||
                d.BindFlags != D3D11_BIND_SHADER_RESOURCE ||
                (clampable[i] && ctx.GetResourceMinLOD(resource.Get()) != 0))
                return false;
            images[i] = {view.Format, d.Width, d.Height, d.MipLevels, view.Texture2D.MostDetailedMip,
                         view.Texture2D.MipLevels};
            if (!images[i].Full()) return false;
        }
        complete = true;
        return true;
    }

    bool StillBound(ID3D11DeviceContext& ctx) const noexcept {
        if (!complete) return false;
        ID3D11ShaderResourceView* live[2]{};
        ctx.PSGetShaderResources(0, 2, live);
        bool same = true;
        for (unsigned i = 0; i < 2; ++i) {
            if (!live[i] || live[i] != views[i].Get()) same = false;
            if (live[i]) live[i]->Release();
        }
        if (!same) return false;
        // The host can raise the minimum mip without rebinding the SRV.
        for (unsigned i = 0; i < 2; ++i) {
            if (!clampable[i]) continue;
            Microsoft::WRL::ComPtr<ID3D11Resource> resource;
            views[i]->GetResource(&resource);
            if (!resource || ctx.GetResourceMinLOD(resource.Get()) != 0) return false;
        }
        return true;
    }
};
} // namespace snan::skse::activecell
