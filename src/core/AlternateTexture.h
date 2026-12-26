#pragma once
#include <cstdint>
#include <string>

namespace snan {
// Resolved Skyrim MODS entry. File-local and runtime form IDs never enter
// an asset key. Paths describe the entire supported replacement texture set.
struct AlternateTexture {
    std::uint32_t index{};
    std::string shape;
    std::string diffuse, normal, mask, environment;
    bool operator==(const AlternateTexture&) const = default;
};
}
