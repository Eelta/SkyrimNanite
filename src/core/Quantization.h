#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>

namespace snan
{
    inline std::uint16_t FloatToHalf(float value) noexcept
    {
        const std::uint32_t bits = std::bit_cast<std::uint32_t>(value);
        const std::uint32_t sign = (bits >> 16u) & 0x8000u;
        const std::int32_t exp = static_cast<std::int32_t>((bits >> 23u) & 0xFFu) - 127 + 15;
        std::uint32_t mant = bits & 0x007FFFFFu;

        if (exp <= 0) {
            if (exp < -10) {
                return static_cast<std::uint16_t>(sign);
            }
            mant |= 0x00800000u;
            const std::uint32_t shift = static_cast<std::uint32_t>(14 - exp);
            const std::uint32_t roundBit = 1u << (shift - 1u);
            mant = (mant + roundBit) >> shift;
            return static_cast<std::uint16_t>(sign | mant);
        }
        if (exp >= 31) {
            if (exp == 128 + 15 && mant != 0u) {
                return static_cast<std::uint16_t>(sign | 0x7E00u); // NaN
            }
            return static_cast<std::uint16_t>(sign | 0x7C00u); // Inf
        }

        // Round-to-nearest
        mant += 0x00001000u;
        if (mant & 0x00800000u) {
            mant = 0u;
            const std::int32_t newExp = exp + 1;
            if (newExp >= 31) {
                return static_cast<std::uint16_t>(sign | 0x7C00u);
            }
            return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(newExp) << 10u));
        }
        return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exp) << 10u) | (mant >> 13u));
    }

    inline float HalfToFloat(std::uint16_t h) noexcept
    {
        const std::uint32_t sign = static_cast<std::uint32_t>(h & 0x8000u) << 16u;
        const std::uint32_t exp = (h >> 10u) & 0x1Fu;
        const std::uint32_t mant = h & 0x03FFu;

        std::uint32_t out = 0u;
        if (exp == 0u) {
            if (mant == 0u) {
                out = sign;
            } else {
                std::uint32_t m = mant;
                std::int32_t e = -14;
                while ((m & 0x0400u) == 0u) {
                    m <<= 1u;
                    --e;
                }
                m &= ~0x0400u;
                out = sign | (static_cast<std::uint32_t>(e + 127) << 23u) | (m << 13u);
            }
        } else if (exp == 31u) {
            out = sign | 0x7F800000u | (mant << 13u);
        } else {
            out = sign | ((exp + (127u - 15u)) << 23u) | (mant << 13u);
        }
        return std::bit_cast<float>(out);
    }

    inline std::uint32_t PackHalf2(float u, float v) noexcept
    {
        return static_cast<std::uint32_t>(FloatToHalf(u)) |
               (static_cast<std::uint32_t>(FloatToHalf(v)) << 16u);
    }

    inline std::array<float, 2> UnpackHalf2(std::uint32_t packed) noexcept
    {
        return {
            HalfToFloat(static_cast<std::uint16_t>(packed & 0xFFFFu)),
            HalfToFloat(static_cast<std::uint16_t>((packed >> 16u) & 0xFFFFu))
        };
    }

    inline std::int16_t FloatToSnorm16(float v) noexcept
    {
        const float clamped = std::clamp(v, -1.0f, 1.0f);
        return static_cast<std::int16_t>(std::lround(clamped * 32767.0f));
    }

    inline float Snorm16ToFloat(std::int16_t v) noexcept
    {
        return std::max(-1.0f, static_cast<float>(v) / 32767.0f);
    }

    // Unit-vector octahedral encode into snorm16x2 (matches HLSL DecodeOctahedralSnorm16 bit-for-bit).
    inline std::uint32_t EncodeOctahedralSnorm16(float nx, float ny, float nz) noexcept
    {
        const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
        if (len > 1e-8f) {
            nx /= len;
            ny /= len;
            nz /= len;
        } else {
            nx = 0.0f;
            ny = 0.0f;
            nz = 1.0f;
        }

        const float invL1 = 1.0f / (std::abs(nx) + std::abs(ny) + std::abs(nz));
        float ox = nx * invL1;
        float oy = ny * invL1;
        if (nz < 0.0f) {
            const float oldX = ox;
            const float oldY = oy;
            ox = (1.0f - std::abs(oldY)) * (oldX >= 0.0f ? 1.0f : -1.0f);
            oy = (1.0f - std::abs(oldX)) * (oldY >= 0.0f ? 1.0f : -1.0f);
        }

        const std::uint16_t ux = static_cast<std::uint16_t>(FloatToSnorm16(ox));
        const std::uint16_t uy = static_cast<std::uint16_t>(FloatToSnorm16(oy));
        return static_cast<std::uint32_t>(ux) | (static_cast<std::uint32_t>(uy) << 16u);
    }

    inline std::array<float, 3> DecodeOctahedralSnorm16(std::uint32_t packed) noexcept
    {
        const auto sx = static_cast<std::int16_t>(packed & 0xFFFFu);
        const auto sy = static_cast<std::int16_t>((packed >> 16u) & 0xFFFFu);
        float ox = Snorm16ToFloat(sx);
        float oy = Snorm16ToFloat(sy);
        float oz = 1.0f - std::abs(ox) - std::abs(oy);
        if (oz < 0.0f) {
            const float oldX = ox;
            const float oldY = oy;
            ox = (1.0f - std::abs(oldY)) * (oldX >= 0.0f ? 1.0f : -1.0f);
            oy = (1.0f - std::abs(oldX)) * (oldY >= 0.0f ? 1.0f : -1.0f);
        }
        const float len = std::sqrt(ox * ox + oy * oy + oz * oz);
        if (len > 1e-8f) {
            ox /= len;
            oy /= len;
            oz /= len;
        }
        return { ox, oy, oz };
    }

    inline std::uint32_t PackRgba8(float r, float g, float b, float a) noexcept
    {
        auto toByte = [](float c) noexcept -> std::uint32_t {
            return static_cast<std::uint32_t>(std::lround(std::clamp(c, 0.0f, 1.0f) * 255.0f));
        };
        return toByte(r) | (toByte(g) << 8u) | (toByte(b) << 16u) | (toByte(a) << 24u);
    }

    inline std::uint32_t PackTriangle(std::uint8_t i0, std::uint8_t i1, std::uint8_t i2) noexcept
    {
        return static_cast<std::uint32_t>(i0) |
               (static_cast<std::uint32_t>(i1) << 8u) |
               (static_cast<std::uint32_t>(i2) << 16u);
    }

    inline std::uint32_t PackConeSnorm8(std::int8_t ax, std::int8_t ay, std::int8_t az, std::int8_t cutoff) noexcept
    {
        return static_cast<std::uint32_t>(static_cast<std::uint8_t>(ax)) |
               (static_cast<std::uint32_t>(static_cast<std::uint8_t>(ay)) << 8u) |
               (static_cast<std::uint32_t>(static_cast<std::uint8_t>(az)) << 16u) |
               (static_cast<std::uint32_t>(static_cast<std::uint8_t>(cutoff)) << 24u);
    }
}
