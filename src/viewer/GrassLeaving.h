#pragma once
#include <cstddef>
#include <cstdint>

namespace snan::viewer {
// A cell whose grass thins out over the game's own.
struct GrassLeaving {
    std::uint32_t cell; // bit in the cell mask
    float keep;         // share of the plants still drawn, 0 to 1
};
inline constexpr std::size_t kMaxGrassLeaving = 32;
} // namespace snan::viewer
