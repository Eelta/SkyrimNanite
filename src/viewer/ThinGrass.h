#pragma once
#include "core/SgrsFormat.h"
#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <numeric>
#include <optional>
#include <span>

namespace snan::viewer {
// How far a thinned plant may reach past the radius of its source. The culling shader uses the same value.
inline constexpr float kThinGrassSpread = 1.5f;

// The version of a grass plant that is drawn once the plant is only a few pixels tall.
struct ThinGrass {
    std::vector<SgrsGrassVertex> vertices;
    std::vector<std::uint32_t> indices;
};

// Tufts are many small crossed cards. Keep every third one, taking a different card from each group of
// three, and widen those until about the same area is covered. Rounded pieces such as pebbles keep their
// place and get a coarse hull instead. The exponent and the spread were fitted on pictures averaged over
// eight jittered frames: narrower cards leave the far fields a few percent thinner. Which pieces stay
// depends on the triangle list only, so plants that share a list can still be drawn together.
inline std::optional<ThinGrass> MakeThinGrass(std::span<const SgrsGrassVertex> vertices,
                                              std::span<const std::uint32_t> indices) {
    constexpr std::size_t kCardTriangles = 12;
    if (vertices.empty() || indices.size() < 9 || indices.size() % 3) return {};
    std::vector<std::uint32_t> parent(vertices.size());
    std::iota(parent.begin(), parent.end(), 0u);
    const auto root = [&](std::uint32_t v) {
        while (parent[v] != v) v = parent[v] = parent[parent[v]];
        return v;
    };
    for (const auto v : indices)
        if (v >= vertices.size()) return {};
    for (std::size_t i = 0; i < indices.size(); i += 3)
        for (std::size_t j = 1; j < 3; ++j) parent[root(indices[i + j])] = root(indices[i]);

    std::vector<std::vector<std::uint32_t>> pieces;
    std::vector<std::uint32_t> piece(vertices.size(), UINT32_MAX);
    for (std::size_t i = 0; i < indices.size(); i += 3) {
        auto& p = piece[root(indices[i])];
        if (p == UINT32_MAX) { p = std::uint32_t(pieces.size()); pieces.emplace_back(); }
        pieces[p].insert(pieces[p].end(), indices.begin() + i, indices.begin() + i + 3);
    }
    const auto sub = [&](std::uint32_t a, std::uint32_t b) {
        const auto &p = vertices[a].pos, &q = vertices[b].pos;
        return std::array{p[0] - q[0], p[1] - q[1], p[2] - q[2]};
    };
    float flat = 0.f; // area seen from above
    const auto area = [&](const std::vector<std::uint32_t>& list) {
        float sum = 0.f;
        for (std::size_t i = 0; i < list.size(); i += 3) {
            const auto u = sub(list[i + 1], list[i]), v = sub(list[i + 2], list[i]);
            const float z = u[0] * v[1] - u[1] * v[0];
            sum += std::hypot(u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], z);
            flat += std::abs(z);
        }
        return sum;
    };
    const auto cards = std::ranges::count_if(pieces, [&](auto& p) { return p.size() <= 3 * kCardTriangles; });
    float all = 0.f, kept = 0.f, radius = 0.f;
    for (const auto& v : vertices) radius = std::max(radius, std::hypot(v.pos[0], v.pos[1]));
    radius *= kThinGrassSpread;
    std::vector<const std::vector<std::uint32_t>*> keep;
    ThinGrass out{{vertices.begin(), vertices.end()}, {}};
    std::size_t card = 0;
    for (const auto& p : pieces) {
        if (p.size() <= 3 * kCardTriangles) {
            const float a = area(p);
            all += a;
            if (cards < 3 || card % 3 == card / 3 % 3) { kept += a; keep.push_back(&p); }
            ++card;
            continue;
        }
        std::array<float, 3> lo{FLT_MAX, FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
        for (const auto v : p) for (int k = 0; k < 3; ++k) {
            lo[k] = std::min(lo[k], vertices[v].pos[k]);
            hi[k] = std::max(hi[k], vertices[v].pos[k]);
        }
        std::array<std::uint32_t, 27> first;
        first.fill(UINT32_MAX);
        const auto snap = [&](std::uint32_t v) {
            std::uint32_t cell = 0;
            for (int k = 0; k < 3; ++k)
                cell = cell * 3u + std::min(2u, std::uint32_t(3.f * (vertices[v].pos[k] - lo[k]) / std::max(hi[k] - lo[k], 1e-6f)));
            return first[cell] == UINT32_MAX ? first[cell] = v : first[cell];
        };
        for (std::size_t i = 0; i < p.size(); i += 3) {
            const auto a = snap(p[i]), b = snap(p[i + 1]), c = snap(p[i + 2]);
            if (a != b && b != c && a != c) out.indices.insert(out.indices.end(), {a, b, c});
        }
    }
    if (kept > 0.f) {
        // Widening an upright card grows its area once, a leaf lying on the ground twice.
        const float widen = std::min(3.5f, std::pow(all / kept, 0.9f / (1.f + flat / all)));
        for (const auto* p : keep) {
            float x = 0.f, y = 0.f;
            for (const auto v : *p) { x += vertices[v].pos[0]; y += vertices[v].pos[1]; }
            x /= float(p->size());
            y /= float(p->size());
            for (const auto v : *p) {
                auto& q = out.vertices[v].pos;
                q[0] = x + (vertices[v].pos[0] - x) * widen;
                q[1] = y + (vertices[v].pos[1] - y) * widen;
                if (const float r = std::hypot(q[0], q[1]); r > radius) { q[0] *= radius / r; q[1] *= radius / r; }
            }
            out.indices.insert(out.indices.end(), p->begin(), p->end());
        }
    }
    // A second draw has to be worth it.
    if (out.indices.empty() || out.indices.size() * 3 > indices.size() * 2) return {};
    return out;
}
} // namespace snan::viewer
