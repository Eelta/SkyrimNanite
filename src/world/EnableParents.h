#pragma once

#include <cstdint>
#include <array>
#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace snan::world {
// Cooked FormIDs use the scanner's full/light plugin slots. The file owning
// the ID can differ from the file supplying the winning REFR override.
constexpr uint32_t ParentOwnerSlot(uint32_t id) noexcept {
    return id & (id >> 24 == 0xfe ? 0xfffff000u : 0xff000000u);
}
bool IsParentOwnerName(std::string_view name) noexcept;

// TES5 XESP bit 0 inverts the enable state. Bit 1 ("Pop In") changes
// the transition, not which state is visible. Reject all unknown bits.
constexpr uint32_t oppositeParent = 1u, popIn = 2u;
constexpr bool SupportedParentFlags(uint32_t flags) noexcept {
    return (flags & ~(oppositeParent | popIn)) == 0;
}

struct EnableParent {
    // A chain stores its immediate persistent parent and expected base.
    // Initially disabled is the derived state after applying upstream links.
    uint32_t formId{}, baseFormId{}, initiallyDisabled{};
    bool operator==(const EnableParent&) const = default;
};
// Optional, fixed order. No role ever uses an ordinary fallback condition.
// The last three roles are the complete growth sequence of The Gildergreen Grows.
inline constexpr std::array<std::string_view, 6> questRoles{
    "templetreedead", "templetreealive", "saplingandclutter",
    "tggsaplingstage2", "tggsaplingstage3", "tggsaplingstage4"};
inline constexpr std::string_view questGrowthOwner = "the gildergreen grows.esp";
struct QuestTree {
    uint32_t role{}, formId{}, baseFormId{}, marker{}, meshIndex{}, worldspaceFormId{};
    uint32_t referenceWinner{}, modelWinner{};
    int32_t cellX{}, cellY{};
    std::array<float, 3> pos{};
    float yaw{}, scale{1.f};
    uint32_t reserved{};
    uint64_t sourceHash{}, pathHash{};
    bool operator==(const QuestTree&) const = default;
};
uint64_t QuestPathHash(std::string_view path, uint64_t sourceHash) noexcept;
struct ParentCatalog {
    uint64_t loadOrderHash{};
    uint32_t worldspaceFormId{};
    std::map<uint32_t, std::string> owners;
    std::vector<EnableParent> parents;
    uint32_t questMeshCount{};
    std::vector<QuestTree> questTrees;
    bool operator==(const ParentCatalog&) const = default;
};

// Scan/cook only. Build the candidate on a copy of the ordinary catalog.
struct QuestTreePlan {
    ParentCatalog catalog;
    std::array<std::string, questRoles.size()> paths;
    std::string rejection;
};

// SPAR v2 adds six verified conditional scene records outside the ordinary
// SWLD array. No extension means v1, including on all default builds.
// SPAR v1 is optional and leaves the SWLD layout unchanged. Each row is a
// verified immediate control (persistent REFR, ACHR or PlayerRef), sorted by ID.
void SaveParentCatalog(const std::filesystem::path& file, const ParentCatalog& catalog);
ParentCatalog LoadParentCatalog(const std::filesystem::path& file, uint64_t hash, uint32_t world);

// Private photo evidence. A word index is only meaningful for one specific
// ordered SPAR catalog. Never infer the layout from the number of bits.
void SaveParentVisibility(const std::filesystem::path& file, const ParentCatalog& catalog,
                          std::span<const uint32_t> words);
std::vector<uint32_t> LoadParentVisibility(const std::filesystem::path& file, const ParentCatalog& catalog);
}
