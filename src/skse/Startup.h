#pragma once
#include "Config.h"
#include "autocook/AutoCook.h"

namespace snan::skse {
// Decided once, before the game creates its window.
struct Startup {
    std::filesystem::path ini, own;     // The mod's settings and the player's choices for this mod list
    std::filesystem::path cache;        // Folder with 0000003C and so on. Empty reads the one in Data.
    std::filesystem::path profile;      // Folder of this mod list, for a new build
    std::optional<autocook::Record> build;
    std::string status;                 // One line for the settings panel
    Environment environment;
    bool automatic{};                   // This plugin looks after the cache
};
// Compares the build of this mod list with the installed files and has it built when needed. Shows the
// builder's window and waits for it. Never throws.
Startup PrepareDistance(const std::filesystem::path& gameFolder, const std::filesystem::path& ini);
// A renamed D3D11 proxy also answers to ENB's own functions.
bool EnbLoaded();
} // namespace snan::skse
