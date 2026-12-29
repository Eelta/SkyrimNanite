#pragma once
#include <atomic>
#include <cstdint>
#include <optional>
#include <utility>

namespace snan::skse::terrain {
// The render thread chooses a grid and validates the main accumulator.
// Culling workers only compare the camera pointer published for this view.
// No pointer is retained by reference or dereferenced by this class.
class Ownership {
public:
    using Grid = std::pair<std::int32_t, std::int32_t>;
    struct View {
        const void* root{};
        const void* camera{};
        bool operator==(const View&) const = default;
    };

    void Reset() noexcept {
        Close();
        lastMain_ = nullptr;
        lastView_ = {};
        lastFrame_ = 0;
        complete_.reset();
        incoming_.reset();
    }
    void Close() noexcept {
        camera_.store(nullptr, std::memory_order_release);
        grid_.reset();
        pending_ = {};
        attaching_ = false;
    }
    // An incoming strip can have its LAND attached while the game is
    // still loading references. Only extend an already drawn, contiguous
    // view. Never chain partial moves away from the last complete grid.
    [[nodiscard]] bool Incoming(std::uint64_t frame, View view, Grid center, Grid cell) const noexcept {
        const auto inside = [](Grid a, Grid b, int radius) {
            const auto dx = std::int64_t(a.first) - b.first, dy = std::int64_t(a.second) - b.second;
            return dx >= -radius && dx <= radius && dy >= -radius && dy <= radius;
        };
        return complete_ && lastMain_ && lastView_ == view && frame > lastFrame_ && frame - lastFrame_ == 1 &&
               (!incoming_ || *incoming_ == center) && inside(*complete_, center, 1) &&
               inside(center, cell, 2) && !inside(*complete_, cell, 2);
    }
    void Begin(std::uint64_t frame, View view, std::optional<Grid> ready, bool attaching = false) noexcept {
        if (!ready || !view.root || !view.camera) {
            Reset();
            return;
        }
        if (view != lastView_ || !lastMain_ || frame <= lastFrame_ || frame - lastFrame_ != 1) {
            Reset();
            pending_ = view;
            return;
        }
        Close();
        pending_ = view;
        grid_ = ready;
        attaching_ = attaching;
        camera_.store(view.camera, std::memory_order_release);
    }
    void End(std::uint64_t frame, const void* accumulator, bool success) noexcept {
        if (!success || !accumulator || !pending_.root) {
            Reset();
            return;
        }
        // A new accumulator can prime the next frame. It did not draw
        // this grid, so it cannot seed a partially attached move.
        const auto drawn = Selected(frame, accumulator);
        // Two different partial centers can each be adjacent to the
        // anchor but two cells apart from one another. Keep only the
        // first destination until it settles or the handoff is reset.
        incoming_ = attaching_ ? drawn : std::nullopt;
        if (!drawn || !attaching_) complete_ = drawn;
        lastFrame_ = frame;
        lastView_ = pending_;
        lastMain_ = accumulator;
        Close();
    }
    [[nodiscard]] bool OwnsCamera(const void* camera) const noexcept {
        return camera && camera_.load(std::memory_order_acquire) == camera;
    }
    [[nodiscard]] std::optional<Grid> Selected(std::uint64_t frame, const void* accumulator) const noexcept {
        return accumulator && accumulator == lastMain_ && frame > lastFrame_ && frame - lastFrame_ == 1
            ? grid_ : std::nullopt;
    }

private:
    std::atomic<const void*> camera_{};
    const void* lastMain_{};
    View lastView_{}, pending_{};
    std::uint64_t lastFrame_{};
    std::optional<Grid> grid_, complete_, incoming_;
    bool attaching_{};
};

// Only a descendant of the distant land root qualifies. Limit traversal
// even for a malformed scene graph with a parent cycle.
template<class Node>
[[nodiscard]] bool BelowRoot(const Node* node, const Node* root) noexcept {
    if (!root) return false;
    for (unsigned i = 0; node && i < 16; ++i, node = node->parent)
        if (node == root) return true;
    return false;
}

// Called under the CELL lock only for an incoming strip. LAND.geom can
// retain detached, unshaded copies after Skyrim attaches the real shapes.
// Walk down from the owning CELL instead. Use the raw mesh pointers only
// as identities until a matching child and parent link have been found.
template<class Node, class Landscape>
[[nodiscard]] unsigned RootedQuadrants(Node* cell, Node* const (&mesh)[4], Landscape landscape) noexcept {
    if (!cell || cell->GetAppCulled()) return 0;
    for (unsigned i = 0; i < 4; ++i) {
        if (!mesh[i] || mesh[i] == cell) return 0;
        for (unsigned j = 0; j < i; ++j)
            if (mesh[i] == mesh[j]) return 0;
    }
    unsigned mask = 0;
    bool found = false;
    for (const auto& link : cell->GetChildren()) {
        auto* entry = link.get();
        if (!entry || entry == cell || entry->parent != cell || entry->GetAppCulled()) continue;
        auto* group = entry->AsNode();
        if (!group || group->GetChildren().size() != 4) continue;
        unsigned attached = 0, visible = 0;
        for (const auto& child : group->GetChildren()) {
            auto* node = child.get();
            if (!node || node == group || node->parent != group) continue;
            for (unsigned i = 0; i < 4; ++i) {
                if (node != mesh[i]) continue;
                const auto bit = 1u << i;
                if (attached & bit) return 0;
                attached |= bit;
                // A stale identity could have been reused by a shape.
                // Always take the typed pointer from the attached child.
                auto* quadrant = node->AsNode();
                if (!quadrant || quadrant != mesh[i] || node->GetAppCulled()) break;
                unsigned count = 0;
                for (const auto& element : quadrant->GetChildren()) {
                    auto* shape = element.get();
                    if (shape && shape->parent == node && !shape->GetAppCulled() && landscape(*shape)) ++count;
                }
                if (count == 1) visible |= bit;
                break;
            }
        }
        if (!attached) continue;
        if (found || attached != 15) return 0;
        found = true;
        mask = visible;
    }
    return mask;
}
} // namespace snan::skse::terrain
