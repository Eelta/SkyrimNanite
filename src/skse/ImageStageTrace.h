#pragma once
#include "viewer/D3D11NaniteRenderer.h"
#include "Config.h"
#include <array>
#include <fstream>
#include <format>
#include <wrl/client.h>

namespace snan::skse {
// Single-frame, opt-in measurement of the inputs to the native image pass.
// Copy only. No resource is bound or modified, including on a readback error.
// Staging one plane at a time bounds temporary VRAM. This intentionally stalls
// a diagnostic frame and is disabled for all benchmark runs.
class ImageStageTrace {
public:
    void Start(std::uint32_t id, std::uint64_t frame, ImageTraceMode mode, bool deferred,
               const viewer::NativeFogInput::Constants& fog, ID3D11DeviceContext* ctx,
               ID3D11RenderTargetView* color) noexcept {
        if (!id || !ctx || !color || mode == ImageTraceMode::Off)
            return;
        try {
            auto dir = SKSE::log::log_directory();
            if (!dir)
                return;
            const auto file = std::format("SkyrimNanite-View-{}-{}-{}.snfog", GetCurrentProcessId(), GetTickCount64(), id);
            out_.open(*dir / file, std::ios::binary | std::ios::noreplace);
            if (!out_) {
                spdlog::warn("[ImageTrace] id={} cannot create capture", id);
                return;
            }
            const std::uint32_t header[]{0x31544653u, id, static_cast<std::uint32_t>(mode), deferred ? 1u : 0u};
            Write(header);
            Write(frame);
            // Keep the SFT1 header at 72 bytes. Record the unadjusted engine snapshot.
            Write(fog.nearColorDistance);
            Write(fog.farColorDistance);
            Write(fog.curve);
            spdlog::info("[ImageTrace] id={} frame={} file={}", id, frame, file);
            ctx_ = ctx;
            Plane(1, color);
        } catch (const std::exception& ex) {
            ctx_ = nullptr;
            spdlog::warn("[ImageTrace] id={} start failed {}", id, ex.what());
        }
    }

    void Native(ID3D11RenderTargetView* color, ID3D11ShaderResourceView* postZ,
                const viewer::NativeFogInput& fog) noexcept {
        if (!ctx_)
            return;
        Plane(2, color);
        Plane(3, postZ);
        for (std::uint32_t i = 0; i < 4; ++i)
            Plane(4 + i, fog.views[i]);
    }

    void Finish(ID3D11RenderTargetView* color, bool repaired) noexcept {
        if (!ctx_)
            return;
        if (repaired)
            Plane(8, color);
        if (!ctx_)
            return;
        const std::uint32_t footer[]{0, repaired ? 1u : 0u, 0, 0, 0};
        Write(footer);
        out_.flush();
        if (!out_)
            spdlog::warn("[ImageTrace] incomplete file");
        ctx_ = nullptr;
    }

private:
    std::ofstream out_;
    ID3D11DeviceContext* ctx_{};

    template <class T> void Write(const T& value) noexcept {
        out_.write(reinterpret_cast<const char*>(&value), sizeof(value));
    }

    bool Copy(std::uint32_t tag, ID3D11View* view) noexcept {
        using Microsoft::WRL::ComPtr;
        if (!view || !out_)
            return false;
        ComPtr<ID3D11Resource> src;
        ComPtr<ID3D11Texture2D> tex, read;
        view->GetResource(&src);
        if (!src || FAILED(src.As(&tex)))
            return false;
        D3D11_TEXTURE2D_DESC d{};
        tex->GetDesc(&d);
        if (d.ArraySize != 1 || d.MipLevels != 1 || d.SampleDesc.Count != 1 ||
            !d.Width || !d.Height || std::uint64_t(d.Width) * d.Height > 10000000)
            return false;
        std::uint32_t bytes{};
        switch (d.Format) {
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_FLOAT: bytes = 8; break;
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM: bytes = 4; break;
        case DXGI_FORMAT_R8G8_TYPELESS:
        case DXGI_FORMAT_R8G8_UNORM: bytes = 2; break;
        default: return false;
        }
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = d.MiscFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Device> device;
        ctx_->GetDevice(&device);
        if (!device || FAILED(device->CreateTexture2D(&d, nullptr, &read)))
            return false;
        ctx_->CopyResource(read.Get(), src.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(ctx_->Map(read.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
            return false;
        const std::uint32_t header[]{tag, static_cast<std::uint32_t>(d.Format), d.Width, d.Height, bytes};
        Write(header);
        const auto* row = static_cast<const char*>(mapped.pData);
        const bool valid = row && mapped.RowPitch >= d.Width * bytes;
        if (valid)
            for (UINT y = 0; y < d.Height && out_; ++y, row += mapped.RowPitch)
                out_.write(row, d.Width * bytes);
        ctx_->Unmap(read.Get(), 0);
        return valid && out_.good();
    }

    void Plane(std::uint32_t tag, ID3D11View* view) noexcept {
        if (ctx_ && !Copy(tag, view)) {
            spdlog::warn("[ImageTrace] incomplete readback at plane {}", tag);
            ctx_ = nullptr;
        }
    }
};
} // namespace snan::skse
