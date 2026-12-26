#pragma once
#include "core/DagBuilder.h"
#include "core/AlternateTexture.h"
#include <span>
#include <string_view>

namespace snan
{
struct NifLoadOptions
{
    bool skipHidden = true;
    bool skipEditorMarkers = true;
    bool skipCollision = true;
    bool skipSkinned = true;
    bool skipAlphaBlendedOnly = true;
    // Optional per-load counter, incremented even if all triangles were filtered.
    uint32_t *strippedAlphaBlended = nullptr;
    // Reject the whole variant on any ambiguous match. Entries use original NIF shape ordinals.
    std::span<const AlternateTexture> alternateTextures{};
    // Landscape variants can skip hidden / blend-only shapes while keeping their ordinals.
    // A returned submesh whose name matches an entry has that exact texture set applied.
    bool landscapeAlternates = false;
    // The grass shader reads raw mesh UVs. Some packs leave a zero scale in the property.
    bool grass = false;
    // Optional integrated-cook veto for standalone exterior shells.
    bool requireRigidShell = false;
    // Optional per-submesh rigid cyclic spin metadata, written 1:1 with outSubmeshes.
    std::vector<RigidSpin> *outSubmeshSpins = nullptr;
};

struct LandscapeVariant
{
    std::span<const AlternateTexture> textures;
    std::vector<RawSubmeshInput> shapes; // Names and materials only.
    std::string error;
};
// Decode one mesh and validate every alternative against that same source.
[[nodiscard]] std::uint64_t InspectLandscapeVariants(std::span<const std::uint8_t> bytes,
                                                     std::span<LandscapeVariant> variants);

// Fast header check: true iff raw NIF bytes reference NiTransformData or NiKeyframeData.
[[nodiscard]] bool NifHasTransformAnimationData(std::span<const std::uint8_t> bytes) noexcept;

[[nodiscard]] bool LoadNifFromMemory(std::span<const std::uint8_t> bytes, std::string_view debugName,
                                     const NifLoadOptions &options, std::vector<RawSubmeshInput> &outSubmeshes,
                                     std::uint64_t &outSourceHash, std::string *outError = nullptr);

// For callers that already hashed the input or need only the decoded shapes.
[[nodiscard]] bool LoadNifFromMemory(std::span<const std::uint8_t> bytes, std::string_view debugName,
                                     const NifLoadOptions &options, std::vector<RawSubmeshInput> &outSubmeshes,
                                     std::string *outError = nullptr);

[[nodiscard]] bool LoadNif(const std::filesystem::path &path, const NifLoadOptions &options,
                           std::vector<RawSubmeshInput> &outSubmeshes, std::uint64_t &outSourceHash,
                           std::string *outError = nullptr);
} // namespace snan
