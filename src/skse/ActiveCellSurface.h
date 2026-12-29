#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace snan::skse::activecell {
// Validate a committed single-object draw only after both live submissions.
// For reverse depth, other primary objects may be closer. A farther scene
// depth than the object's own prepass cannot hide the missing fragment.
struct LiveSurface {
    unsigned visible{}, occluded{}, behind{}, holes{};
    std::array<unsigned, 8> mismatch{};
    std::array<unsigned, 4> rgba{};
    unsigned writeMask{}, changedDepth{}, changedStencil{};

    // Both inputs are D32S8 readbacks. Classify a pixel once, before
    // reusing the two readback vectors for the eight color targets.
    bool Classify(std::span<const std::byte> objectDepth, std::span<const std::byte> scene,
                  std::span<std::uint8_t> mask) noexcept {
        *this = {};
        if (objectDepth.empty() || objectDepth.size() % 8 || objectDepth.size() != scene.size() ||
            mask.size() != scene.size() / 8) return false;
        for (std::size_t i = 0; i < mask.size(); ++i) {
            float object{}, surface{};
            std::memcpy(&object, objectDepth.data() + i * 8, 4);
            std::memcpy(&surface, scene.data() + i * 8, 4);
            if (!(object >= 0 && object <= 1 && surface >= 0 && surface <= 1)) return false;
            mask[i] = object != 0 && object == surface;
            if (!object) continue;
            if (surface > object) ++occluded;
            else if (surface < object) ++behind;
            else ++visible;
        }
        return true;
    }

    bool UnchangedDepth(std::span<const std::byte> before, std::span<const std::byte> after) noexcept {
        if (before.empty() || before.size() % 8 || before.size() != after.size()) return false;
        changedDepth = changedStencil = 0;
        for (std::size_t i = 0; i < before.size(); i += 8) {
            changedDepth += std::memcmp(before.data() + i, after.data() + i, 4) != 0;
            changedStencil += before[i + 4] != after[i + 4];
        }
        return true;
    }

    // For RGB-only RT0 writes, scratch alpha contains the clear sentinel.
    // Verify the original scene alpha survived, including on black pixels.
    bool Compare(unsigned slot, unsigned bytes, std::span<const std::uint8_t> mask,
                 std::span<const std::byte> scratch, std::span<const std::byte> live,
                 std::span<const std::byte> inherited = {}) noexcept {
        if (slot >= mismatch.size() || !bytes || bytes > 8 || mask.empty() ||
            scratch.size() % bytes || scratch.size() / bytes != mask.size() ||
            live.size() != scratch.size()) return false;
        if (!slot) {
            if (bytes != 8 || (writeMask != 7 && writeMask != 15) ||
                (writeMask == 7 && inherited.size() != scratch.size())) return false;
            holes = 0;
            rgba = {};
        }
        unsigned changed = 0;
        for (std::size_t i = 0, j = 0; i < mask.size(); ++i, j += bytes) {
            if (!mask[i]) continue;
            if (slot) {
                changed += std::memcmp(scratch.data() + j, live.data() + j, bytes) != 0;
                continue;
            }
            std::uint16_t red{};
            std::memcpy(&red, scratch.data() + j, 2);
            holes += red == 0xfbff;
            bool any = false;
            for (unsigned c = 0; c < 4; ++c) {
                const auto& expected = c == 3 && writeMask == 7 ? inherited : scratch;
                const auto offset = j + c * 2;
                const bool different = std::memcmp(expected.data() + offset, live.data() + offset, 2) != 0;
                rgba[c] += different;
                any |= different;
            }
            changed += any;
        }
        mismatch[slot] = changed;
        return true;
    }
};
} // namespace snan::skse::activecell
