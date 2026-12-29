#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace snan::skse::activecell {
enum class Family { Unknown, Rock, Architecture, Prop };

// The reference profile has mixed separators and case. Do not allocate or
// load models while the cell's reference collection is locked.
inline Family Classify(std::string_view path, bool propsOnly = false) noexcept {
    auto prefix = [&](std::string_view part, std::size_t pos = 0) {
        if (pos > path.size() || part.size() > path.size() - pos) return false;
        for (char c : part) {
            char ch = path[pos++];
            if (ch >= 'A' && ch <= 'Z') ch = char(ch + 'a' - 'A');
            if (ch == '/') ch = '\\';
            if (ch != c) return false;
        }
        return true;
    };
    if (prefix("meshes\\")) path.remove_prefix(7);
    // Props use a separate explicit request. Paths only nominate a STAT.
    // The same fixed-body, ownership, source and pass checks still apply.
    if (propsOnly) {
        if (!(prefix("clutter\\") || prefix("furniture\\")) || path.size() < 13 ||
            !prefix(".nif", path.size() - 4) || path.contains("..") || path.contains(':'))
            return Family::Unknown;
        const auto file = path.find_last_of("/\\") + 1;
        if (file >= path.size() - 4 || path[file] == '.') return Family::Unknown;
        return Family::Prop;
    }
    if (prefix("architecture\\")) return Family::Architecture;
    if (!prefix("landscape\\")) return Family::Unknown;
    for (std::size_t i = 10; i + 4 <= path.size(); ++i)
        if (prefix("rock", i) || prefix("cliff", i)) return Family::Rock;
    return Family::Unknown;
}

struct Placement {
    std::uintptr_t key{}, root{};
    std::uint32_t form{}, base{}, cell{}, radius{};
    Family family{};
    unsigned slot{};
    bool operator==(const Placement&) const = default;
};

// Cell attachment identity table. The keys can only be compared. They never
// supply a pointer to dereference. A duplicate cannot be assigned to either
// owner. Saturated buckets fail closed without losing earlier entries.
template<std::size_t N = 8192>
struct StaticOwners {
    static_assert(N > 1 && std::has_single_bit(N));
    static constexpr std::size_t probes = N < 32 ? N : 32;
    std::array<Placement, N> slots{};

    static std::size_t Hash(std::uintptr_t key) noexcept {
        return ((key >> 4) * 11400714819323198485ull) >> (64 - std::countr_zero(N));
    }

    bool Add(Placement value) noexcept {
        if (!value.key || !value.root || !value.form || !value.base || !value.cell || value.radius > 2 ||
            value.family == Family::Unknown || value.slot >= 25) return false;
        const auto first = Hash(value.key);
        for (std::size_t i = 0; i < probes; ++i) {
            auto& item = slots[(first + i) & (N - 1)];
            if (!item.key) {
                item = value;
                return true;
            }
            if (item.key == value.key) {
                item.form = 0;
                return false;
            }
        }
        return false;
    }

    const Placement* Find(std::uintptr_t key) const noexcept {
        if (!key) return nullptr;
        const auto first = Hash(key);
        for (std::size_t i = 0; i < probes; ++i) {
            const auto& item = slots[(first + i) & (N - 1)];
            if (!item.key) break;
            if (item.key == key) return item.form ? &item : nullptr;
        }
        return nullptr;
    }

    void Reset() noexcept { slots.fill({}); }
};

struct GridIdentity {
    struct Cell {
        std::uintptr_t cell{}, loaded{};
        unsigned form{}, radius{};
        bool operator==(const Cell&) const = default;
    };
    std::array<Cell, 25> cells{};
    std::uint64_t attachment{};
    int x{}, y{};
    bool operator==(const GridIdentity&) const = default;
};
struct OwnerIndex {
    StaticOwners<> lookup;
    GridIdentity published;
    bool ready{};

    bool Matches(const GridIdentity& live) const noexcept { return ready && published == live; }
    void Invalidate() noexcept { ready = false; }
};

enum class HintDecision { Inspect, Native, Deferred };

// Hints can only skip work. Even an address reused by a new object
// receives the original draw. Four consecutive slots reduce churn between
// unrelated shapes without turning a miss into an unbounded search.
template<std::size_t N = 8192>
struct NativeHints {
    struct Hint {
        std::uintptr_t shape{};
        std::uint64_t view{};
        std::uint32_t technique{}, window{};
    };
    std::array<Hint, N> slots{};
    static constexpr std::size_t ways = N < 4 ? N : 4;

    // Even the last supported frame plus a seven-slot offset fits a
    // 30-bit window. Source retries can expire without a pose change.
    static constexpr std::uint32_t sourceRetry = 1u << 31;

    // Spread repeat inspections across eight render frames. Zero disables
    // deferral, including when a long-running session exceeds this range.
    static constexpr std::uint32_t Window(std::uint64_t frame, std::size_t slot) noexcept {
        if (!frame || frame > UINT32_MAX) return 0;
        return 1u + static_cast<std::uint32_t>((frame + (slot & 7)) / 8);
    }

    HintDecision Lookup(std::uintptr_t shape, std::uint32_t technique, std::uint64_t view,
                        std::uint64_t movingFrame = 0, std::uint64_t frame = 0) const noexcept {
        const auto first = StaticOwners<N>::Hash(shape);
        for (std::size_t i = 0; i < ways; ++i) {
            const auto& h = slots[(first + i) & (N - 1)];
            if (!h.shape) break;
            if (shape != h.shape || h.technique != technique) continue;
            if (h.window & sourceRetry) {
                if (h.view == view && h.window == (sourceRetry | Window(frame, first)))
                    return HintDecision::Native;
                break;
            }
            if (!h.view || h.view == view) return HintDecision::Native;
            if (h.window && h.window == Window(movingFrame, first)) return HintDecision::Deferred;
            break;
        }
        return HintDecision::Inspect;
    }
    void SkipUntilChange(std::uintptr_t shape, std::uint32_t technique, std::uint64_t view = 0,
                         std::uint64_t movingFrame = 0) noexcept {
        if (!shape) return;
        const auto first = StaticOwners<N>::Hash(shape);
        Remember(first, {shape, view, technique, Window(movingFrame, first)});
    }
    void RetrySource(std::uintptr_t shape, std::uint32_t technique, std::uint64_t view,
                     std::uint64_t frame) noexcept {
        if (!shape) return;
        const auto first = StaticOwners<N>::Hash(shape);
        if (const auto window = Window(frame, first))
            Remember(first, {shape, view, technique, sourceRetry | window});
    }
    void Reset() noexcept { slots.fill({}); }

private:
    void Remember(std::size_t first, Hint hint) noexcept {
        for (std::size_t i = 0; i < ways; ++i) {
            auto& h = slots[(first + i) & (N - 1)];
            if (!h.shape || (h.shape == hint.shape && h.technique == hint.technique)) {
                h = hint;
                return;
            }
        }
        slots[first] = hint;
    }
};
} // namespace snan::skse::activecell
