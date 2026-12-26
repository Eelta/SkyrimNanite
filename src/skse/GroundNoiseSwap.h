#pragma once
#include <RE/Skyrim.h>
#include <d3d11.h>
#include <filesystem>
#include <wrl/client.h>

namespace snan::skse {
// The game darkens its coarse distant ground with textures\terrain\noise.dds. Where a mod's noise does
// that too much, the build contains an evened out copy, and this hands it to the game in memory. No file
// of the player's mods is replaced. Render thread only, between frames.
class GroundNoiseSwap {
    template <class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    std::filesystem::path file_;
    Ptr<ID3D11Device> device_;
    Ptr<ID3D11ShaderResourceView> even_, original_;
    RE::NiPointer<RE::NiSourceTexture> noise_;
    bool failed_{};
    void Restore();

  public:
    void SetFile(std::filesystem::path file) { file_ = std::move(file); }
    bool Available() const { return !file_.empty() && !failed_; }
    bool Active() const { return original_ != nullptr; }
    void Update(ID3D11Device* device, RE::NiNode* land, bool wanted);
    void Shutdown();
};
} // namespace snan::skse
