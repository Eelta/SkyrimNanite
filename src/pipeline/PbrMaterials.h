// PBR source selection for the Nanite world cooker.
//
// PGLite/TruePBR patches a NIF when the game loads it: the mesh keeps its
// vanilla paths on disk, while the loaded shapes show textures\pbr\... twins
// chosen by PBRNifPatcher\*.json. The Nanite cooker reads the original NIF
// files, so it has to apply the same material choice before building the SNAN
// asset. This MVP resolves diffuse, normal and the other texture-set slots and
// writes the selected paths into the existing SnanMaterialRecord fields. The
// SNAN binary layout therefore does not change; only the cook recipe does.
//
// Supported matcher fields mirror lodlite's Pglite TruePBR port: texture /
// match_diffuse / match_normal, path_contains, nif_filter, rename, match1..8,
// slot1..8, delete (recorded, never removes geometry), the lock_* switches,
// emissive / parallax / cubemap / coat_normal / fuzz / subsurface and slotN.
// Missing candidate textures are rejected, and the winning config is ranked by
// MO2 priority and the shape's own texture owner as PGLite does.
#pragma once
#include "core/DagBuilder.h"
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace snan::world
{
class VirtualFileSystem;
}

namespace snan::pipeline
{
// Enabled MO2 mod roots in priority order, highest first. `name` is the MO2
// folder name used by PGLite's modrules.json; an empty name marks stock data.
struct PbrModRoot
{
    std::string name;
    std::filesystem::path path;
};

struct PbrMaterialStats
{
    bool active = false;
    std::size_t configFiles = 0;
    std::size_t configs = 0;
    std::size_t entries = 0;
    std::uint64_t shapesExamined = 0;
    std::uint64_t shapesPatched = 0;
    std::uint64_t diffuseChanged = 0;
    std::uint64_t normalChanged = 0;
    std::uint64_t skippedBlockedPath = 0;
    std::uint64_t skippedMissingTexture = 0;
    std::uint64_t skippedDeleteEntry = 0;
};

class PbrMaterialRules
{
  public:
    struct Impl;
    enum class Mode
    {
        Auto, // Active when PGLite.dll is installed in an enabled root.
        On,   // Always load PBRNifPatcher configs under the supplied roots.
        Off
    };

    [[nodiscard]] static std::unique_ptr<PbrMaterialRules> Create(
        const world::VirtualFileSystem &textures, std::span<const PbrModRoot> roots, Mode mode,
        std::string *outError = nullptr, std::string *outReport = nullptr);
    ~PbrMaterialRules();
    PbrMaterialRules(const PbrMaterialRules &) = delete;
    PbrMaterialRules &operator=(const PbrMaterialRules &) = delete;

    [[nodiscard]] bool active() const noexcept;
    [[nodiscard]] std::uint64_t key() const noexcept;
    [[nodiscard]] PbrMaterialStats stats() const noexcept;
    [[nodiscard]] std::string summary() const;

    // Paths in NIFs are virtual paths ("meshes\\..."). PGLite's default
    // blocklist skips cameras, DynDOLOD, LOD and marker meshes.
    [[nodiscard]] bool patchable(std::string_view meshPath) const;

    // Thread-safe. Applies PGLite's surviving config candidate to each shape
    // and updates the SnanMaterialRecord slots used by WorldCooker/atlas bake.
    std::size_t Apply(std::string_view meshPath, std::span<RawSubmeshInput> shapes) const;

  private:
    explicit PbrMaterialRules(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};
} // namespace snan::pipeline
