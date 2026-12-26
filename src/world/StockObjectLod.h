#pragma once

#include <cstddef>
#include <filesystem>

namespace snan::world {
// Copy just the installed game's Tamriel object blocks into a new scratch
// directory. The MO2 builder verifies the complete set before publication.
std::size_t StageStockObjectLod(const std::filesystem::path& archive, const std::filesystem::path& output);
}
