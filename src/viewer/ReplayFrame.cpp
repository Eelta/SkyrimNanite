#include "viewer/ReplayFrame.h"
#include <cstring>
#include <cmath>
#include <fstream>
#include <stdexcept>

namespace snan::viewer {
namespace {
using Microsoft::WRL::ComPtr;
constexpr std::uint32_t kViewV1 = 0x31564e53; // SNV1
constexpr std::uint32_t kViewV2 = 0x32564e53; // SNV2 appends 3 ambient rows immediately before mask count
constexpr std::uint32_t kMaxWords = 1u << 20;

void Check(const ReplayFrame& f, std::uint32_t words) {
    const auto& p = f.params;
    const auto& v = p.viewport;
    if (p.ambientMatrix)
        for (const auto& row : *p.ambientMatrix)
            if (!(std::isfinite(row.x) && std::isfinite(row.y) && std::isfinite(row.z) && std::isfinite(row.w)))
                throw std::runtime_error("Invalid ambient matrix in replay");
    if (!f.world || !p.rtWidth || !p.rtHeight || p.rtWidth > 16384 || p.rtHeight > 16384 ||
        std::uint64_t(p.rtWidth) * p.rtHeight > 64u * 1024 * 1024 || words > kMaxWords ||
        !(v.Width >= 1 && v.Height >= 1 && v.TopLeftX >= 0 && v.TopLeftY >= 0 &&
          v.TopLeftX + v.Width <= p.rtWidth && v.TopLeftY + v.Height <= p.rtHeight &&
          v.MinDepth == 0 && v.MaxDepth == 1 && f.grassDistance >= 1024 && f.grassDistance <= 200000 &&
          p.zNear > 0 && p.zFar > p.zNear && p.projY > 0 && p.errorThresholdPx > 0 &&
          p.distantRenderScale >= 0.5f && p.distantRenderScale <= 1.0f) ||
        (f.depthFormat != DXGI_FORMAT_D24_UNORM_S8_UINT && f.depthFormat != DXGI_FORMAT_D32_FLOAT))
        throw std::runtime_error("Unsupported replay view or depth format");
}

// The format contains named numeric fields in order. ExternalRenderParams also
// holds borrowed pointers and spans, and must never be serialized as a struct.
template<class F, class IO>
void CameraFields(F& f, const IO& io) {
    auto& p = f.params;
    io(f.world); io(f.grassDistance); io(f.depthFormat);
    io(p.rtWidth); io(p.rtHeight); io(p.viewport);
    io(p.viewProj); io(p.prevViewProj); io(p.viewProjUnjittered); io(p.prevViewProjUnjittered);
    io(p.view); io(p.cameraWorldPos); io(p.posAdjust); io(p.prevPosAdjust);
    io(p.projY); io(p.zNear); io(p.zFar);
    io(p.sunDir); io(p.sunColor); io(p.skyAmbient); io(p.groundAmbient);
    io(p.fogNearColor); io(p.fogFarColor); io(p.fogNear); io(p.fogFar); io(p.fogPower); io(p.fogClamp);
    io(p.errorThresholdPx); io(p.distantRenderScale);
}
} // namespace

void SaveReplay(const std::filesystem::path& file, const ReplayFrame& f) {
    if (f.cellMask.size() > kMaxWords || f.depth.size() != std::uint64_t(f.params.rtWidth) * f.params.rtHeight)
        throw std::runtime_error("Replay size mismatch");
    const auto count = static_cast<std::uint32_t>(f.cellMask.size());
    Check(f, count);
    std::ofstream out(file, std::ios::binary | std::ios::noreplace);
    out.exceptions(std::ios::badbit | std::ios::failbit);
    auto write = [&out](const auto& value) {
        out.write(reinterpret_cast<const char*>(&value), sizeof(value));
    };
    write(f.params.ambientMatrix ? kViewV2 : kViewV1);
    CameraFields(f, write);
    if (f.params.ambientMatrix) write(*f.params.ambientMatrix);
    write(count);
    if (count)
        out.write(reinterpret_cast<const char*>(f.cellMask.data()), count * 4ull);
    out.write(reinterpret_cast<const char*>(f.depth.data()), f.depth.size() * 4ull);
    out.close();
}

ReplayFrame ReadReplay(const std::filesystem::path& file) {
    ReplayFrame f;
    std::ifstream in(file, std::ios::binary);
    in.exceptions(std::ios::badbit | std::ios::failbit);
    auto read = [&in](auto& value) {
        in.read(reinterpret_cast<char*>(&value), sizeof(value));
    };
    std::uint32_t magic{}, count{};
    read(magic);
    if (magic != kViewV1 && magic != kViewV2)
        throw std::runtime_error("Unknown replay version");
    CameraFields(f, read);
    if (magic == kViewV2) read(f.params.ambientMatrix.emplace());
    read(count);
    Check(f, count);
    const auto pixels = std::size_t(f.params.rtWidth) * f.params.rtHeight;
    if (std::filesystem::file_size(file) != static_cast<std::uint64_t>(in.tellg()) + (count + pixels) * 4ull)
        throw std::runtime_error("Incorrect replay length");
    f.cellMask.resize(count);
    if (count)
        in.read(reinterpret_cast<char*>(f.cellMask.data()), count * 4ull);
    f.depth.resize(pixels);
    in.read(reinterpret_cast<char*>(f.depth.data()), pixels * 4ull);
    return f;
}

void CaptureReplay(const std::filesystem::path& file, ID3D11DeviceContext& context,
                   const ExternalRenderParams& params, std::uint32_t world, float grassDistance) {
    if (!params.skyrimDSV || params.isWaterReflection || params.cellVisibleBitmask.size() > kMaxWords)
        throw std::runtime_error("A main depth buffer and valid cell mask are required");
    ReplayFrame f;
    f.params = params;
    f.world = world;
    f.grassDistance = grassDistance;
    D3D11_DEPTH_STENCIL_VIEW_DESC view{};
    params.skyrimDSV->GetDesc(&view);
    // The replay format stores one 32-bit word per pixel. The depth plane
    // of CS's D32S8 is lossless as D32_FLOAT. Skip its stencil and padding.
    const bool floatStencil = view.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    f.depthFormat = floatStencil ? DXGI_FORMAT_D32_FLOAT : view.Format;
    Check(f, static_cast<UINT>(params.cellVisibleBitmask.size()));
    ComPtr<ID3D11Resource> src;
    params.skyrimDSV->GetResource(&src);
    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(src.As(&tex)))
        throw std::runtime_error("Missing depth texture");
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    if (view.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2D || view.Texture2D.MipSlice ||
        d.SampleDesc.Count != 1 || d.ArraySize != 1 || d.MipLevels != 1 ||
        d.Width != params.rtWidth || d.Height != params.rtHeight)
        throw std::runtime_error("Expected single-sample depth matching the main target");
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = d.MiscFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Device> device;
    context.GetDevice(&device);
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &staging)))
        throw std::runtime_error("Cannot allocate depth readback");
    f.cellMask.assign(params.cellVisibleBitmask.begin(), params.cellVisibleBitmask.end());
    f.depth.resize(std::size_t(d.Width) * d.Height);
    context.CopyResource(staging.Get(), tex.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context.Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        throw std::runtime_error("Cannot read depth");
    for (UINT y = 0; y < d.Height; ++y) {
        auto* dst = f.depth.data() + std::size_t(y) * d.Width;
        const auto* srcRow = static_cast<const char*>(m.pData) + std::size_t(y) * m.RowPitch;
        if (floatStencil) {
            for (UINT x = 0; x < d.Width; ++x)
                std::memcpy(dst + x, srcRow + x * 8u, 4u);
        } else {
            std::memcpy(dst, srcRow, d.Width * 4u);
        }
    }
    context.Unmap(staging.Get(), 0);
    SaveReplay(file, f);
}

void CaptureSceneColor(const std::filesystem::path& file, ID3D11DeviceContext& context,
                       const ExternalRenderParams& params) {
    if (!params.mainRTV || params.isWaterReflection || !params.rtWidth || !params.rtHeight ||
        params.rtWidth > 16384 || params.rtHeight > 16384 ||
        std::uint64_t(params.rtWidth) * params.rtHeight > 64u * 1024 * 1024)
        throw std::runtime_error("A main HDR target is required");
    D3D11_RENDER_TARGET_VIEW_DESC view{};
    params.mainRTV->GetDesc(&view);
    ComPtr<ID3D11Resource> src;
    params.mainRTV->GetResource(&src);
    ComPtr<ID3D11Texture2D> tex;
    if (view.Format != DXGI_FORMAT_R16G16B16A16_FLOAT || view.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D ||
        view.Texture2D.MipSlice || !src || FAILED(src.As(&tex)))
        throw std::runtime_error("Expected an RGBA16F main target");
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    if (d.Width != params.rtWidth || d.Height != params.rtHeight || d.ArraySize != 1 || d.SampleDesc.Count != 1)
        throw std::runtime_error("Unexpected HDR target size");
    d.Format = view.Format;
    d.MipLevels = 1;
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = d.MiscFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Device> device;
    context.GetDevice(&device);
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&d, nullptr, &staging)))
        throw std::runtime_error("Cannot allocate HDR readback");
    std::vector<char> pixels(std::size_t(d.Width) * d.Height * 8);
    context.CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, tex.Get(), 0, nullptr);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context.Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        throw std::runtime_error("Cannot read HDR target");
    for (UINT y = 0; y < d.Height; ++y)
        std::memcpy(pixels.data() + std::size_t(y) * d.Width * 8,
                    static_cast<const char*>(m.pData) + std::size_t(y) * m.RowPitch, d.Width * 8u);
    context.Unmap(staging.Get(), 0);
    std::ofstream out(file, std::ios::binary | std::ios::noreplace);
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out.write(pixels.data(), static_cast<std::streamsize>(pixels.size()));
    out.close();
}
} // namespace snan::viewer
