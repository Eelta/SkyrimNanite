#pragma once

#include <cstdint>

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
    };
}
