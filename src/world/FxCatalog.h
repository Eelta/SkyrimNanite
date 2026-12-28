#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace snan::world {

enum class DistantFxKind : uint8_t {
    None = 0,
    Waterfall = 1,
    Rapids = 2,
    Fire = 3,
    Window = 4,
    Lamp = 5,
    FireGlow = 6, // Only additive cards. The opaque draw owns the hearth and embers.
};

enum FxMaterialFlags : uint32_t {
    kFxFlagNone = 0u,
    kFxFlagAdditive = 1u << 0u,       // SRC_ALPHA, ONE (otherwise SRC_ALPHA, INV_SRC_ALPHA)
    kFxFlagDoubleSided = 1u << 1u,    // Cull none
    kFxFlagGreyscaleColor = 1u << 2u, // Map source luminance through greyscale palette RGB
    kFxFlagGreyscaleAlpha = 1u << 3u, // Map source alpha/luminance through greyscale palette A
    kFxFlagUseFalloff = 1u << 4u,     // View-angle NdotV opacity falloff
    kFxFlagFalloffColor = 1u << 5u,   // Also apply falloff to RGB
    kFxFlagLit = 1u << 6u,            // Modulate by exterior Sun + Ambient (waterfalls/rapids)
    kFxFlagClampU = 1u << 7u,         // Clamp U instead of wrap
    kFxFlagClampV = 1u << 8u,         // Clamp V instead of wrap
    kFxFlagVertexColor = 1u << 9u,    // Multiply by vertex RGB
    kFxFlagVertexAlpha = 1u << 10u,   // Multiply by vertex A
    kFxFlagOpaqueEmissive = 1u << 11u,// BSLightingShaderProperty self-emissive coals/embers
    kFxFlagGlowMap = 1u << 12u,       // greyscaleSlice stores a BSLSP glow map (_g.dds)
    kFxFlagBillboardZ = 1u << 13u,    // Cylindrical Z-axis billboard (for fire flame cards)
    kFxFlagExternalWindow = 1u << 14u, // Additive pane lit by the placement's XEMI
    kFxFlagLampGlow = 1u << 15u,     // Only the luminous part of an alpha-tested lamp
};

// Strict path allowlist for distant FX extraction.
// Includes waterfalls, rapids, fires, selected cutout lamps and castle windows.
// Excludes atmospheric cards, wildlife, decals and city-wide glow proxies.
[[nodiscard]] DistantFxKind ClassifyDistantFxPath(std::string_view normalizedPath) noexcept;
[[nodiscard]] bool IsEligibleDistantFxPath(std::string_view normalizedPath) noexcept;
[[nodiscard]] bool IsDisallowedFxTexturePath(std::string_view normalizedPath) noexcept;

// 36 bytes per vertex, bit-exact mirror of FxGpuVertex in NaniteFx.hlsl.
struct FxVertex {
    float pos[3]{};
    float normal[3]{};
    float uv[2]{};
    uint32_t colorRgba8{0xFFFFFFFFu};
    bool operator==(const FxVertex&) const = default;
};
static_assert(sizeof(FxVertex) == 36);

// 64 bytes per material, bit-exact mirror of FxGpuMaterial in NaniteFx.hlsl.
struct FxMaterial {
    uint32_t flags{};
    uint32_t sourceSlice{};    // 0 = white fallback, 1..N = index into FxCatalog::textures + 1
    uint32_t greyscaleSlice{}; // 0 = none, 1..N = palette/glow slice in unified FxAtlas
    float alphaThreshold{};    // >0 enables alpha test on opaque/cutout embers
    float baseColor[4]{1.f, 1.f, 1.f, 1.f};
    float baseColorScale{1.f};
    float uvScroll[2]{0.f, 0.f}; // UV units/sec (U, V)
    float pad{};
    float falloff[4]{1.f, 0.f, 1.f, 0.f}; // startAngleCos, stopAngleCos, startOpacity, stopOpacity
    bool operator==(const FxMaterial&) const = default;
};
static_assert(sizeof(FxMaterial) == 64);

struct FxSubmesh {
    uint32_t materialIndex{};
    uint32_t vertexOffset{};
    uint32_t vertexCount{};
    uint32_t indexOffset{};
    uint32_t indexCount{};
    float pivot[3]{}; // Local billboard pivot for kFxFlagBillboardZ
    float aabbMin[3]{};
    float aabbMax[3]{};
    bool operator==(const FxSubmesh&) const = default;
};

struct FxAsset {
    uint32_t swldMeshIndex{};
    uint32_t kind{}; // DistantFxKind
    uint32_t firstSubmesh{};
    uint32_t submeshCount{};
    float boundsCenter[3]{};
    float boundsRadius{};
    bool operator==(const FxAsset&) const = default;
};

struct FxInstance {
    uint32_t formId{}; // Owning SWLD REFR. All FX for a hidden placement share this ID.
    uint32_t fxAssetIndex{};
    float pos[3]{};
    float rot[3]{};
    float scale{1.f};
    int32_t cellX{};
    int32_t cellY{};
    uint32_t enableParentFormId{};
    uint32_t enableParentFlags{};
    bool operator==(const FxInstance&) const = default;
};

struct FxTextureSlice {
    std::string path;          // Normalized virtual texture path
    std::vector<uint8_t> rgba; // textureSize * textureSize * 4 bytes (UNORM RGBA8)
    bool operator==(const FxTextureSlice&) const = default;
};

// Optional sidecar file `world.sfx` (SFX1 v1), saved beside world.swld.
// Completely self-contained (vertices, indices, materials, assets, instances, and
// smooth RGBA8 textures with zero preserveCutout distortion).
struct FxCatalog {
    uint64_t loadOrderHash{};
    uint32_t worldspaceFormId{};
    uint32_t textureSize{128u};
    std::vector<FxTextureSlice> textures; // Slice 1..N (slice 0 is implicit opaque white)
    std::vector<FxMaterial> materials;
    std::vector<FxVertex> vertices;
    std::vector<uint32_t> indices;
    std::vector<FxSubmesh> submeshes;
    std::vector<FxAsset> assets;
    std::vector<FxInstance> instances;
    bool operator==(const FxCatalog&) const = default;
};

void SaveFxCatalog(const std::filesystem::path& file, const FxCatalog& catalog);
FxCatalog LoadFxCatalog(const std::filesystem::path& file, uint64_t expectedHash, uint32_t expectedWorld);

} // namespace snan::world
