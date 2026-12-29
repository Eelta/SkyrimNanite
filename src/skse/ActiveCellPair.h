#pragma once

#include "ActiveCellBindings.h"
#include "core/StaticMeshCut.h"
#include <cstring>
#include <filesystem>
#include <span>
#include <vector>

namespace snan::skse::activecell {
struct LiveSurface;
struct Submission {
    ID3D11Buffer* buffer{};
    UINT count{}, start{};
    INT base{};
    UINT offset{};
};

// One-shot verification only. Reserve storage on the qualification frame,
// snapshot the actual inputs immediately before the live EQUAL draw.
struct BeforeColor {
    // Store only the measured color rectangle. D32S8 copies are full-sized.
    std::array<ComPtr<ID3D11Texture2D>, 9> original;
    UINT width{}, height{};
    bool ready{};
    bool Reserve(ID3D11DeviceContext& ctx, const Bindings& live);
    void Capture(ID3D11DeviceContext& ctx, const Bindings& live) noexcept;
};

// One diagnostic shape, valid only between its depth and color submissions
// in the same frame. Each private surface starts from clear reverse depth.
struct PairedDepth {
    ComPtr<ID3D11Resource> primary;
    std::array<ComPtr<ID3D11Texture2D>, 2> surface;
    D3D11_VIEWPORT viewport{};
    bool Capture(ID3D11DeviceContext& ctx, const Bindings& depth,
                 const Submission& native, const Submission& cut);
    bool Compatible(const Bindings& color) const;
    // Explicit one-shot diagnostics only. Recheck coverage before passing
    // either private cut to live depth, even under a different TAA jitter.
    bool SameCoverage(ID3D11DeviceContext& ctx, bool exactDepth) const;
    static bool SameCoverage(std::span<const std::byte> a, std::span<const std::byte> b,
                             bool exactDepth = false) noexcept {
        if (a.empty() || a.size() != b.size() || a.size() % 8) return false;
        bool any = false;
        for (std::size_t i = 0; i < a.size(); i += 8) {
            float x{}, y{};
            std::memcpy(&x, a.data() + i, sizeof(x));
            std::memcpy(&y, b.data() + i, sizeof(y));
            if (!(x >= 0 && x <= 1 && y >= 0 && y <= 1) || (x == 0) != (y == 0) ||
                a[i + 4] != std::byte{} || b[i + 4] != std::byte{}) return false;
            // The exact-leaf experiment also requires identical D32
            // bits. The high three bytes of D32S8 are undefined padding.
            if (exactDepth && std::memcmp(a.data() + i, b.data() + i, 4)) return false;
            any |= x > 0;
        }
        return any;
    }
};

// Capture-only diagnostic. Two private draws start from the same live depth
// and use the same shaders and immutable inputs. Two additional private draws
// measure depth independently without the native EQUAL prepass masking errors.
struct Pair {
    UINT width{}, height{};
    std::array<UINT, 8> changed{};
    UINT depth{}, stencil{}, isolatedDepth{}, visibleDepth{};
    bool translated{};
    std::array<UINT, 2> surfaceMismatch{};
    // ACG4 and later include the mirrored viewport bias in zScale. Device depth is zScale + zOffset / W.
    float zScale{}, zOffset{};
    struct Image {
        std::vector<std::byte> rgba, z;
        std::vector<std::byte> prepass;
        // ACG5 only. Retain the packed linear R11G11B10_FLOAT material output.
        std::vector<std::byte> specular;
        UINT mismatch{}, holes{}, extra{};
    };
    std::array<Image, 2> images;
    bool HasSpecular() const noexcept { return !images[0].specular.empty() || !images[1].specular.empty(); }
    bool Write(const std::filesystem::path& path) const;
};
bool Compare(ID3D11DeviceContext& ctx, const Bindings& live, const Submission& a, const Submission& b, Pair& pair,
             const PairedDepth* depth = nullptr, LiveSurface* submitted = nullptr,
             const BeforeColor* before = nullptr, bool retainSpecular = false);
bool ReadCurrentDepth(ID3D11DeviceContext& ctx, const Bindings& live, active::DepthPyramid& pyramid);
} // namespace snan::skse::activecell
