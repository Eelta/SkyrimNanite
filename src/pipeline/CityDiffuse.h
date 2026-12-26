#pragma once

#include <cstdint>
#include <span>
#include <string_view>

namespace snan::pipeline::city
{
// Coordinates are pixel edges of the original 256 x 256 LOD sheet. Period,
// phase and tint come from matching the retail LOD to the retail materials.
// Only panels with an unambiguous match are eligible. Do not use detail alpha
// (often height or gloss) or replace the hand-painted LOD normals.
struct Panel
{
    std::string_view detail;
    uint32_t x, y, width, height;
    float repeatX, repeatY, offsetX, offsetY, gain;
    uint32_t detailWidth, detailHeight; // First retained mip. The longer axis is 256.
    uint64_t retail, cleaned;
    constexpr bool sameMaterial(const Panel &other) const noexcept
    {
        return detail == other.detail && retail == other.retail && cleaned == other.cleaned &&
               detailWidth == other.detailWidth && detailHeight == other.detailHeight;
    }
};
struct Sheet
{
    std::string_view diffuse, normal;
    uint64_t retail, retailNormal, cleaned, cleanedNormal;
    std::span<const Panel> panels;
    constexpr bool matches(uint64_t rgb, uint64_t n) const noexcept
    {
        return (rgb == retail && n == retailNormal) || (rgb == cleaned && n == cleanedNormal);
    }
};

inline constexpr Panel roof[] = {
    {R"(textures\architecture\whiterun\wrdragontile01.dds)", 128, 0, 115, 128,
     115.f / 39.288f, 128.f / 34.544f, -3.718f / 39.288f, -3.164f / 34.544f, .945f,
     256, 256, 0x5A3DDBFAC947BD85ull, 0xF5FA34A6B6E7284Bull},
    // Separate UV registrations of one vertical beam on the original proxy sheet.
    {R"(textures\architecture\whiterun\wrwoodbeam01.dds)", 244, 0, 11, 58,
     -11.f / 31.323f, -58.f / 71.256f, -16.690f / 31.323f, -3.456f / 71.256f, .936f,
     128, 256, 0x95887A1A8FA99054ull, 0xF3AA1B18E41D461Aull},
    {R"(textures\architecture\whiterun\wrwoodbeam01.dds)", 244, 58, 11, 70,
     -11.f / 31.488f, -70.f / 70.604f, -9.262f / 31.488f, -6.064f / 70.604f, .942f,
     128, 256, 0x95887A1A8FA99054ull, 0xF3AA1B18E41D461Aull},
    {R"(textures\architecture\whiterun\wrwoodbeam01.dds)", 244, 128, 12, 128,
     -12.f / 29.777f, -128.f / 61.963f, -9.108f / 29.777f, -6.502f / 61.963f, .975f,
     128, 256, 0x95887A1A8FA99054ull, 0xF3AA1B18E41D461Aull},
};
inline constexpr Panel district[] = {
    {R"(textures\architecture\whiterun\wrstonefloor02.dds)", 0, 128, 128, 32, 4, 1, -.5f, -1.f / 3, .87f,
     256, 256, 0xE6FB930CCA9A762Bull, 0x450BDCD14D69D000ull},
    {R"(textures\architecture\whiterun\wrfieldgrass01.dds)", 0, 160, 128, 75, 4, 75.f / 32, -.5f, -1.f / 3, .87f,
     256, 256, 0xC9B24470441D35C1ull, 0x81244D3D80B2361Aull},
    {R"(textures\architecture\whiterun\wrstonebase02.dds)", 0, 235, 128, 21, 2, 21.f / 32, -.5f, 25.75f / 32, .87f,
     256, 128, 0x51CF60DC50FC0EA0ull, 0x574D9946E6683F12ull},
    {R"(textures\architecture\whiterun\wrwoodbeam02.dds)", 116, 0, 11, 128,
     -11.f / 53.456f, 128.f / 61.338f, -21.429f / 53.456f, 33.036f / 61.338f, .829f,
     128, 256, 0xF115DAFA0F3FEF0Dull, 0x2E14F95E490646A7ull},
};
inline constexpr Sheet sheets[] = {
    {R"(textures\lod\wrbuildingslod01.dds)", R"(textures\lod\wrbuildingslod01_n.dds)",
     0x3D3AB4A55BE825E4ull, 0x3277F863371FF2ADull, 0x41092DFC020CB4B3ull, 0xE86874B4134E7586ull, roof},
    {R"(textures\lod\wrbuildingslod02.dds)", R"(textures\lod\wrbuildingslod02_n.dds)",
     0x8B267C4E4AAFA737ull, 0x20D7183137B4245Cull, 0x6FE42D5A7290118Full, 0x65B83BCA36E73A7Eull, district},
};

constexpr const Sheet *findSheet(std::string_view path, uint32_t size) noexcept
{
    if (size == 256 || size == 512)
        for (const auto &sheet : sheets)
            if (path == sheet.diffuse) return &sheet;
    return nullptr;
}
} // namespace snan::pipeline::city
