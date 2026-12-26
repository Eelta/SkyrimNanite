#pragma once
#include "viewer/D3D11NaniteRenderer.h"

namespace snan::viewer {
// Private workstation diagnostics. Replay files contain no addresses, game objects or color data.
struct ReplayFrame {
    ExternalRenderParams params;
    std::uint32_t world{};
    float grassDistance{};
    DXGI_FORMAT depthFormat{};
    std::vector<std::uint32_t> cellMask;
    std::vector<std::uint32_t> depth;
};

void SaveReplay(const std::filesystem::path& file, const ReplayFrame& view);
ReplayFrame ReadReplay(const std::filesystem::path& file);
void CaptureReplay(const std::filesystem::path& file, ID3D11DeviceContext& context,
                   const ExternalRenderParams& params, std::uint32_t world, float grassDistance);
// Independently opt-in, raw HDR reference for same-camera material comparisons.
void CaptureSceneColor(const std::filesystem::path& file, ID3D11DeviceContext& context,
                       const ExternalRenderParams& params);
} // namespace snan::viewer
