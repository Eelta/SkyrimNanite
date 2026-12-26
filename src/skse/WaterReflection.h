#pragma once

#include <d3d11.h>
#include <DirectXMath.h>
#include <array>
#include <cmath>
#include <cstdint>

namespace snan::skse::water {

// Mirrors RE::TESWaterReflections::Flags (verified by static_assert in SkyrimHookLayer.cpp).
inline constexpr std::uint16_t kFlagStaticCubemap = 1u << 1;
inline constexpr std::uint16_t kFlagDynamicCubemap = 1u << 2;
inline constexpr std::uint16_t kFlagInterior = 1u << 3;
inline constexpr std::uint16_t kFlagDontUpdate = 1u << 11;
inline constexpr std::uint16_t kFlagWorldOrigin = 1u << 12;

// Normalizes a world-space plane equation `dot(n, x) + w = 0`.
// Rejects non-finite components and degenerate zero-length normals.
inline bool NormalizeClipPlane(const DirectX::XMFLOAT4& in, DirectX::XMFLOAT4& out) noexcept {
    if (!(std::isfinite(in.x) && std::isfinite(in.y) && std::isfinite(in.z) && std::isfinite(in.w)))
        return false;
    const double lenSq = static_cast<double>(in.x) * in.x + static_cast<double>(in.y) * in.y +
                         static_cast<double>(in.z) * in.z;
    if (!(lenSq > 1e-8) || !std::isfinite(lenSq))
        return false;
    const double invLen = 1.0 / std::sqrt(lenSq);
    const DirectX::XMFLOAT4 norm{
        static_cast<float>(in.x * invLen),
        static_cast<float>(in.y * invLen),
        static_cast<float>(in.z * invLen),
        static_cast<float>(in.w * invLen),
    };
    if (!(std::isfinite(norm.x) && std::isfinite(norm.y) && std::isfinite(norm.z) && std::isfinite(norm.w)))
        return false;
    out = norm;
    return true;
}

enum class ReflectionKind : std::uint8_t {
    Planar,
    Cubemap,
    Skip,
};

struct ReflectionClassification {
    ReflectionKind kind{ReflectionKind::Planar};
    bool hasClipPlane{};
    bool invalidPlane{};
    DirectX::XMFLOAT4 clipPlane{};
};

// Classifies a matched TESWaterReflections pass from its flags, NetImmerse NiPlane
// (`dot(normal, x) == constant`), and RendererShadowState cubemap binding.
inline ReflectionClassification ClassifyReflection(std::uint16_t flags, const DirectX::XMFLOAT3& planeNormal,
                                                   float planeConstant, bool hasCubeMapRenderTarget) noexcept {
    if ((flags & (kFlagInterior | kFlagDontUpdate)) != 0u)
        return {ReflectionKind::Skip, false, false, {}};
    if ((flags & (kFlagStaticCubemap | kFlagDynamicCubemap)) != 0u || hasCubeMapRenderTarget)
        return {ReflectionKind::Cubemap, false, false, {}};
    DirectX::XMFLOAT4 normalized{};
    if (!NormalizeClipPlane({planeNormal.x, planeNormal.y, planeNormal.z, -planeConstant}, normalized))
        return {ReflectionKind::Planar, false, true, {}};
    return {ReflectionKind::Planar, true, false, normalized};
}

inline bool IsFiniteFloat3(const DirectX::XMFLOAT3& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

inline bool IsFiniteMatrix(const DirectX::XMFLOAT4X4& m) noexcept {
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            if (!std::isfinite(m.m[r][c]))
                return false;
    return true;
}

inline bool ValidateReflectionCamera(const DirectX::XMFLOAT4X4& viewProj, const DirectX::XMFLOAT3& posAdjust,
                                     const DirectX::XMFLOAT3& prevPosAdjust) noexcept {
    if (!IsFiniteMatrix(viewProj) || !IsFiniteFloat3(posAdjust) || !IsFiniteFloat3(prevPosAdjust))
        return false;
    const float det = DirectX::XMVectorGetX(DirectX::XMMatrixDeterminant(DirectX::XMLoadFloat4x4(&viewProj)));
    return std::isfinite(det) && std::abs(det) > 0.0f;
}

struct ReflectionViewportResult {
    bool valid{};
    bool synthesized{};
    D3D11_VIEWPORT viewport{};
};

// Resolves a valid viewport for a water-reflection pass:
//   1. Bound D3D11 viewport (validated finite, non-empty, within RT bounds when known).
//   2. RendererShadowState::viewPort dimensions (if valid and within RT bounds).
//   3. Full bound reflection RT dimensions.
inline ReflectionViewportResult ResolveReflectionViewport(UINT boundCount, const D3D11_VIEWPORT& bound,
                                                          float shadowWidth, float shadowHeight,
                                                          UINT rtWidth, UINT rtHeight) noexcept {
    const auto fitsRt = [&](float x, float y, float w, float h) noexcept {
        if (rtWidth == 0u || rtHeight == 0u)
            return true;
        return x + w <= static_cast<float>(rtWidth) && y + h <= static_cast<float>(rtHeight);
    };
    if (boundCount > 0u &&
        std::isfinite(bound.TopLeftX) && std::isfinite(bound.TopLeftY) &&
        std::isfinite(bound.Width) && std::isfinite(bound.Height) &&
        std::isfinite(bound.MinDepth) && std::isfinite(bound.MaxDepth) &&
        bound.TopLeftX >= 0.0f && bound.TopLeftY >= 0.0f &&
        bound.Width >= 1.0f && bound.Height >= 1.0f &&
        bound.MinDepth >= 0.0f && bound.MaxDepth <= 1.0f && bound.MinDepth <= bound.MaxDepth &&
        fitsRt(bound.TopLeftX, bound.TopLeftY, bound.Width, bound.Height)) {
        return {true, false, bound};
    }
    if (std::isfinite(shadowWidth) && std::isfinite(shadowHeight) &&
        shadowWidth >= 1.0f && shadowHeight >= 1.0f &&
        fitsRt(0.0f, 0.0f, shadowWidth, shadowHeight)) {
        return {true, true, {0.0f, 0.0f, shadowWidth, shadowHeight, 0.0f, 1.0f}};
    }
    if (rtWidth >= 1u && rtHeight >= 1u) {
        return {true, true, {0.0f, 0.0f, static_cast<float>(rtWidth), static_cast<float>(rtHeight), 0.0f, 1.0f}};
    }
    return {};
}

struct ReflectionTargetDesc {
    UINT width{};
    UINT height{};
    UINT sampleCount{1};
    bool readOnlyDepth{};
};

// Rejects missing RTVs, reflections accidentally bound to kMAIN, read-only DSVs,
// and mismatched RTV/DSV dimensions or MSAA sample counts.
inline bool AreReflectionTargetsCompatible(bool hasRtv, bool rtvIsMain, const ReflectionTargetDesc& rtv,
                                           bool hasDsv, const ReflectionTargetDesc& dsv) noexcept {
    if (!hasRtv || rtvIsMain || rtv.width == 0u || rtv.height == 0u)
        return false;
    if (!hasDsv)
        return true;
    return !dsv.readOnlyDepth && dsv.width == rtv.width && dsv.height == rtv.height &&
           dsv.sampleCount == rtv.sampleCount;
}

// Gates vanilla .bto/.btt suppression in kWaterReflectionPass so broken/skipped reflection
// passes fail back to vanilla reflection LOD instead of leaving blank water reflections.
struct ReflectionSuppressionGate {
    static constexpr unsigned kFailureThreshold = 3u;
    unsigned consecutiveFailures{};

    void Reset() noexcept { consecutiveFailures = 0u; }

    void OnReflectionResult(bool succeeded) noexcept {
        if (succeeded)
            consecutiveFailures = 0u;
        else if (consecutiveFailures < kFailureThreshold)
            ++consecutiveFailures;
    }

    bool ShouldSuppress(bool enabled, bool enableWaterReflections, bool mainSuppressed,
                        bool loadingMenu, bool resetPending, bool parentLoadPending) const noexcept {
        return enabled && enableWaterReflections && mainSuppressed && !loadingMenu && !resetPending &&
               !parentLoadPending && consecutiveFailures < kFailureThreshold;
    }
};

// Follows TESWorldSpace::parentWorld while ParentUseFlag::kUseWaterData is set,
// guarded against cycles so child worldspaces inherit their parent's LOD water plane.
template <class World, class GetParent, class InheritsWater>
const World* ResolveWaterOwnerWorld(const World* world, GetParent&& getParent, InheritsWater&& inheritsWater) noexcept {
    if (!world)
        return nullptr;
    constexpr std::size_t kMaxDepth = 8u;
    std::array<const World*, kMaxDepth> visited{};
    std::size_t count = 0u;
    const World* cur = world;
    while (cur && inheritsWater(*cur)) {
        if (count >= kMaxDepth)
            break;
        visited[count++] = cur;
        const World* parent = getParent(*cur);
        if (!parent)
            break;
        bool cycle = false;
        for (std::size_t i = 0; i < count; ++i) {
            if (visited[i] == parent) {
                cycle = true;
                break;
            }
        }
        if (cycle)
            break;
        cur = parent;
    }
    return cur;
}

} // namespace snan::skse::water
