#pragma once
#include <cstdint>

namespace snan::skse {
// A completed main view. Counts cover clustered geometry, excluding grass and LAND.
struct RasterStatus {
    enum class Mode { Waiting, Hardware, Nvapi, Sm5, Coverage };
    Mode mode{};
    std::uint32_t software{}, hardware{};
};
} // namespace snan::skse
