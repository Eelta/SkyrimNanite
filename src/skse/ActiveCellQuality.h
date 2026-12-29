#pragma once

#include "ActiveCellPair.h"
#include "core/Quantization.h"
#include <cmath>
#include <cstring>

namespace snan::skse::activecell {
// Only a homogeneous X/Y shift along W can be temporal jitter. Testing
// the focal length alone would also allow a different in-plane rotation.
inline bool SameCamera(const active::View& a, const active::View& b) noexcept {
    if (a.eye != b.eye || a.forward != b.forward || a.z != b.z || a.maxDepth != b.maxDepth ||
        a.width != b.width || a.height != b.height || a.pad != b.pad ||
        !(a.width > 0 && a.height > 0 && std::abs(a.projection - b.projection) <= 1.f / 256)) return false;
    const auto& w = a.forward;
    const auto shift = [&](const active::Plane& u, const active::Plane& v, float extent) {
        // Project gives a unit W direction. Differences orthogonal to W
        // must be smaller than one raster subpixel. Allow equivalent
        // roundoff in the constant term for distant model origins.
        const float scale = extent * .5f;
        const float delta = scale * ((u[0] - v[0]) * w[0] + (u[1] - v[1]) * w[1] + (u[2] - v[2]) * w[2]);
        if (!(std::abs(delta) <= 1.f + 1.f / 256)) return false;
        for (unsigned i = 0; i < 4; ++i) {
            const float tolerance = (i == 3 ? 1.f + std::abs(w[3]) : 1.f) / 256;
            if (!(std::abs(scale * (u[i] - v[i]) - delta * w[i]) <= tolerance)) return false;
        }
        return true;
    };
    return shift(a.x, b.x, a.width) && shift(a.y, b.y, a.height);
}

// This gate is for the one-shot October AIO experiment with Linear
// Lighting off. A low tight MAE can hide a large change in silhouette.
struct Quality {
    unsigned pixels{}, shared{}, tight{};
    double tightMae{}, overlapMae{}, unionMae{};

    bool sameSurface{};
    double tightWithSpecular{}, overlapWithSpecular{}, unionWithSpecular{};

    // R11G11B10_FLOAT and binary16 have the same exponent bias. Shift
    // only the mantissa precision, preserving subnormals and exponent 31.
    static double Direct(std::uint32_t word, unsigned channel) noexcept {
        const auto bits = channel == 2 ? (word >> 22) << 5 : ((word >> (11 * channel)) & 0x7ffu) << 4;
        return HalfToFloat(static_cast<std::uint16_t>(bits));
    }

    bool Accept(bool exactCoverage = false, bool exactSurface = false) const noexcept {
        if (exactSurface && (!sameSurface || shared != pixels || tight != pixels ||
                            tightMae != 0 || overlapMae != 0 || unionMae != 0 ||
                            tightWithSpecular != 0 || overlapWithSpecular != 0 || unionWithSpecular != 0)) return false;
        return pixels && shared && tight && (!exactCoverage || shared == pixels) &&
               200ull * shared >= 199ull * pixels &&
               10ull * tight >= 9ull * shared && tightMae < .05 && overlapMae < .05 && unionMae < .05 &&
               tightWithSpecular < .05 && overlapWithSpecular < .05 && unionWithSpecular < .05;
    }

    bool Measure(const Pair& pair) noexcept {
        *this = {};
        const auto area = std::uint64_t(pair.width) * pair.height;
        if (!area || area > 10'000'000 || pair.stencil || !(pair.zOffset > 0) ||
            !std::isfinite(pair.zOffset) || !std::isfinite(pair.zScale)) return false;
        const bool specular = pair.HasSpecular();
        for (const auto& p : pair.images)
            if (p.mismatch || p.holes || p.extra || p.rgba.size() != area * 8 ||
                p.prepass.size() != area * 4 || p.z != p.prepass ||
                (specular && p.specular.size() != area * 4)) return false;
        for (std::size_t i = 0; i < area; ++i) {
            float z[2]{};
            std::uint16_t rgba[2][4]{};
            for (unsigned k = 0; k < 2; ++k) {
                std::memcpy(&z[k], pair.images[k].z.data() + i * 4, 4);
                std::memcpy(rgba[k], pair.images[k].rgba.data() + i * 8, 8);
                if (!(z[k] >= 0 && z[k] <= 1 && (z[k] == 0 || z[k] > pair.zScale)) ||
                    ((rgba[k][0] != 0xfbff) != (z[k] != 0))) return false;
            }
            if (!z[0] && !z[1]) continue;
            ++pixels;
            std::uint32_t packed[2]{};
            if (specular) {
                // Uncovered texels inherit unrelated scene data.
                for (unsigned k = 0; k < 2; ++k)
                    if (z[k]) std::memcpy(&packed[k], pair.images[k].specular.data() + i * 4, 4);
            }
            double delta{}, combined{};
            for (unsigned c = 0; c < 3; ++c) {
                const auto a = z[0] ? std::abs(double(HalfToFloat(rgba[0][c]))) : 0.;
                const auto b = z[1] ? std::abs(double(HalfToFloat(rgba[1][c]))) : 0.;
                if (!std::isfinite(a) || !std::isfinite(b)) return false;
                const double diff = a != b ? std::pow(a, 1.6) - std::pow(b, 1.6) : 0.;
                delta += std::abs(diff) / 3.;
                if (specular) {
                    // Add signed differences in linear light before measuring error.
                    const double direct = Direct(packed[0], c) - Direct(packed[1], c);
                    if (!std::isfinite(direct)) return false;
                    combined += std::abs(diff + direct) / 3.;
                }
            }
            unionMae += delta;
            unionWithSpecular += combined;
            if (!z[0] || !z[1]) continue;
            ++shared;
            overlapMae += delta;
            overlapWithSpecular += combined;
            const double a = pair.zOffset / (double(z[0]) - pair.zScale);
            const double b = pair.zOffset / (double(z[1]) - pair.zScale);
            if (std::abs(a - b) > 1) continue;
            ++tight;
            tightMae += delta;
            tightWithSpecular += combined;
        }
        if (!pixels || !shared || !tight) return false;
        tightMae /= tight;
        overlapMae /= shared;
        unionMae /= pixels;
        tightWithSpecular /= tight;
        overlapWithSpecular /= shared;
        unionWithSpecular /= pixels;
        sameSurface = !pair.depth && !pair.isolatedDepth && !pair.visibleDepth &&
                      pair.changed == std::array<UINT, 8>{} && pair.images[0].z == pair.images[1].z &&
                      pair.images[0].rgba == pair.images[1].rgba &&
                      pair.images[0].specular == pair.images[1].specular;
        return true;
    }
};
} // namespace snan::skse::activecell
