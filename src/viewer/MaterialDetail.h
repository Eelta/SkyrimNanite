#pragma once

#include "core/Quantization.h"
#include "pipeline/DistantTextureAtlas.h"
#include <algorithm>
#include <cmath>

namespace snan::viewer
{
    // The SATL normal baker generates mipmaps before the GPU upload discards alpha.
    // Use the last mip as a scalar approximation to Skyrim's normal-map specular mask.
    // This stays valid even when the GPU texture is repacked as BC1.
    inline float NormalMaskMean(const pipeline::SnanTextureAtlas& atlas, std::uint32_t slice) noexcept
    {
        using pipeline::AtlasFormat;
        if (atlas.kind != pipeline::AtlasKind::Normal || !slice || slice >= atlas.paths.size() ||
            !atlas.sliceSize || atlas.sliceSize > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            atlas.format > AtlasFormat::BC3)
            return 0.f;
        const bool bc3 = atlas.format == AtlasFormat::BC3;
        std::size_t stride = 0;
        for (std::size_t s = atlas.sliceSize; s; s >>= 1u) {
            const std::size_t blocks = (s + 3) / 4;
            stride += bc3 ? 16 * blocks * blocks : 4 * s * s;
        }
        if (atlas.pixels.size() != stride * atlas.paths.size()) return 0.f;
        const auto* end = atlas.pixels.data() + (std::size_t(slice) + 1) * stride;
        if (!bc3) return end[-1] / 255.f;
        // Decode the first texel of the final BC3 block, including both DXT5 ramps.
        const float a = end[-16] / 255.f, b = end[-15] / 255.f;
        const unsigned index = end[-14] & 7u;
        if (index < 2) return index ? b : a;
        if (a <= b && index >= 6) return index == 7 ? 1.f : 0.f;
        return std::lerp(a, b, float(index - 1) / (a > b ? 7.f : 5.f));
    }

    inline std::uint32_t PackSurfaceHighlight(float strength, float gloss, float mask) noexcept
    {
        if (!std::isfinite(strength) || !std::isfinite(gloss) || !std::isfinite(mask) ||
            strength <= 0 || gloss <= 0 || mask <= 0 || mask > 1)
            return 0;
        // Bound the peak and the sharpest lobe on subpixel, minified surfaces.
        return PackHalf2(std::min(4.f, strength * mask), std::clamp(gloss, 1.f, 128.f));
    }
}
