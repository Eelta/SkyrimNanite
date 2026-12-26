#pragma once

namespace snan::skse {
// Call after all SKSE plugins have loaded. Hotkeys work without the optional menu.
void RegisterPhotoMenu() noexcept;
} // namespace snan::skse
