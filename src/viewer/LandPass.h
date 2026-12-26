#pragma once

#include "viewer/TerrainLighting.h"
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>

namespace snan::viewer {
// Native terrain and BTR remain enabled. Only replacement fragments that
// survive the regular scene depth test contribute to the main pass.
class LandPass {
public:
    static std::unique_ptr<LandPass> Load(ID3D11Device* device, const std::filesystem::path& shaderDir,
                                         const std::filesystem::path& worldDir, std::uint32_t worldId,
                                         std::uint64_t loadOrderHash, bool standalone = false);
    ~LandPass();
    // Optional six normalized world-space planes, positive on the inside.
    void Draw(ID3D11DeviceContext* context, ID3D11RenderTargetView* const* rtvs, std::uint32_t rtvCount,
              ID3D11DepthStencilView* dsv, ID3D11DepthStencilState* depthState,
              const D3D11_VIEWPORT& viewport, ID3D11Buffer* frameCb, const DirectX::XMFLOAT3& cameraPos,
              const TerrainLighting::Binding& terrain, std::span<const std::uint32_t> cells,
              const DirectX::XMFLOAT4* frustum = nullptr) noexcept;

private:
    LandPass();
    struct State;
    std::unique_ptr<State> state_;
};
} // namespace snan::viewer
