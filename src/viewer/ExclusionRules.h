#pragma once

#include <charconv>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>

namespace snan::viewer {
// Parsed once per configuration. Match the NIF once per SWLD mesh, then only
// look up the two placement IDs in the (much larger) instance tables.
class ExclusionRules {
public:
    enum class Kind { Nif, Base, Ref };

    void Add(Kind kind, std::string_view list) {
        while (!list.empty()) {
            const auto end = list.find_first_of(",;");
            auto value = list.substr(0, end);
            list = end == list.npos ? std::string_view{} : list.substr(end + 1);
            const auto start = value.find_first_not_of(" \t\r\n");
            if (start == value.npos) continue;
            value = value.substr(start, value.find_last_not_of(" \t\r\n") - start + 1);
            if (kind == Kind::Nif) {
                nifs_.insert(Normalize(value));
                continue;
            }
            if (value.starts_with("0x") || value.starts_with("0X")) value.remove_prefix(2);
            if (value.empty() || value.size() > 8) continue;
            std::uint32_t id{};
            const auto last = value.data() + value.size();
            const auto parsed = std::from_chars(value.data(), last, id, 16);
            // Zero is the sentinel for synthetic placements, never a REFR or base.
            if (parsed.ec == std::errc{} && parsed.ptr == last && id)
                (kind == Kind::Base ? bases_ : refs_).insert(id);
        }
    }

    void SetExcludeTrees(bool exclude) noexcept { excludeTrees_ = exclude; }
    bool ExcludeTrees() const noexcept { return excludeTrees_; }
    std::size_t Size() const noexcept { return nifs_.size() + bases_.size() + refs_.size() + (excludeTrees_ ? 1u : 0u); }
    bool MatchesRef(std::uint32_t id) const { return refs_.contains(id); }
    bool MatchesBase(std::uint32_t id) const { return bases_.contains(id); }
    bool MatchesNif(std::string_view path) const {
        if (nifs_.empty()) return false;
        const auto normalized = Normalize(path);
        const auto file = std::string_view(normalized).substr(normalized.rfind('/') + 1);
        for (const auto& pattern : nifs_) {
            if (pattern.find_first_of("*?") == pattern.npos) {
                if (normalized.contains(pattern)) return true;
            } else if (Glob(pattern, normalized) || (!pattern.contains('/') && Glob(pattern, file))) {
                return true;
            }
        }
        return false;
    }

private:
    static std::string Normalize(std::string_view path) {
        std::string result(path);
        for (char& c : result) {
            if (c == '\\') c = '/';
            else if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
        }
        return result;
    }

    // '*' can span directories. Retry only the last star, without recursion.
    static bool Glob(std::string_view pattern, std::string_view path) {
        std::size_t p = 0, i = 0, star = pattern.npos, retry = 0;
        while (i < path.size()) {
            if (p < pattern.size() && pattern[p] == '*') {
                star = p++;
                retry = i;
            } else if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == path[i])) {
                ++p;
                ++i;
            } else if (star != pattern.npos) {
                p = star + 1;
                i = ++retry;
            } else {
                return false;
            }
        }
        return pattern.find_first_not_of('*', p) == pattern.npos;
    }

    std::unordered_set<std::string> nifs_;
    std::unordered_set<std::uint32_t> bases_, refs_;
    bool excludeTrees_{};
};
} // namespace snan::viewer
