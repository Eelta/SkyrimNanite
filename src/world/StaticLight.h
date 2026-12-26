#pragma once

#include <array>
#include <cstdint>

namespace snan::world {
// Fixed exterior point placement. RGB is authored byte color, alpha is 255.
// Radius and fade include the placed reference's additive XRDS and XLIG edits.
struct StaticLight {
    std::uint32_t formId{}, baseFormId{};
    std::array<float, 3> pos{};
    float radius{};
    std::array<std::uint8_t, 4> color{};
    float fade{1.f};
#if __cplusplus >= 202002L || (defined(_MSVC_LANG) && _MSVC_LANG >= 202002L)
    bool operator==(const StaticLight&) const = default;
#endif
};
static_assert(sizeof(StaticLight) == 32);

inline bool ValidStaticLight(const StaticLight& light) noexcept {
    const auto pluginForm = [](std::uint32_t id) {
        const auto slot = id >> 24;
        return slot != 0xff && (id & (slot == 0xfe ? 0xfffu : 0xffffffu)) != 0;
    };
    if (!pluginForm(light.formId) || !pluginForm(light.baseFormId) || light.formId == light.baseFormId ||
        !(light.radius > 0.f && light.radius <= 4096.f && light.fade > 0.f && light.fade <= 16.f) ||
        !(light.color[0] || light.color[1] || light.color[2]) || light.color[3] != 255) return false;
    constexpr float maxCoord = 4194304.f;
    for (float c : light.pos)
        if (!(c >= -maxCoord && c <= maxCoord)) return false;
    return true;
}
}
