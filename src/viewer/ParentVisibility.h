#pragma once

#include "world/EnableParents.h"
#include <algorithm>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

namespace snan::viewer {
// Each parent occupies two adjacent bits. An ordinary child uses the first,
// an opposite-state child uses the second. Only a genuinely unconditional
// placement can use bit index zero. nullopt is a coverage failure.
inline std::optional<std::uint32_t> ParentCondition(const world::ParentCatalog& catalog, std::uint32_t formId,
                                                    std::uint32_t flags) {
    if (!formId && !flags)
        return 0u;
    if (!formId || !world::SupportedParentFlags(flags))
        return std::nullopt;
    const auto& parents = catalog.parents;
    const auto it = std::ranges::lower_bound(parents, formId, {}, &world::EnableParent::formId);
    if (it == parents.end() || it->formId != formId)
        return std::nullopt;
    return 1u + 2u * static_cast<std::uint32_t>(it - parents.begin()) + (flags & world::oppositeParent);
}

inline void SetParentDisabled(std::span<std::uint32_t> words, std::size_t index, bool disabled) {
    const auto shift = 2u * (index % 16u);
    auto& word = words[index / 16u];
    word = (word & ~(3u << shift)) | ((disabled ? 2u : 1u) << shift);
}

inline std::size_t RegularParentWords(const world::ParentCatalog& catalog) noexcept {
    return (catalog.parents.size() + 15u) / 16u;
}

// Dedicated last word. A missing lookup can never turn into condition 0
// (unconditional), or inherit the authored state of an ordinary parent.
inline std::uint32_t QuestCondition(const world::ParentCatalog& catalog, std::uint32_t role) {
    if (catalog.questTrees.size() != world::questRoles.size() || role >= catalog.questTrees.size() ||
        catalog.questTrees[role].role != role)
        throw std::invalid_argument("Invalid quest tree condition");
    return 1u + std::uint32_t(32u * RegularParentWords(catalog)) + role;
}

inline std::vector<std::uint32_t> InitialParentMask(const world::ParentCatalog& catalog, bool tracking = true) {
    const auto regular = RegularParentWords(catalog);
    std::vector<std::uint32_t> words(regular + !catalog.questTrees.empty());
    if (tracking) {
        for (std::size_t i = 0; i < catalog.parents.size(); ++i)
            SetParentDisabled(words, i, catalog.parents[i].initiallyDisabled != 0);
    } else {
        std::fill_n(words.begin(), regular, 0xffffffffu);
    }
    return words;
}
} // namespace snan::viewer
