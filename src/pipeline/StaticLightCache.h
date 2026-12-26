#pragma once
#include "pipeline/BinaryFile.h"
#include "world/StaticLight.h"

namespace snan::pipeline {
inline constexpr std::uint32_t kLightMagic = 0x54494c53; // SLIT v1
inline std::uint64_t LightChecksum(std::span<const world::StaticLight> lights) {
    if (lights.size() > 65536) throw std::runtime_error("Too many static lights");
    std::uint32_t last = 0;
    for (const auto& l : lights) {
        if (!world::ValidStaticLight(l) || l.formId <= last)
            throw std::runtime_error("Invalid or unordered static light");
        last = l.formId;
    }
    std::uint64_t sum = 14695981039346656037ull;
    for (auto b : std::as_bytes(lights))
        sum = (sum ^ static_cast<std::uint8_t>(b)) * 1099511628211ull;
    return sum;
}

inline void SaveStaticLights(const std::filesystem::path& file, std::uint32_t worldId,
                             std::uint64_t order, std::span<const world::StaticLight> lights) {
    const auto checksum = LightChecksum(lights);
    io::Writer out(file);
    out.number(kLightMagic);
    out.number(1u);
    out.number(worldId);
    out.number(order);
    out.number(checksum);
    out.number(static_cast<std::uint32_t>(lights.size()));
    if (!lights.empty()) out.bytes(lights.data(), lights.size_bytes());
    out.finish();
}

inline std::vector<world::StaticLight> LoadStaticLights(const std::filesystem::path& file,
                                                      std::uint32_t worldId, std::uint64_t order) {
    io::Reader in(file);
    in.header(kLightMagic);
    if (in.number<std::uint32_t>() != worldId || in.number<std::uint64_t>() != order)
        throw std::runtime_error("Static lights world or load order mismatch");
    const auto checksum = in.number<std::uint64_t>();
    std::vector<world::StaticLight> lights(in.count(65536));
    if (!lights.empty()) in.bytes(lights.data(), sizeof(world::StaticLight) * lights.size());
    in.finish();
    if (LightChecksum(lights) != checksum) throw std::runtime_error("Static lights checksum mismatch");
    return lights;
}
}
