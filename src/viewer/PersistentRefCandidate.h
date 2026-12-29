#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace snan::viewer
{
    // Compact metadata for SWLD placements with Persistent (0x400) or IsFullLOD (0x10000) flags
    // so live-3D LargeRef/FullLOD exclusion can probe them without walking the entire persistent cell.
    struct PersistentRefCandidate
    {
        std::uint32_t formId = 0;
        std::int16_t cellX = 0;
        std::int16_t cellY = 0;
        std::uint8_t isFullLod = 0;
        std::uint8_t pad[3]{};
        std::uint32_t baseFormId = 0;
        std::array<float, 3> position{};
        std::array<float, 3> rotation{};
        float scale = 1.0f;
    };

    // Conservative fallback for DynDOLOD-cloned large references (e.g. Solitude cliffs):
    // when a live static reference sits under a different FormID at the exact same base,
    // position, rotation, and scale as a UNIQUE cooked candidate, hand off that candidate.
    // Ambiguous colocated matches return nullopt so stacked objects are never falsely hidden.
    class SamePlace
    {
    public:
        void Reset(std::span<const PersistentRefCandidate> candidates)
        {
            m_entries.clear();
            for (const auto& c : candidates)
                if (c.formId && c.baseFormId) m_entries.push_back(c);
            std::ranges::sort(m_entries, {}, [](const PersistentRefCandidate& c) { return c.position[0]; });
        }

        [[nodiscard]] std::optional<std::uint32_t> FindUnique(
            std::uint32_t formId, std::uint32_t baseFormId,
            const std::array<float, 3>& at, const std::array<float, 3>& rot, float scale) const noexcept
        {
            if (!baseFormId) return std::nullopt;
            constexpr float kPosSlack = 0.5f;
            constexpr float kRotSlack = 0.02f; // ~1.15 deg
            const float normScale = scale > 0.0f ? scale : 1.0f;
            auto it = std::ranges::lower_bound(m_entries, at[0] - kPosSlack, {},
                [](const PersistentRefCandidate& c) { return c.position[0]; });
            std::uint32_t matched = 0;
            std::size_t hits = 0;
            for (; it != m_entries.end() && it->position[0] <= at[0] + kPosSlack; ++it) {
                if (it->formId == formId || it->baseFormId != baseFormId) continue;
                if (std::abs(it->position[1] - at[1]) > kPosSlack ||
                    std::abs(it->position[2] - at[2]) > kPosSlack) continue;
                const float cScale = it->scale > 0.0f ? it->scale : 1.0f;
                if (std::abs(cScale - normScale) > 0.01f * std::max(1.0f, cScale)) continue;
                if (AngleDiff(it->rotation[0], rot[0]) > kRotSlack ||
                    AngleDiff(it->rotation[1], rot[1]) > kRotSlack ||
                    AngleDiff(it->rotation[2], rot[2]) > kRotSlack) continue;
                matched = it->formId;
                if (++hits > 1) return std::nullopt; // Ambiguous colocated candidates: keep both.
            }
            return hits == 1 ? std::optional<std::uint32_t>(matched) : std::nullopt;
        }

        [[nodiscard]] std::size_t Size() const noexcept { return m_entries.size(); }

    private:
        static float AngleDiff(float a, float b) noexcept
        {
            constexpr float kTwoPi = 6.28318530717958647692f;
            constexpr float kPi = 3.14159265358979323846f;
            float d = std::fmod(a - b, kTwoPi);
            if (d > kPi) d -= kTwoPi;
            else if (d < -kPi) d += kTwoPi;
            return std::abs(d);
        }

        std::vector<PersistentRefCandidate> m_entries;
    };
}
