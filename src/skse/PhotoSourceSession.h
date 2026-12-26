#pragma once
#include "PhotoControls.h"
#include "viewer/D3D11NaniteRenderer.h"
#include "viewer/PhotoTextures.h"
#include <memory>
#include <thread>

namespace snan::skse::photo {
// Owned by the render thread. Each loader owns its device and input data.
// A retired load cannot publish into a new exterior, camera or save.
class SourceSession {
  public:
    void Reset() noexcept;
    void Shutdown();
    [[nodiscard]] TextureStatus Status() const noexcept { return status_; }
    void BeforeDraw(viewer::ExternalRenderParams& p, ID3D11DeviceContext* context, bool requested,
                    const std::filesystem::path& shaders, std::span<const std::uint32_t> conditions) noexcept;
    void AfterDraw(const viewer::ExternalRenderParams& p, ID3D11DeviceContext* context,
                   std::shared_ptr<const viewer::PhotoCatalog> catalog, const std::filesystem::path& dataDir,
                   const std::filesystem::path& cache, unsigned world, const std::vector<std::string>& full,
                   const std::vector<std::string>& light) noexcept;
  private:
    struct Job;
    bool SameView(const viewer::ExternalRenderParams& p, std::span<const std::uint32_t> conditions) const noexcept;
    void Fail(const char* message) noexcept;
    TextureStatus status_{};
    DirectX::XMFLOAT3 eye_{};
    DirectX::XMFLOAT4X4 projection_{};
    unsigned width_{}, height_{};
    bool surveyedNativeDetail_{};
    std::vector<std::uint32_t> cells_, conditions_;
    std::unique_ptr<viewer::PhotoSurvey> survey_;
    viewer::PhotoTextureDraw::PixelShaders sourceShaders_;
    std::shared_ptr<Job> job_;
    std::jthread worker_;
};
} // namespace snan::skse::photo
