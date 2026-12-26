#pragma once
#include "core/ShadowBatchFormat.h"
#include <DirectXPackedVector.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <span>

struct ID3D11Device;
struct ID3D11DeviceContext;
namespace RE {
class TESObjectCELL;
class TESWorldSpace;
class BSGeometry;
} // namespace RE

namespace snan::skse {
namespace shadow {

enum class Base { Other, Static, Collection, Tree };
struct ReferenceEligibility {
    Base base{};
    bool reference{}, actor{}, dynamic{}, disabled{}, deleted{}, destroyed{}, pendingDelete{}, unsafeExtra{};
    bool Allows(bool trees) const {
        return reference && !actor && !dynamic && !disabled && !deleted && !destroyed && !pendingDelete &&
               !unsafeExtra && (base == Base::Static || base == Base::Collection || (trees && base == Base::Tree));
    }
};
enum class Collision { None, Fixed, UnverifiedOrMoving };
inline bool AllowsBranch(bool culled, bool controlled, bool switchNode, Collision collision) {
    return !culled && !controlled && !switchNode && collision != Collision::UnverifiedOrMoving;
}
struct ShapeEligibility {
    bool staticTriangles{}, lighting{}, castsShadow{}, unsupportedFlags{}, blend{}, test{};
    bool Allows(bool alphaTest) const {
        return staticTriangles && lighting && castsShadow && !unsupportedFlags && (!blend || test) &&
               (!test || alphaTest);
    }
};
struct Transform {
    std::array<float, 3> translate{};
    std::array<float, 9> rotate{};
    float scale{1};
};
inline bool Matches(const Transform& a, const Transform& b) {
    auto close = [](float x, float y) { return std::abs(x - y) <= 1e-3f; };
    return close(a.scale, b.scale) && std::equal(a.translate.begin(), a.translate.end(), b.translate.begin(), close) &&
           std::equal(a.rotate.begin(), a.rotate.end(), b.rotate.begin(), close);
}
struct Registration {
    Transform baked;
    std::uint32_t instanceIndex{};
    bool evicted{};
    bool TrySuppress(bool live, const Transform& current, std::uint32_t& evictedIndex) {
        evictedIndex = UINT32_MAX;
        if (evicted)
            return false;
        if (live && Matches(baked, current))
            return true;
        evicted = true;
        evictedIndex = instanceIndex;
        return false;
    }
};

// NiPlane uses dot(normal, point) - constant for signed distance on its positive side.
// Normalize all four coefficients so a world-space sphere radius can be compared directly.
inline bool WorldPlane(float x, float y, float z, float constant, DirectX::XMFLOAT4& plane) {
    const float len = std::hypot(x, y, z);
    if (!(len > 0.f) || !std::isfinite(len) || !std::isfinite(constant))
        return false;
    plane = {x / len, y / len, z / len, -constant / len};
    return std::isfinite(plane.w);
}

inline float ReadHalf(const std::byte* src) {
    std::uint16_t bits;
    std::memcpy(&bits, src, sizeof(bits));
    return DirectX::PackedVector::XMConvertHalfToFloat(bits);
}
inline bool DecodeVertex(std::span<const std::byte> src, unsigned pos, bool full, bool hasUV, unsigned uv,
                         ShadowVertex& out) {
    const unsigned bytes = full ? 12u : 8u;
    if (pos > src.size() || bytes > src.size() - pos || (hasUV && (uv > src.size() || 4 > src.size() - uv)))
        return false;
    const auto* p = src.data() + pos;
    if (full) {
        std::array<float, 3> xyz;
        std::memcpy(xyz.data(), p, sizeof(xyz));
        out = {xyz[0], xyz[1], xyz[2]};
    } else
        out = {ReadHalf(p), ReadHalf(p + 2), ReadHalf(p + 4)};
    if (hasUV) {
        out.u = ReadHalf(src.data() + uv);
        out.v = ReadHalf(src.data() + uv + 2);
    }
    return std::isfinite(out.x) && std::isfinite(out.y) && std::isfinite(out.z) && std::isfinite(out.u) &&
           std::isfinite(out.v);
}
inline ShadowInstanceData MakeInstance(const Transform& t, const std::array<float, 4>& sphere) {
    ShadowInstanceData instance;
    auto row = [&](unsigned i, std::array<float, 4>& r) {
        for (unsigned j = 0; j < 3; ++j)
            r[j] = t.rotate[3 * i + j] * t.scale;
        r[3] = t.translate[i];
        instance.worldSphere[i] = r[0] * sphere[0] + r[1] * sphere[1] + r[2] * sphere[2] + r[3];
    };
    row(0, instance.worldRow0);
    row(1, instance.worldRow1);
    row(2, instance.worldRow2);
    instance.worldSphere[3] = std::abs(t.scale) * sphere[3];
    return instance;
}

inline bool KeepExteriorWarm(bool hadExterior, bool hasWorld, bool interior, bool mainMenu, bool loading,
                             unsigned& nullFrames) {
    if (!hadExterior || hasWorld || interior || mainMenu || loading) {
        nullFrames = 0;
        return hadExterior && !hasWorld && !interior && !mainMenu && loading;
    }
    nullFrames = std::min(nullFrames + 1, 120u);
    return nullFrames < 120;
}
} // namespace shadow

class IRuntimeNaniteBackend;
class ActiveStaticShadowRegistry {
  public:
    ActiveStaticShadowRegistry();
    ~ActiveStaticShadowRegistry();
    void RebuildFromActiveGrid(ID3D11Device*, ID3D11DeviceContext*, RE::TESWorldSpace*, bool includeTrees,
                               bool includeAlphaTest, std::vector<ShadowMeshData>&, std::vector<ShadowInstanceData>&,
                               const IRuntimeNaniteBackend* atlas = nullptr);
    void RebuildFromActiveScene(ID3D11Device*, ID3D11DeviceContext*, RE::TESWorldSpace*, RE::TESObjectCELL* interiorCell,
                                bool includeTrees, bool includeAlphaTest, std::vector<ShadowMeshData>&,
                                std::vector<ShadowInstanceData>&, const IRuntimeNaniteBackend* atlas = nullptr);
    bool TrySuppress(const RE::BSGeometry*, std::uint32_t& outEvictedInstanceIndex,
                     std::uint32_t* outSuppressedInstanceIndex = nullptr);
    void Clear();

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace snan::skse
