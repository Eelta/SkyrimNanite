#pragma once

#include "core/SnanFormat.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace snan::viewer
{
    // A distance-independent approximation of occlusion within one crown.
    // Only the finest leaf cluster metadata is needed, even for streamed assets.
    struct TreeCanopy
    {
        float center[3]{};
        float inverse[3]{};
        float density{};

        [[nodiscard]] static TreeCanopy Measure(const SnanAsset& asset) noexcept
        {
            constexpr auto leaf = kMaterialFlagAlphaTest | kMaterialFlagDoubleSided | kMaterialFlagFoliage;
            constexpr float lim = std::numeric_limits<float>::max();
            float lo[3] = {lim, lim, lim}, hi[3] = {-lim, -lim, -lim};
            std::uint32_t triangles = 0;
            for (const auto& c : asset.clusters) {
                const auto material = UnpackClusterMaterial(c.packedMeta);
                if (c.refinedGroup >= 0 || material >= asset.materials.size() ||
                    (asset.materials[material].flags & (leaf | kMaterialFlagAlphaBlend)) != leaf)
                    continue;
                triangles = std::min(2048u, triangles + UnpackClusterTriangleCount(c.packedCounts));
                for (int i = 0; i < 3; ++i) {
                    if (!std::isfinite(c.aabbMin[i]) || !std::isfinite(c.aabbMax[i]) || c.aabbMin[i] > c.aabbMax[i])
                        return {};
                    lo[i] = std::min(lo[i], c.aabbMin[i]);
                    hi[i] = std::max(hi[i], c.aabbMax[i]);
                }
            }
            if (!triangles) return {};
            TreeCanopy result;
            for (int i = 0; i < 3; ++i) {
                const float extent = (hi[i] - lo[i]) * 0.5f;
                result.center[i] = (hi[i] + lo[i]) * 0.5f;
                if (!(std::isfinite(result.center[i]) && extent > 0.25f && extent <= 16384.f)) return {};
                result.inverse[i] = 1.f / extent;
            }
            // Low shrubs and sparsely modeled branches transmit more light.
            result.density = std::min(1.f, (hi[2] - lo[2]) / 512.f) * (triangles / 2048.f);
            return result;
        }

        // GPU-only crown XYZ and density, four bits each. Preserve tangent
        // handedness and baked AO in the low half at every LOD.
        [[nodiscard]] std::uint32_t Encode(float x, float y, float z, std::uint32_t aux) const noexcept
        {
            if (!(density > 0.f) || !std::isfinite(density) ||
                !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z))
                return aux & 0xffffu;
            const auto coordinate = [this](float value, int axis) {
                const float q = std::clamp((value - center[axis]) * inverse[axis], -1.f, 1.f);
                return static_cast<std::uint32_t>((q * 0.5f + 0.5f) * 15.f + 0.5f) & 15u;
            };
            const auto ex = coordinate(x, 0), ey = coordinate(y, 1), ez = coordinate(z, 2);
            const auto ed = static_cast<std::uint32_t>(std::clamp(density, 0.f, 1.f) * 15.f + 0.5f) & 15u;
            return (aux & 0xffffu) | ((ex | (ey << 4) | (ez << 8) | (ed << 12)) << 16);
        }
    };
}
