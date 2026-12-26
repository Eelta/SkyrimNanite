#pragma once

#include "pipeline/DistantTextureAtlas.h"
#include <array>
#include <filesystem>
#include <stop_token>
#include <string>

namespace snan::viewer {
// Optional photo-only path. The first half uses device diffuse indices, the
// second half uses normal indices. Neither half uses SATL file order.
inline constexpr UINT kPhotoSlots = 2 * pipeline::kMaxAtlasSlices;
inline constexpr UINT kPhotoBanks = 80;
using PhotoDemand = std::array<UINT, kPhotoSlots>;

struct PhotoCatalog {
    std::vector<std::string> paths;
    void Add(const pipeline::AtlasUpload& atlas, bool normal);
};

struct PhotoTextureDraw {
    using View = Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>;
    using PixelShaders = std::array<Microsoft::WRL::ComPtr<ID3D11PixelShader>, 2>;
    PixelShaders ps;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> survey;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> opaqueDSV;
    View opaqueDepth;
    View lookup;
    std::vector<View> banks;
    UINT loaded{}, requested{};
    void Bind(ID3D11DeviceContext* ctx) const;
    void Unbind(ID3D11DeviceContext* ctx) const;
    void Compile(ID3D11Device* device, const std::filesystem::path& shaders, bool gather);
};

struct PhotoSurvey {
    PhotoTextureDraw draw;
    Microsoft::WRL::ComPtr<ID3D11Buffer> requests, readback;
    void Prepare(ID3D11Device* device, const std::filesystem::path& shaders);
    void Clear(ID3D11DeviceContext* ctx, UINT width, UINT height);
    PhotoDemand Read(ID3D11DeviceContext* ctx) const;
};

struct PhotoSources {
    PhotoTextureDraw draw;
    UINT requested{}, loaded{}, normals{}, fullChains{}, unsupported{};
    std::uint64_t originalBytes{}, readBytes{}, payloadBytes{};
    std::vector<std::string> report;

    // Only the device is used here. No immediate context, game objects or
    // UI state cross over to the loader. A failed job never changes the SATL.
    void Build(ID3D11Device* device, const std::filesystem::path& shaders, const PhotoCatalog& catalog,
               const PhotoDemand& demand, const world::VirtualFileSystem& vfs, std::uint64_t budget,
               std::stop_token stop = {});
};
} // namespace snan::viewer
