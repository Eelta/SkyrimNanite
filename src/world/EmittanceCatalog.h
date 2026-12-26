#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

namespace snan::world {

inline constexpr uint32_t kMaxEmittanceSources = 255u;

enum class EmittanceKind : uint32_t {
    Light = 0u,  // Static LIGH RGB across all times of day
    Region = 1u, // REGN -> winning WTHR NAM0[kEffectLighting=9] 4-phase RGB
};

// One deduplicated XEMI emittance target (REGN or LIGH).
// Colors are stored in authored sRGB 8-bit form for [0]=Sunrise, [1]=Day, [2]=Sunset, [3]=Night.
struct EmittanceSource {
    uint32_t sourceFormId{};
    uint32_t kind{}; // EmittanceKind
    std::array<std::array<uint8_t, 4>, 4> colors{};
    bool operator==(const EmittanceSource&) const = default;
};

// Maps one Tamriel (or city house) placement FormID to a 1-based index into EmittanceCatalog::sources.
struct EmittanceAssignment {
    uint32_t placementFormId{};
    uint32_t sourceIndex{}; // 1..sources.size() (<= kMaxEmittanceSources)
    bool operator==(const EmittanceAssignment&) const = default;
};

// Optional sidecar file `world.semi` (SEMI v1), saved beside world.swld.
// Keeps world.swld v1..v4 binary layout unchanged and remains 100% optional for older caches.
struct EmittanceCatalog {
    uint64_t loadOrderHash{};
    uint32_t worldspaceFormId{};
    std::vector<EmittanceSource> sources;          // Sorted by sourceFormId, at most 255 entries
    std::vector<EmittanceAssignment> assignments;  // Sorted by placementFormId
    bool operator==(const EmittanceCatalog&) const = default;

    [[nodiscard]] uint8_t IndexFor(uint32_t placement) const noexcept {
        const auto it = std::ranges::lower_bound(assignments, placement, {}, &EmittanceAssignment::placementFormId);
        if (it == assignments.end() || it->placementFormId != placement ||
            it->sourceIndex > kMaxEmittanceSources || it->sourceIndex > sources.size())
            return 0;
        return static_cast<uint8_t>(it->sourceIndex);
    }
};

// Exact 4-phase Skyrim time-of-day weights [Sunrise, Day, Sunset, Night] summing to 1.0.
// Defaults match stock Skyrim Tamriel climate (Sunrise 5:00..7:30, Sunset 17:30..20:30).
inline std::array<float, 4> ComputeEmittanceTimeWeights(float gameHour,
                                                        float sunriseBegin = 5.0f,
                                                        float sunriseEnd = 7.5f,
                                                        float sunsetBegin = 17.5f,
                                                        float sunsetEnd = 20.5f) noexcept {
    if (!std::isfinite(gameHour)) return {0.f, 1.f, 0.f, 0.f};
    float h = std::fmod(gameHour, 24.f);
    if (h < 0.f) h += 24.f;
    if (!(sunriseBegin < sunriseEnd && sunriseEnd <= sunsetBegin && sunsetBegin < sunsetEnd &&
          sunriseBegin >= 0.f && sunsetEnd <= 24.f)) {
        sunriseBegin = 5.0f;
        sunriseEnd = 7.5f;
        sunsetBegin = 17.5f;
        sunsetEnd = 20.5f;
    }
    const float sunriseMid = 0.5f * (sunriseBegin + sunriseEnd);
    const float sunsetMid = 0.5f * (sunsetBegin + sunsetEnd);
    if (h < sunriseBegin || h >= sunsetEnd)
        return {0.f, 0.f, 0.f, 1.f};
    if (h < sunriseMid) {
        const float t = (h - sunriseBegin) / std::max(sunriseMid - sunriseBegin, 1e-4f);
        return {t, 0.f, 0.f, 1.f - t};
    }
    if (h < sunriseEnd) {
        const float t = (h - sunriseMid) / std::max(sunriseEnd - sunriseMid, 1e-4f);
        return {1.f - t, t, 0.f, 0.f};
    }
    if (h < sunsetBegin)
        return {0.f, 1.f, 0.f, 0.f};
    if (h < sunsetMid) {
        const float t = (h - sunsetBegin) / std::max(sunsetMid - sunsetBegin, 1e-4f);
        return {0.f, 1.f - t, t, 0.f};
    }
    const float t = (h - sunsetMid) / std::max(sunsetEnd - sunsetMid, 1e-4f);
    return {0.f, 0.f, 1.f - t, t};
}

// Evaluates one EmittanceSource at gameHour into linear HDR RGB (before intensity scaling).
inline std::array<float, 3> EvaluateEmittanceLinearRgb(const EmittanceSource& src,
                                                       float gameHour,
                                                       float sunriseBegin = 5.0f,
                                                       float sunriseEnd = 7.5f,
                                                       float sunsetBegin = 17.5f,
                                                       float sunsetEnd = 20.5f) noexcept {
    const auto w = ComputeEmittanceTimeWeights(gameHour, sunriseBegin, sunriseEnd, sunsetBegin, sunsetEnd);
    std::array<float, 3> out{};
    for (size_t c = 0; c < 3; ++c) {
        float srgb = 0.f;
        for (size_t phase = 0; phase < 4; ++phase)
            srgb += w[phase] * (static_cast<float>(src.colors[phase][c]) / 255.f);
        srgb = std::clamp(srgb, 0.f, 1.f);
        out[c] = srgb > 0.f ? std::pow(srgb, 2.2f) : 0.f;
    }
    return out;
}

void SaveEmittanceCatalog(const std::filesystem::path& file, const EmittanceCatalog& catalog);
EmittanceCatalog LoadEmittanceCatalog(const std::filesystem::path& file, uint64_t expectedHash,
                                      uint32_t expectedWorld);

} // namespace snan::world
