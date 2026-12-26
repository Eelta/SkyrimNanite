#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <array>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace snan::world {
// Base Object Swapper replaces placed models while the game loads them. No plugin
// records that, so a bake has to apply the same *_SWAP.ini rules to match the game.
struct SwapFile {
    std::string name; // As the game lists it. Files apply in case-sensitive name order.
    std::filesystem::path path;
};

struct SwapRange { float min{}, max{}; };
struct SwapMove { bool relative{}; std::array<SwapRange, 3> axes{}; };
struct SwapTransform {
    std::optional<SwapMove> position, rotation;
    std::optional<SwapRange> scale;
    explicit operator bool() const noexcept { return position || rotation || scale; }
};
struct SwapRule {
    std::vector<uint32_t> targets; // One is picked per reference. Empty for a transform.
    SwapTransform transform;
    uint32_t chance{100};
    bool trueRandom{}; // A new roll on every load.
};
struct SwapCondition {
    uint32_t form{};
    std::vector<SwapRule> rules;
};
struct SwapPose {
    uint32_t base{};
    std::array<float, 3> pos{}, rot{};
    float scale{1.f};
};

// Matches Base Object Swapper 2.6.1, including its case-sensitive "chance" and the
// random numbers seeded with the reference's form ID.
class BaseSwaps {
public:
    using Lookup = std::function<uint32_t(std::string_view)>; // "0x123~Mod.esp" or an editor ID, 0 if unknown.
    using Holds = std::function<bool(uint32_t)>;               // Is the reference in this location, region or cell?

    void Read(std::string_view ini, const Lookup& find);
    // Returns true if anything changed.
    bool Apply(uint32_t reference, SwapPose& pose, const Holds& holds) const;
    [[nodiscard]] bool Empty() const noexcept {
        return forms_.empty() && references_.empty() && transforms_.empty() && conditionalForms_.empty() &&
               conditionalTransforms_.empty();
    }
    uint32_t rules{}, unresolved{};

private:
    using Rules = std::unordered_map<uint32_t, std::vector<SwapRule>>;
    using Conditional = std::unordered_map<uint32_t, std::vector<SwapCondition>>;
    Rules forms_, references_, transforms_;
    Conditional conditionalForms_, conditionalTransforms_;
};
}
