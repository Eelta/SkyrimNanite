#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace snan
{
    inline constexpr std::uint32_t kSgrsMagic = 0x53524753u; // "SGRS"
    inline constexpr std::uint32_t kSgrsVersion = 2u; // version 1 has positions and UVs only, and still loads
    inline constexpr std::uint32_t kMaxSgrsMeshes = 255u;

    // GPU grass vertex (tiny; ~87 grass NIFs total < 64 KB).
    struct SgrsGrassVertex
    {
        float pos[3];
        std::uint32_t uvHalf; // f16x2 UVs matching Quantization.h PackHalf2
        std::uint32_t color = 0xffffffffu; // painted RGB, height within the clump in alpha
        std::uint32_t normal = 0u;         // octahedral snorm16x2. Zero is straight up.
        std::uint32_t clump = 0u;          // same, from a pivot below the root of the clump
    };
    static_assert(sizeof(SgrsGrassVertex) == 28);

    inline constexpr std::uint32_t kSgrsMeshComplex = 1u;         // the sheet stacks a normal map below the diffuse
    inline constexpr std::uint32_t kSgrsMeshSphereNormals = 2u;   // authored rounded normals, used from both sides
    inline constexpr std::uint32_t kSgrsMeshUncroppedComplex = 4u;// atlas kept full height (shared with world objects); shader halves V

    // 16-byte GPU grass instance (compact; mirrors HLSL SgrsGrassInstance).
    struct alignas(16) SgrsGrassInstance
    {
        float pos[3];         // Skyrim world-space position
        std::uint32_t packed; // bits 0..7: meshIndex, 8..15: yaw [0..2pi), 16..23: scale [0.25..2.25], 24..31: brightness [0..1.5]
    };
    static_assert(sizeof(SgrsGrassInstance) == 16);

    struct SgrsMeshRecord
    {
        std::string nifPath;
        std::string diffusePath;
        float alphaThreshold = 0.5f;
        float boundingRadius = 64.0f;
        std::uint32_t vertexOffset = 0u;
        std::uint32_t vertexCount = 0u;
        std::uint32_t indexOffset = 0u;
        std::uint32_t indexCount = 0u;
        std::uint32_t flags = 0u;
    };

    struct SgrsCellRecord
    {
        std::int32_t cellX = 0;
        std::int32_t cellY = 0;
        std::uint32_t instanceOffset = 0u;
        std::uint32_t instanceCount = 0u;
        float aabbMin[3] = { 0.0f, 0.0f, 0.0f };
        float aabbMax[3] = { 0.0f, 0.0f, 0.0f };
    };

    struct SgrsGrassCache
    {
        std::vector<SgrsMeshRecord> meshes;
        std::vector<SgrsGrassVertex> vertices;
        std::vector<std::uint32_t> indices;
        std::vector<SgrsCellRecord> cells;
        std::vector<SgrsGrassInstance> instances;
    };

    inline std::uint32_t PackGrassInstanceMeta(
        std::uint8_t meshIndex,
        float yawRadians,
        float scale,
        float brightness) noexcept
    {
        constexpr float kTwoPi = 6.28318530717958647692f;
        // atan2 already returns a yaw in [-pi, pi].
        float wrapped = std::abs(yawRadians) < kTwoPi ? yawRadians : std::fmod(yawRadians, kTwoPi);
        if (wrapped < 0.0f) {
            wrapped += kTwoPi;
        }
        // Round the nonnegative float as lround does. Add in double so that
        // a value immediately below a half step cannot round up to the tie.
        const auto byte = [](float value) {
            const float scaled = std::clamp(value, 0.0f, 1.0f) * 255.0f;
            return scaled > 0 ? static_cast<std::uint32_t>(double(scaled) + 0.5) : 0u;
        };
        const auto yawByte = byte(wrapped / kTwoPi);
        const auto scaleByte = byte((scale - 0.25f) / 2.0f);
        const auto brightByte = byte(brightness / 1.5f);
        return static_cast<std::uint32_t>(meshIndex) |
               (yawByte << 8u) |
               (scaleByte << 16u) |
               (brightByte << 24u);
    }

    [[nodiscard]] bool SaveSgrsFile(
        const std::filesystem::path& path,
        const SgrsGrassCache& cache,
        std::string* outError = nullptr);

    [[nodiscard]] bool LoadSgrsFile(
        const std::filesystem::path& path,
        SgrsGrassCache& outCache,
        std::string* outError = nullptr,
        bool withInstances = true); // Without them, only their numbers per cell are known.
}
