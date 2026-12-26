#pragma once

#include "viewer/D3D11NaniteRenderer.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace snan::viewer::benchmark
{
    struct Samples
    {
        double sum = 0.0, mn = std::numeric_limits<double>::max(), mx = 0.0;
        std::uint32_t count = 0;

        void Add(double v)
        {
            ++count;
            sum += v;
            mn = std::min(mn, v);
            mx = std::max(mx, v);
        }

        [[nodiscard]] double Mean() const { return sum / count; }
    };

    struct GpuSamples
    {
        Samples p1c, p1d, h1, p2c, p2d, h2, grass, total;
        std::uint32_t unavailable = 0, malformed = 0, disjoint = 0;

        // Accept or reject all passes together. A disabled pass can take zero ticks.
        // Missing/disjoint timestamps must not dilute the GPU mean or its minimum.
        void Add(const GpuPassTimings& t, std::uint64_t expectedFrame)
        {
            if (!t.valid || t.frameIndex != expectedFrame) {
                ++unavailable;
                if (t.disjoint && t.frameIndex == expectedFrame) ++disjoint;
                return;
            }
            double sum = 0.0;
            for (double pass : { t.phase1CullMs, t.phase1DrawMs, t.hizBuild1Ms, t.phase2CullMs,
                     t.phase2DrawMs, t.hizBuild2Ms, t.grassMs, t.compositeMs }) {
                if (!std::isfinite(pass) || pass < 0.0) {
                    ++malformed;
                    return;
                }
                sum += pass;
            }
            // The pass intervals share endpoints and must cover the entire frame.
            if (!std::isfinite(t.totalMs) || t.totalMs <= 0.0 || std::abs(sum - t.totalMs) > 1e-9 * t.totalMs) {
                ++malformed;
                return;
            }
            p1c.Add(t.phase1CullMs);
            p1d.Add(t.phase1DrawMs);
            h1.Add(t.hizBuild1Ms);
            p2c.Add(t.phase2CullMs);
            p2d.Add(t.phase2DrawMs);
            h2.Add(t.hizBuild2Ms);
            grass.Add(t.grassMs);
            total.Add(t.totalMs);
        }

        [[nodiscard]] std::uint32_t Rejected() const { return unavailable + malformed; }
    };
}
