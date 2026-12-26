#pragma once
#include "RuntimeBackend.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <cmath>
#include <optional>
#include <unordered_map>
#include <vector>

namespace snan::skse {
// Exterior time slots in the order supplied by ENBGetState, SDK 1.002.
// Values affect only our frame snapshot. No ENB variables are changed.
struct ExteriorLighting {
    float ambient = 1;
    float direct = 1;
    float fogColor = 1;
    float fogPower = 1;

    // Optional neutral image pass. Missing or unsupported values must leave
    // the four ordinary lighting controls usable.
    float fogAmount{}, colorCurve{}, filterAmount{};
    std::array<float, 3> filter{};

    // The saved direct filter is independent of the deferred fog controls.
    float desaturation = -1.f;
    std::array<float, 3> directFilter{1.f, 1.f, 1.f};

    // [WINDOWLIGHT] exterior intensity when present in enbseries.ini.
    float windowLightIntensity = -1.f;

    bool HasDirectColor() const noexcept {
        return desaturation >= 0.f && desaturation <= 1.f &&
            std::ranges::all_of(directFilter, [](float c) { return c >= 0.f && c <= 1.f; });
    }

    bool HasWindowLight() const noexcept {
        return windowLightIntensity >= 0.f && windowLightIntensity <= 16.f;
    }

    bool HasImageFog() const noexcept {
        const auto unit = [](float x) { return x >= 0.f && x <= 1.f; };
        return fogAmount >= 0.05f && fogAmount <= 4.f && colorCurve >= 0.05f && colorCurve <= 4.f &&
               unit(filterAmount) && unit(filter[0]) && unit(filter[1]) && unit(filter[2]);
    }

    // Make a separate upload copy from raw BSFogProperty after Apply(f) has
    // adjusted the frame lighting. Leave raw unchanged on every failure.
    template<class Fog>
    bool PrepareImageFog(const SkyrimFrameSnapshot& f, Fog& raw) const noexcept {
        const float power = raw.curve.x * fogPower;
        if (!Valid() || !HasImageFog() || !(raw.curve.y > 0.f && raw.curve.y < 1.f) ||
            !(power >= 0.05f && power <= 8.f) || raw.sunViewAmount.w != 0.f)
            return false;
        const auto& v = f.viewMat;
        const auto& vp = f.viewProjMat;
        const float direction = v._13 * vp._14 + v._23 * vp._24 + v._33 * vp._34;
        if (!(std::isfinite(direction) && std::abs(direction) > 1.e-6f))
            return false;

        // Use precisely the sign chosen in the composite. Skyrim supplies a
        // light-to-scene direction, so negate before changing basis.
        using namespace DirectX;
        const auto sun = XMVector3TransformNormal(XMVectorNegate(XMLoadFloat3(&f.sunDir)), XMLoadFloat4x4(&v));
        const float length2 = XMVectorGetX(XMVector3LengthSq(sun));
        if (!(std::isfinite(length2) && length2 > 1.e-12f))
            return false;
        XMFLOAT3 s;
        XMStoreFloat3(&s, XMVector3Normalize(sun));
        if (direction > 0.f) s.z = -s.z;

        const auto& a = f.directionalAmbientTransform;
        const auto light = [](float x) { return x >= 0.f && x <= 64.f; };
        if (!light(f.sunColor.x) || !light(f.sunColor.y) || !light(f.sunColor.z) ||
            !light(a[0].w) || !light(a[1].w) || !light(a[2].w) ||
            a[0].w + a[1].w + a[2].w <= 0.f || !std::isfinite(f.directionalAmbientScale))
            return false;
        for (const auto& row : a)
            if (!std::isfinite(row.x) || !std::isfinite(row.y) || !std::isfinite(row.z))
                return false;

        const auto grade = [&](float x, float tint) {
            const float c = tint * (x + (1.f - x) * filterAmount);
            return fogColor * std::pow(std::max(0.f, c), colorCurve);
        };
        const auto apply = [&](XMFLOAT4& p) {
            if (!light(p.x) || !light(p.y) || !light(p.z)) return false;
            p = {grade(p.x, filter[0]), grade(p.y, filter[1]), grade(p.z, filter[2]), p.w};
            return light(p.x) && light(p.y) && light(p.z);
        };
        auto result = raw;
        if (!apply(result.nearColorDistance) || !apply(result.farColorDistance))
            return false;
        result.curve.x = power;
        result.sunViewAmount = {s.x, s.y, s.z, fogAmount};
        result.sunColor = {f.sunColor.x, f.sunColor.y, f.sunColor.z, 0.f};
        result.ambientBase = {a[0].w, a[1].w, a[2].w, 0.f};
        raw = result;
        return true;
    }

    bool Valid() const noexcept {
        auto range = [](float x, float lo) { return x >= lo && x <= 8.0f; };
        return range(ambient, 0) && range(direct, 0) && range(fogColor, 0) &&
               range(fogPower, 0.05f);
    }

    void Apply(SkyrimFrameSnapshot& f) const noexcept {
        const auto scale = [](DirectX::XMFLOAT3& c, float s) {
            c.x *= s;
            c.y *= s;
            c.z *= s;
        };
        scale(f.sunColor, direct);
        if (HasDirectColor()) {
            // Desaturate incident light before applying the preset's RGB filter.
            const auto& c = f.sunColor;
            const float gray = (c.x + c.y + c.z) / 3.f;
            auto tint = [&](float v, float k) { return (v + (gray - v) * desaturation) * k; };
            f.sunColor = {tint(c.x, directFilter[0]), tint(c.y, directFilter[1]), tint(c.z, directFilter[2])};
        }
        scale(f.sunAmbient, ambient);
        for (auto& axis : f.directionalAmbient)
            for (auto& color : axis)
                scale(color, ambient);
        for (auto& row : f.directionalAmbientTransform) {
            row.x *= ambient;
            row.y *= ambient;
            row.z *= ambient;
            row.w *= ambient;
        }
        f.fogPower *= fogPower;
        scale(f.fogNearColor, fogColor);
        scale(f.fogFarColor, fogColor);
    }
};

struct ExteriorPreset {
    // Which of ENB's per-object effects the preset uses. Our later draw gets none of them.
    struct Shading {
        bool shadows{};
        float occlusion{}; // AOAmount * AOIntensity
        float skyCover{};  // the part of the sky light ENB's skylighting takes away under full cover, by day
    } shading;
    std::array<ExteriorLighting, 6> slots;
    // Optional per-weather overrides loaded from enbseries/_weatherlist.ini when
    // [WEATHER] EnableMultipleWeathers=true and [ENVIRONMENT] IgnoreWeatherSystem=false.
    // Global-only presets leave these empty so their behavior is unchanged.
    std::vector<std::array<ExteriorLighting, 6>> weatherSlots;
    std::unordered_map<std::uint32_t, std::size_t> weatherIndex;

    static std::optional<ExteriorPreset> Load(const std::filesystem::path& file);

    bool HasWeatherPresets() const noexcept { return !weatherIndex.empty(); }
    std::size_t WeatherPresetCount() const noexcept { return weatherSlots.size(); }
    std::size_t WeatherIdCount() const noexcept { return weatherIndex.size(); }

    bool MatchesWeather(std::uint32_t weatherId) const noexcept {
        if (weatherId == 0 || weatherIndex.empty()) return false;
        if (weatherIndex.contains(weatherId)) return true;
        const auto base = weatherId & 0x00FFFFFFu;
        return base != weatherId && weatherIndex.contains(base);
    }

    const std::array<ExteriorLighting, 6>& SlotsForWeather(std::uint32_t weatherId) const noexcept {
        if (weatherId == 0 || weatherIndex.empty()) return slots;
        if (const auto it = weatherIndex.find(weatherId); it != weatherIndex.end())
            return weatherSlots[it->second];
        if (const auto base = weatherId & 0x00FFFFFFu; base != weatherId) {
            if (const auto it = weatherIndex.find(base); it != weatherIndex.end())
                return weatherSlots[it->second];
        }
        return slots;
    }

    static std::optional<ExteriorLighting> SampleSlots(
        const std::array<ExteriorLighting, 6>& s, const std::array<float, 6>& weights) noexcept {
        // Skip menus, missing SDK state, and transitions with an interior component.
        float sum = 0;
        for (auto weight : weights) {
            if (!(weight >= 0 && weight <= 1)) return {};
            sum += weight;
        }
        if (std::abs(sum - 1) > 0.001f) return {};
        for (const auto& slot : s)
            if (!slot.Valid()) return {};
        auto blend = [&](float ExteriorLighting::* field) {
            float x = 0;
            for (std::size_t i = 0; i < s.size(); ++i)
                x += weights[i] * (s[i].*field);
            return x / sum;
        };
        ExteriorLighting light{
            blend(&ExteriorLighting::ambient), blend(&ExteriorLighting::direct),
            blend(&ExteriorLighting::fogColor),
            blend(&ExteriorLighting::fogPower)};
        auto blendColor = [&](std::array<float, 3> ExteriorLighting::* field) {
            std::array<float, 3> value{};
            for (std::size_t j = 0; j < value.size(); ++j) {
                for (std::size_t i = 0; i < s.size(); ++i)
                    value[j] += weights[i] * (s[i].*field)[j];
                value[j] = std::clamp(value[j] / sum, 0.f, 1.f);
            }
            return value;
        };
        if (std::ranges::all_of(s, &ExteriorLighting::HasDirectColor)) {
            light.desaturation = std::clamp(blend(&ExteriorLighting::desaturation), 0.f, 1.f);
            light.directFilter = blendColor(&ExteriorLighting::directFilter);
        }
        if (std::ranges::all_of(s, &ExteriorLighting::HasImageFog)) {
            light.fogAmount = blend(&ExteriorLighting::fogAmount);
            light.colorCurve = blend(&ExteriorLighting::colorCurve);
            light.filterAmount = std::clamp(blend(&ExteriorLighting::filterAmount), 0.f, 1.f);
            light.filter = blendColor(&ExteriorLighting::filter);
        }
        if (std::ranges::all_of(s, &ExteriorLighting::HasWindowLight))
            light.windowLightIntensity = std::clamp(blend(&ExteriorLighting::windowLightIntensity), 0.f, 16.f);
        return light;
    }

    static ExteriorLighting Blend(const ExteriorLighting& from, const ExteriorLighting& to, float t) noexcept {
        const float w = std::clamp(t, 0.f, 1.f);
        const auto mix = [w](float a, float b) { return a + (b - a) * w; };
        const auto mixRgb = [w](const std::array<float, 3>& a, const std::array<float, 3>& b) {
            return std::array<float, 3>{
                std::clamp(a[0] + (b[0] - a[0]) * w, 0.f, 1.f),
                std::clamp(a[1] + (b[1] - a[1]) * w, 0.f, 1.f),
                std::clamp(a[2] + (b[2] - a[2]) * w, 0.f, 1.f)};
        };
        ExteriorLighting out{
            mix(from.ambient, to.ambient), mix(from.direct, to.direct),
            mix(from.fogColor, to.fogColor), mix(from.fogPower, to.fogPower)};
        if (from.HasDirectColor() && to.HasDirectColor()) {
            out.desaturation = std::clamp(mix(from.desaturation, to.desaturation), 0.f, 1.f);
            out.directFilter = mixRgb(from.directFilter, to.directFilter);
        }
        if (from.HasImageFog() && to.HasImageFog()) {
            out.fogAmount = mix(from.fogAmount, to.fogAmount);
            out.colorCurve = mix(from.colorCurve, to.colorCurve);
            out.filterAmount = std::clamp(mix(from.filterAmount, to.filterAmount), 0.f, 1.f);
            out.filter = mixRgb(from.filter, to.filter);
        }
        if (from.HasWindowLight() && to.HasWindowLight())
            out.windowLightIntensity = std::clamp(mix(from.windowLightIntensity, to.windowLightIntensity), 0.f, 16.f);
        return out;
    }

    std::optional<ExteriorLighting> Sample(const std::array<float, 6>& weights) const noexcept {
        return SampleSlots(slots, weights);
    }

    std::optional<ExteriorLighting> SampleWeather(
        const std::array<float, 6>& weights, std::uint32_t currentWeatherId,
        std::uint32_t lastWeatherId = 0, float currentWeatherPct = 1.f) const noexcept {
        const auto& curSlots = SlotsForWeather(currentWeatherId);
        auto cur = SampleSlots(curSlots, weights);
        if (!cur) return {};
        if (HasWeatherPresets() && lastWeatherId != 0 && lastWeatherId != currentWeatherId &&
            std::isfinite(currentWeatherPct) && currentWeatherPct >= 0.f && currentWeatherPct < 0.999f) {
            const auto& prevSlots = SlotsForWeather(lastWeatherId);
            if (&prevSlots != &curSlots) {
                if (const auto prev = SampleSlots(prevSlots, weights))
                    return Blend(*prev, *cur, currentWeatherPct);
            }
        }
        return cur;
    }
};
} // namespace snan::skse
