#pragma once
#include <cstdint>
#include <filesystem>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

namespace snan::world {
class VirtualFileSystem;
struct Mo2Profile;
}

namespace snan::pipeline {
// Local freshness data. A path records either the winning loose file or its
// absence (so a later loose override of a BSA member is detected as well).
struct ProfileSources {
    struct Entry {
        std::string path;
        uint64_t volume{}, index{}, size{}, written{}, changed{};
        bool operator==(const Entry&) const = default;
    };
    uint64_t loadOrderHash{}, started{}; // started is cook-only, never serialized
    uint32_t world{};
    std::vector<Entry> plugins, archives, assets;
    std::vector<std::string> full, light;
};

// Capture identity without reading the payload. Only a genuinely missing
// optional file may yield an entry containing just its normalized name.
ProfileSources::Entry IdentifyProfileFile(std::string name, const std::filesystem::path& file,
                                           bool optional = false);
// Preserve the order of the backing files. A cancelled scan returns no identities.
std::vector<ProfileSources::Entry> IdentifyCookedMeshes(std::span<const std::filesystem::path> files,
                                                        bool allowMissing, std::stop_token stop = {});
// Same 100 ns FILETIME clock as Entry::changed.
uint64_t ProfileTimestamp() noexcept;
ProfileSources BeginProfileSources(const world::Mo2Profile& profile);
// For a profile whose archives were not known yet.
void AddProfileArchives(ProfileSources& sources, const world::Mo2Profile& profile);
void CaptureProfileAssets(ProfileSources& sources, const world::VirtualFileSystem& vfs,
                          std::span<const std::string> paths);
// Bind the table to the specific placement, geometry and optional control/material
// manifests. An external SWLD is permitted when cooking an already scanned world.
void SaveProfileSources(const std::filesystem::path& file, const ProfileSources& sources,
                        const std::filesystem::path& swld = {});
ProfileSources LoadProfileSources(const std::filesystem::path& file, const std::filesystem::path& swld = {});
// Offline verifies the interleaved plugin order and mounted BSA list as well.
void CheckMountedSources(const ProfileSources& expected, const world::Mo2Profile& profile,
                         const world::VirtualFileSystem& vfs);
// Exact also compares file IDs and change times. SizeAndTime reads the directory entry only, which is
// much faster below a virtual file system, and accepts a file that was linked or copied again.
enum class SourceMatch { Exact, SizeAndTime };
// On the loader thread, open the game's virtual Data paths. No engine calls.
void CheckLiveSources(const ProfileSources& expected, const std::filesystem::path& data,
                      std::span<const std::string> full, std::span<const std::string> light,
                      std::stop_token stop = {}, SourceMatch match = SourceMatch::Exact);
// The same files without the plugin slots, for use before the engine has any. Returns the first
// difference, or nothing.
std::string FirstChangedSource(const ProfileSources& expected, const std::filesystem::path& data);
// Verify live sources and cooked mesh identities in one parallel pass on exterior
// return. Throws on stale sources or concurrent mesh writes; returns false if any
// cooked mesh identity changed (requiring a cache reload) or if stop was requested.
bool CheckLiveSourcesAndMeshes(const ProfileSources& expected, const std::filesystem::path& data,
                               std::span<const std::string> full, std::span<const std::string> light,
                               std::span<const std::filesystem::path> meshes,
                               std::span<const ProfileSources::Entry> expectedMeshes,
                               uint64_t started, std::stop_token stop = {},
                               SourceMatch match = SourceMatch::Exact);
} // namespace snan::pipeline
