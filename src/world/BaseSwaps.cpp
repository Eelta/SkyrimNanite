#include "BaseSwaps.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <numbers>
#include <random>

namespace snan::world {
namespace {
// xoshiro256** seeded through SplitMix64 (public domain, Blackman and Vigna).
class Random {
public:
    using result_type = uint64_t;
    explicit Random(uint64_t seed) {
        for (auto& s : state_) {
            uint64_t z = (seed += 0x9e3779b97f4a7c15ull);
            z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
            z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
            s = z ^ (z >> 31);
        }
    }
    static constexpr result_type min() { return 0; }
    static constexpr result_type max() { return std::numeric_limits<result_type>::max(); }
    result_type operator()() {
        const uint64_t result = std::rotl(state_[1] * 5, 7) * 9, t = state_[1] << 17;
        state_[2] ^= state_[0];
        state_[3] ^= state_[1];
        state_[1] ^= state_[2];
        state_[0] ^= state_[3];
        state_[2] ^= t;
        state_[3] = std::rotl(state_[3], 45);
        return result;
    }

private:
    std::array<uint64_t, 4> state_{};
};

std::string_view trim(std::string_view s) {
    constexpr std::string_view space = " \t\r\n";
    const auto a = s.find_first_not_of(space);
    return a == s.npos ? std::string_view{} : s.substr(a, s.find_last_not_of(space) - a + 1);
}
std::vector<std::string_view> split(std::string_view s, char by) {
    std::vector<std::string_view> parts;
    for (size_t at = 0;;) {
        const auto end = s.find(by, at);
        parts.push_back(s.substr(at, end == s.npos ? end : end - at));
        if (end == s.npos) return parts;
        at = end + 1;
    }
}
bool sameText(std::string_view a, std::string_view b) {
    return std::ranges::equal(a, b, [](unsigned char x, unsigned char y) { return std::tolower(x) == std::tolower(y); });
}
std::string_view inside(std::string_view s) {
    const auto a = s.find('('), b = a == s.npos ? s.npos : s.find(')', a);
    return b == s.npos ? std::string_view{} : s.substr(a + 1, b - a - 1);
}
SwapRange range(std::string_view s) {
    const auto parts = split(s, '/');
    const auto number = [](std::string_view v) { return std::strtof(std::string(v).c_str(), nullptr); };
    const float a = number(parts[0]);
    return {a, parts.size() > 1 ? number(parts[1]) : a};
}
std::optional<SwapMove> move(std::string_view s, float unit) {
    const auto axes = split(inside(s), ',');
    if (axes.size() < 3) return std::nullopt;
    SwapMove m{s.contains('R'), {}};
    for (size_t i = 0; i < 3; ++i) {
        const auto r = range(axes[i]);
        m.axes[i] = {r.min * unit, r.max * unit};
    }
    return m;
}
SwapTransform transform(std::string_view s) {
    SwapTransform t;
    if (s.empty() || sameText(s, "NONE")) return t;
    size_t start = 0;
    int depth = 0;
    for (size_t i = 0; i <= s.size(); ++i) {
        if (i < s.size()) {
            depth += (s[i] == '(') - (s[i] == ')');
            if (s[i] != ',' || depth > 0) continue;
        }
        const auto part = s.substr(start, i - start);
        start = i + 1;
        if (part.contains("pos")) t.position = move(part, 1.f);
        else if (part.contains("rot")) t.rotation = move(part, std::numbers::pi_v<float> / 180.f);
        else if (part.contains("scale") && !inside(part).empty()) t.scale = range(inside(part));
    }
    return t;
}
void traits(std::string_view s, SwapRule& rule) {
    // "ChanceS(33)" does not match. The swapper then ignores the odds, and the last rule always wins.
    if (!s.contains("chance")) return;
    rule.trueRandom = s.contains('R');
    if (const auto n = inside(s); !n.empty()) rule.chance = std::strtoul(std::string(n).c_str(), nullptr, 10);
}
float pick(uint32_t reference, SwapRange r) {
    if (r.min == r.max) return r.min;
    Random random(reference);
    return std::uniform_real_distribution<float>(r.min, r.max)(random);
}
bool passes(const SwapRule& rule, Random& random) {
    if (rule.chance == 100) return true;
    // Nothing can predict a roll that differs on every load. Keep the original.
    return !rule.trueRandom && std::uniform_int_distribution<uint32_t>(0, 100)(random) <= rule.chance;
}
}

void BaseSwaps::Read(std::string_view ini, const Lookup& find) {
    if (ini.starts_with("\xef\xbb\xbf")) ini.remove_prefix(3);
    // Sections with the same name merge at the first one, like the INI reader the swapper uses.
    std::vector<std::pair<std::string_view, std::vector<std::string_view>>> sections;
    std::vector<std::string_view>* lines = nullptr;
    for (auto line : split(ini, '\n')) {
        line = trim(line);
        if (line.empty() || line.front() == ';' || line.front() == '#') continue;
        if (line.front() == '[') {
            const auto end = line.find(']');
            if (end == line.npos) continue;
            const auto name = trim(line.substr(1, end - 1));
            auto it = std::ranges::find_if(sections, [&](const auto& s) { return sameText(s.first, name); });
            if (it == sections.end()) it = sections.insert(sections.end(), {name, {}});
            lines = &it->second;
        } else if (lines) lines->push_back(trim(line.substr(0, line.find('='))));
    }
    for (const auto& [section, entries] : sections) {
        const auto bar = section.find('|');
        const auto kind = section.substr(0, bar);
        const bool conditional = bar != section.npos;
        const bool moves = conditional ? kind != "Forms" : sameText(kind, "Transforms");
        std::vector<uint32_t> conditions;
        if (conditional) for (const auto name : split(split(section, '|')[1], ',')) {
            if (const auto form = find(name)) conditions.push_back(form);
            else ++unresolved; // Usually a keyword, which only decides about chests and coins.
        }
        for (const auto entry : entries) {
            const auto parts = split(entry, '|');
            const auto key = find(parts[0]);
            SwapRule rule;
            size_t at = 1;
            if (!moves && parts.size() > 1) {
                for (const auto name : split(parts[1], ','))
                    if (const auto form = find(name); form && std::ranges::find(rule.targets, form) == rule.targets.end())
                        rule.targets.push_back(form);
                at = 2;
            }
            if (!key || parts.size() < 2 || (!moves && rule.targets.empty())) { ++unresolved; continue; }
            if (parts.size() > at) rule.transform = transform(parts[at]);
            if (parts.size() > at + 1) traits(parts[at + 1], rule);
            ++rules;
            if (!conditional) {
                (moves ? transforms_ : kind == "Forms" ? forms_ : references_)[key].push_back(std::move(rule));
                continue;
            }
            auto& all = (moves ? conditionalTransforms_ : conditionalForms_)[key];
            for (const auto form : conditions) {
                auto it = std::ranges::find(all, form, &SwapCondition::form);
                if (it == all.end()) it = all.insert(all.end(), SwapCondition{form, {}});
                it->rules.push_back(rule);
            }
        }
    }
}

bool BaseSwaps::Apply(uint32_t reference, SwapPose& pose, const Holds& holds) const {
    const auto rulesFor = [](const Rules& map, uint32_t key) -> std::span<const SwapRule> {
        const auto it = map.find(key);
        return it == map.end() ? std::span<const SwapRule>{} : it->second;
    };
    // Only the first condition that holds is tried.
    const auto conditionalFor = [&](const Conditional& map, uint32_t key) -> std::span<const SwapRule> {
        const auto it = map.find(key);
        if (it == map.end()) return {};
        const auto match = std::ranges::find_if(it->second, [&](const auto& c) { return holds(c.form); });
        return match == it->second.end() ? std::span<const SwapRule>{} : match->rules;
    };
    uint32_t target = 0;
    const SwapTransform* change = nullptr;
    const auto swap = [&](std::span<const SwapRule> list) {
        for (size_t i = list.size(); !target && i--;) {
            Random random(reference);
            if (!passes(list[i], random)) continue;
            const auto& set = list[i].targets;
            if (set.size() == 1) target = set[0];
            else if (list[i].trueRandom) return;
            else target = set[size_t(std::uniform_int_distribution<int64_t>(0, int64_t(set.size()) - 1)(random))];
            change = &list[i].transform;
        }
    };
    const auto original = pose.base;
    swap(rulesFor(references_, reference));
    if (!target) swap(conditionalFor(conditionalForms_, original));
    if (!target) swap(rulesFor(forms_, original));
    const auto adjust = [&](std::span<const SwapRule> list) {
        if (change && *change) return;
        for (size_t i = list.size(); i--;) {
            Random random(reference);
            if (!passes(list[i], random) || !list[i].transform) continue;
            change = &list[i].transform;
            return;
        }
    };
    adjust(rulesFor(transforms_, reference));
    adjust(conditionalFor(conditionalTransforms_, original));
    adjust(rulesFor(transforms_, original));
    if (target) pose.base = target;
    if (!change || !*change) return target && target != original;
    const auto apply = [&](const std::optional<SwapMove>& m, std::array<float, 3>& value, float limit) {
        if (!m) return;
        for (size_t i = 0; i < 3; ++i) {
            const float v = std::clamp(pick(reference, m->axes[i]), -limit, limit);
            value[i] = m->relative ? value[i] + v : v;
        }
    };
    apply(change->position, pose.pos, std::numeric_limits<float>::max());
    apply(change->rotation, pose.rot, 2.f * std::numbers::pi_v<float>);
    if (change->scale) {
        // The game keeps whole hundredths and drops the rest.
        const float hundredths = std::round(pose.scale * 100.f) * std::clamp(pick(reference, *change->scale), 0.f, 1000.f);
        pose.scale = float(uint16_t(std::min(hundredths, 65535.f))) / 100.f;
    }
    return true;
}
}
