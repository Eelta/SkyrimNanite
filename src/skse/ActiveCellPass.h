#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <d3d11.h>

namespace snan::skse::activecell {
// AE 1.6.1170, static triangle-list renderer. The final six bytes load
// the context's vtable and call slot 12. The replacement must do both.
inline constexpr unsigned submitId = 77263;
inline constexpr unsigned submitOffset = 0xCE;
inline constexpr std::array<std::uint8_t, 15> submitSequence{
    0x8D, 0x14, 0x7F, 0x45, 0x33, 0xC9, 0x44, 0x8B, 0xC6,
    0x48, 0x8B, 0x01, 0xFF, 0x50, 0x60};
inline constexpr bool SupportsSubmission(unsigned major, unsigned minor, unsigned patch, unsigned build,
                                         const std::array<std::uint8_t, submitSequence.size()>& bytes) noexcept {
    return major == 1 && minor == 6 && patch == 1170 && build == 0 && bytes == submitSequence;
}

// A render-mode name alone also admits UI, cubemaps, auxiliary views and
// the depth prepass. Validate the actual output merger at the API draw.
struct Outputs {
    std::array<DXGI_FORMAT, 8> format{};
    DXGI_FORMAT depth{};
    D3D11_VIEWPORT viewport{};
    unsigned width{}, height{};
    bool sameTargets{}, mainDepth{}, singleSample{}, writesColor{}, testDepth{};
    D3D11_COMPARISON_FUNC compare{};

    bool Opaque() const noexcept {
        if (!sameTargets || !mainDepth || !singleSample || !writesColor || !testDepth ||
            !(viewport.TopLeftX == 0 && viewport.TopLeftY == 0 && viewport.Width >= 1 &&
              viewport.Height >= 1 && viewport.Width <= float(width) && viewport.Height <= float(height) &&
              viewport.MinDepth == 0 && viewport.MaxDepth > 0 && viewport.MaxDepth <= 1)) return false;
        if (depth != DXGI_FORMAT_D32_FLOAT && depth != DXGI_FORMAT_D32_FLOAT_S8X24_UINT &&
            depth != DXGI_FORMAT_D24_UNORM_S8_UINT) return false;
        if (compare != D3D11_COMPARISON_EQUAL && compare != D3D11_COMPARISON_GREATER_EQUAL &&
            compare != D3D11_COMPARISON_LESS_EQUAL && compare != D3D11_COMPARISON_GREATER &&
            compare != D3D11_COMPARISON_LESS) return false;
        return (format[0] == DXGI_FORMAT_R16G16B16A16_FLOAT || format[0] == DXGI_FORMAT_R11G11B10_FLOAT) &&
               format[1] == DXGI_FORMAT_R16G16_FLOAT &&
               format[2] == DXGI_FORMAT_R10G10B10A2_UNORM && format[3] == DXGI_FORMAT_R10G10B10A2_UNORM &&
               format[4] == DXGI_FORMAT_R11G11B10_FLOAT && format[5] == DXGI_FORMAT_R11G11B10_FLOAT &&
               format[6] == DXGI_FORMAT_R11G11B10_FLOAT && format[7] == DXGI_FORMAT_R16_UNORM;
    }
};

// Equality of resource identities is a necessary condition only. Per-object
// constants, geometry and light lists generally still differ. Never batch
// draws on the strength of this diagnostic.
struct MaterialKey {
    std::uintptr_t vs{}, ps{}, layout{}, material{}, blend{}, depth{}, raster{};
    std::uintptr_t vb{}, ib{};
    std::uint32_t technique{}, stencil{}, sampleMask{};
    std::array<float, 4> blendFactor{};
    std::array<std::uintptr_t, 128> textures{}, vsTextures{};
    std::array<std::uintptr_t, 16> samplers{}, vsSamplers{};

    bool SameBindings(const MaterialKey& b) const noexcept {
        return vs == b.vs && ps == b.ps && layout == b.layout && technique == b.technique &&
               blend == b.blend && depth == b.depth && raster == b.raster && stencil == b.stencil &&
               sampleMask == b.sampleMask && blendFactor == b.blendFactor &&
               textures == b.textures && samplers == b.samplers &&
               vsTextures == b.vsTextures && vsSamplers == b.vsSamplers;
    }
};

struct Opportunities {
    static constexpr unsigned window = 16;
    std::uint32_t eligible{}, adjacent{}, nearby{}, sameMaterialAdjacent{}, sameMaterialNearby{};
    std::uint32_t sameMeshAdjacent{}, sameMeshNearby{};
    std::uint64_t triangles{};
    void Add(const MaterialKey& key, std::uint64_t sequence, unsigned count) noexcept {
        ++eligible;
        triangles += count;
        bool close = false, shared = false, instanced = false;
        for (const auto& prior : recent) {
            if (!prior.sequence || sequence <= prior.sequence || sequence - prior.sequence > window ||
                !key.SameBindings(prior.key)) continue;
            close = true;
            const bool material = key.material && key.material == prior.key.material;
            const bool mesh = material && key.vb && key.ib && key.vb == prior.key.vb && key.ib == prior.key.ib;
            shared |= material;
            instanced |= mesh;
            if (sequence - prior.sequence == 1) {
                ++adjacent;
                sameMaterialAdjacent += material;
                sameMeshAdjacent += mesh;
            }
        }
        nearby += close;
        sameMaterialNearby += shared;
        sameMeshNearby += instanced;
        recent[sequence % window] = {key, sequence};
    }
private:
    struct Entry { MaterialKey key; std::uint64_t sequence{}; };
    std::array<Entry, window> recent{};
};
} // namespace snan::skse::activecell
