#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>
#include <xmmintrin.h>

namespace snan::pipeline::cutout
{
using Texel = std::array<uint8_t, 4>;

// All channels are in [0,255]. Add the half step in double so the float
// immediately below a tie still rounds down, as it does with lround.
inline uint8_t toByte(float v) { return uint8_t(double(v) + .5); }

// Area passing the material's alpha test with the renderer's linear wrap sampler. Integrate each row
// exactly across a bilinear patch and use fixed subrows in Y. Uniform tiles skip the quadrature.
inline double filteredCoverage(std::span<const Texel> mip, unsigned n, float cutoff = 127.5f)
{
    constexpr unsigned rows = 8;
    if (cutoff <= 0) return 1;
    if (!(cutoff <= 255)) return 0;
    // Each corner is an integer alpha. Only convert to float and sample
    // bilinear rows when the four corners straddle the test.
    const auto test = unsigned(std::ceil(cutoff));
    double area = 0;
    for (unsigned y = 0; y < n; ++y)
    {
        const auto *top = mip.data() + y * n;
        const auto *bottom = y + 1 < n ? top + n : mip.data();
        for (unsigned x = 0; x < n; ++x)
        {
            const auto next = x + 1 < n ? x + 1 : 0;
            const auto a8 = top[x][3], b8 = top[next][3], c8 = bottom[x][3], d8 = bottom[next][3];
            if (std::max(std::max(a8, b8), std::max(c8, d8)) < test) continue;
            if (std::min(std::min(a8, b8), std::min(c8, d8)) >= test)
            {
                area += rows;
                continue;
            }
            const auto a = _mm_set1_ps(float(a8)), b = _mm_set1_ps(float(b8));
            const auto ac = _mm_sub_ps(_mm_set1_ps(float(c8)), a);
            const auto bd = _mm_sub_ps(_mm_set1_ps(float(d8)), b);
            const auto threshold = _mm_set1_ps(cutoff);
            // Evaluate four independent sample rows at a time. Every endpoint
            // is a multiple of 1/16, so any nonzero width is at least 1/16.
            const auto integrate = [&](__m128 t) {
                const auto left = _mm_add_ps(a, _mm_mul_ps(t, ac));
                const auto right = _mm_add_ps(b, _mm_mul_ps(t, bd));
                const auto lo = _mm_min_ps(left, right), hi = _mm_max_ps(left, right);
                const auto span = _mm_max_ps(_mm_sub_ps(hi, lo), _mm_set1_ps(1.f / 16));
                const auto fraction = _mm_div_ps(_mm_sub_ps(hi, threshold), span);
                const auto full = _mm_cmpge_ps(lo, threshold);
                const auto positive = _mm_and_ps(_mm_cmpgt_ps(hi, threshold), fraction);
                const auto value = _mm_or_ps(_mm_and_ps(full, _mm_set1_ps(1)), _mm_andnot_ps(full, positive));
                // Keep the original order of the double additions, including ties.
                float values[4];
                _mm_storeu_ps(values, value);
                for (float v : values) area += v;
            };
            integrate(_mm_setr_ps(1.f / 16, 3.f / 16, 5.f / 16, 7.f / 16));
            integrate(_mm_setr_ps(9.f / 16, 11.f / 16, 13.f / 16, 15.f / 16));
        }
    }
    return area / (double(mip.size()) * rows);
}

// Estimate the encoder's eight alpha levels when testing candidate scales. One BC3 block
// can cover the entire mip, so measuring the uncompressed candidate alone can be misleading.
inline void quantizeAlphaForMeasurement(std::span<Texel> mip, unsigned n)
{
    // Reconstructed offsets depend only on the span and the original
    // offset. The encoder rounds both operations in integer byte space.
    static const auto offsets = [] {
        std::array<std::array<uint8_t, 256>, 256> table{};
        for (unsigned span = 1; span < 256; ++span)
            for (unsigned a = 0; a <= span; ++a)
            {
                const unsigned index = (a * 7 + span / 2) / span;
                table[span][a] = uint8_t((index * span + 3) / 7);
            }
        return table;
    }();
    for (unsigned y = 0; y < n; y += 4)
        for (unsigned x = 0; x < n; x += 4)
        {
            const auto right = std::min(x + 4, n), bottom = std::min(y + 4, n);
            unsigned lo = 255, hi = 0;
            for (unsigned j = y; j < bottom; ++j)
                for (unsigned i = x; i < right; ++i)
                {
                    const unsigned a = mip[j * n + i][3];
                    lo = std::min(lo, a);
                    hi = std::max(hi, a);
                }
            const unsigned span = hi - lo;
            if (!span) continue;
            for (unsigned j = y; j < bottom; ++j)
                for (unsigned i = x; i < right; ++i)
                {
                    auto &a = mip[j * n + i][3];
                    a = uint8_t(lo + offsets[span][a - lo]);
                }
        }
}

} // namespace snan::pipeline::cutout
