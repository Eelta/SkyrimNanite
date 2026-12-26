#pragma once

#include <array>
#include <cstdint>

namespace snan::world::test {
// All eight Skyrim master controls with both child polarities in the
// independent Tamriel fixture. These IDs are test inputs only.
struct ParentCase {
    std::uint32_t control, upstream;
    std::uint8_t inverse;
    std::uint32_t normalChildren, oppositeChildren;
};
inline constexpr std::array<ParentCase, 8> opposingParents{{
    {0x5efc2, 0x5eacd, 0, 10, 39}, {0x5efc3, 0x5eacd, 0, 10, 17},
    {0xfdad6, 0xfdad4, 1, 14, 1},  {0xfdada, 0xfdadc, 1, 2, 2},
    {0xfdae8, 0xfdae6, 1, 1, 13},  {0xfdb34, 0xfdb35, 1, 2, 5},
    {0xfdb39, 0xfdb37, 1, 1, 2},   {0xfdb3c, 0xfdb3a, 1, 1, 3}
}};
}
