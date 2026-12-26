#pragma once

#include "viewer/ParentVisibility.h"
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <map>
#include <optional>
#include <set>
#include <string_view>

namespace snan::skse {
// Resolve both records through the plugin that owns the FormID, even when
// the winning override came from another file. Full and light local IDs
// have different widths. A missing or converted plugin is not a match.
struct LiveParent {
    std::uint32_t reference{}, base{};
};

template <class Lookup>
std::vector<LiveParent> BindParents(const world::ParentCatalog& catalog, Lookup&& lookup) {
    constexpr std::uint32_t lightStart = 0xfe000000u;
    std::map<std::uint32_t, std::uint32_t> remap;
    std::set<std::uint32_t> used;
    for (const auto& [prefix, file] : catalog.owners) {
        const auto live = lookup(std::string_view(file), prefix >= lightStart);
        if (!live || *live >= 0xff000000u || world::ParentOwnerSlot(*live) != *live ||
            (*live >= lightStart) != (prefix >= lightStart))
            continue;
        if (!used.insert(*live).second)
            return {}; // An ambiguous map cannot identify any parent reliably.
        remap.emplace(prefix, *live);
    }
    auto translate = [&](std::uint32_t id) -> std::uint32_t {
        const auto slot = world::ParentOwnerSlot(id);
        const auto local = id ^ slot;
        const auto owner = remap.find(slot);
        return local && owner != remap.end() ? owner->second | local : 0;
    };
    std::vector<LiveParent> result;
    result.reserve(catalog.parents.size());
    for (const auto& p : catalog.parents)
        result.push_back({translate(p.formId), translate(p.baseFormId)});
    return result;
}

struct ParentReading {
    std::uint32_t base{};
    bool persistent{}, deleted{}, disabled{};
};

// The ordinary catalog intentionally keeps fallback values. This separate
// path requires every owner and every current marker, in role order. A light
// file can be renumbered but never change plugin class.
struct QuestBinding {
    LiveParent marker;
    std::uint32_t model{}, modelWinner{};
    std::uint32_t reference{}, referenceWinner{}, world{};
};

template<class Lookup>
std::vector<QuestBinding> BindQuestTrees(const world::ParentCatalog& catalog, Lookup&& lookup) {
    if (catalog.questTrees.size() != world::questRoles.size()) return {};
    for (std::string_view name : {"dyndolod.esm", "dyndolod.esp"})
        if (lookup(name, false) || lookup(name, true)) return {};
    std::map<std::uint32_t, std::uint32_t> slots;
    std::set<std::uint32_t> used;
    auto require = [&](std::uint32_t prefix) {
        if (slots.contains(prefix)) return true;
        const auto it = catalog.owners.find(prefix);
        if (it == catalog.owners.end()) return false;
        const bool light = prefix >= 0xfe000000u;
        const auto live = lookup(std::string_view(it->second), light);
        if (!live || *live >= 0xff000000u || world::ParentOwnerSlot(*live) != *live ||
            (*live >= 0xfe000000u) != light || !used.insert(*live).second) return false;
        slots.emplace(prefix, *live);
        return true;
    };
    auto resolve = [&](std::uint32_t id) {
        const auto prefix = world::ParentOwnerSlot(id);
        return slots.at(prefix) | (id ^ prefix);
    };
    std::vector<QuestBinding> result;
    result.reserve(catalog.questTrees.size());
    for (const auto& t : catalog.questTrees) {
        const auto parent = std::ranges::lower_bound(catalog.parents, t.marker, {}, &world::EnableParent::formId);
        if (t.role != result.size() || parent == catalog.parents.end() || parent->formId != t.marker ||
            !require(world::ParentOwnerSlot(t.marker)) || !require(world::ParentOwnerSlot(parent->baseFormId)) ||
            !require(world::ParentOwnerSlot(t.formId)) || !require(world::ParentOwnerSlot(t.baseFormId)) ||
            !require(world::ParentOwnerSlot(t.worldspaceFormId)) ||
            !require(t.referenceWinner) || !require(t.modelWinner)) return {};
        result.push_back({{resolve(t.marker), resolve(parent->baseFormId)}, resolve(t.baseFormId), slots.at(t.modelWinner),
                          resolve(t.formId), slots.at(t.referenceWinner), resolve(t.worldspaceFormId)});
    }
    return result;
}

// Temporary Whiterun references need not be resident while Tamriel is
// current. If present, they are stronger evidence than the cached placement.
struct QuestChild {
    std::uint32_t id{}, model{}, world{};
    std::optional<std::uint32_t> winner;
    std::array<float, 3> position{}, angles{};
    float scale{};
    bool disabled{};
};

inline bool MatchesQuestChild(const QuestBinding& binding, const world::QuestTree& tree,
                              const QuestChild& child, bool disabled) {
    if (child.disabled != disabled || child.id != binding.reference ||
        child.model != binding.model || child.world != binding.world || child.winner != binding.referenceWinner)
        return false;
    // Engine scale is stored in hundredths. Rotation may wrap at a full turn.
    for (std::size_t i = 0; i < 3; ++i) {
        if (!(std::abs(child.position[i] - tree.pos[i]) <= 0.01f)) return false;
        const float delta = child.angles[i] - (i == 2 ? tree.yaw : 0.f);
        if (!(std::abs(std::remainder(delta, 6.28318530718f)) <= 0.0001f)) return false;
    }
    return std::abs(child.scale - tree.scale) <= 0.01001f;
}

struct QuestReading {
    static constexpr std::uint32_t all = (1u << world::questRoles.size()) - 1u;
    std::uint32_t enabled{}, missing{all}, badModel{};
    std::uint32_t Unique() const noexcept {
        return !missing && !badModel && enabled <= all && std::has_single_bit(enabled) ? enabled : 0;
    }
    bool operator==(const QuestReading&) const = default;
};

template<class Read, class Model>
QuestReading SampleQuestTrees(std::span<const QuestBinding> bindings, Read&& read, Model&& model) {
    QuestReading result;
    if (bindings.size() != world::questRoles.size()) return result;
    for (std::size_t i = 0; i < bindings.size(); ++i) {
        const auto& b = bindings[i];
        const auto& p = b.marker;
        if (!p.reference || !p.base || !b.model) continue;
        const ParentReading state = read(p.reference);
        if (!state.persistent || state.deleted || state.base != p.base) continue;
        if (!model(i, b, state.disabled)) {
            result.badModel |= 1u << i;
            continue;
        }
        result.missing &= ~(1u << i);
        if (!state.disabled) result.enabled |= 1u << i;
    }
    return result;
}

// Render-thread only. A stale, failed, zero- or multi-state snapshot, or
// the first observation of a changed stage, clears the visible bit. Even
// a back-transition must receive two fresh, consecutive matching samples.
struct QuestGate {
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;
    static constexpr auto period = std::chrono::milliseconds(100);
    static constexpr auto maxAge = std::chrono::milliseconds(250);
    Time last{};
    std::uint32_t candidate{}, visible{};

    void Expire(Time now) noexcept {
        if (candidate && (now < last || now - last > maxAge)) *this = {};
    }
    void Observe(QuestReading r, Time at, Time now) noexcept {
        Expire(now);
        const auto value = r.Unique();
        if (!value || at > now || now - at > maxAge || (candidate && at <= last)) {
            *this = {};
            return;
        }
        visible = candidate == value ? value : 0u;
        candidate = value;
        last = at;
    }
};

struct ParentCounts {
    std::uint32_t resolved{}, disabled{}, changes{};
    // Keep diagnoses bounded on the game thread. The renderer reports them
    // on the first successful sample and whenever the number resolved changes.
    struct Failure {
        std::size_t index{};
        ParentReading reading{};
    };
    std::array<Failure, 8> examples{};
    std::size_t failed{};
    void Reject(std::size_t i, ParentReading state = {}) noexcept {
        if (failed < examples.size())
            examples[failed] = {i, state};
        ++failed;
    }
};

// Keep the last verified state for unresolved parents. On dataset load this
// is the winner's authored state, never a value carried over from a save.
template <class Read>
ParentCounts SampleParents(std::span<const LiveParent> bindings, std::span<std::uint32_t> words, Read&& read) {
    ParentCounts result;
    if (words.size() != (bindings.size() + 15u) / 16u)
        return result;
    for (std::size_t i = 0; i < bindings.size(); ++i) {
        const auto& p = bindings[i];
        if (!p.reference || !p.base) {
            result.Reject(i);
            continue;
        }
        const ParentReading state = read(p.reference);
        if (!state.persistent || state.deleted || state.base != p.base) {
            result.Reject(i, state);
            continue;
        }
        const auto previous = words[i / 16u];
        viewer::SetParentDisabled(words, i, state.disabled);
        ++result.resolved;
        result.disabled += state.disabled;
        result.changes += words[i / 16u] != previous;
    }
    return result;
}
} // namespace snan::skse
