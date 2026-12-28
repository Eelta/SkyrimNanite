#include "pipeline/PbrMaterials.h"
#include "core/SnanFormat.h"
#include "world/BsaReader.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace snan::pipeline
{
namespace
{
namespace fs = std::filesystem;
using json = nlohmann::json;

std::string lower(std::string s)
{
    for (char &c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string stripExtension(std::string s)
{
    const size_t slash = s.find_last_of('\\');
    if (const size_t dot = s.rfind('.'); dot != std::string::npos && (slash == std::string::npos || dot > slash))
        s.resize(dot);
    return s;
}

// PGNIFUtil::texSuffixMap by slot, in the map's key order (the first suffix
// that fits is cut).
const std::array<std::vector<std::string>, 9> kSlotSuffixes = {{
    {"_d", "mask"},                      // diffuse
    {"_msn", "_n"},                      // normal
    {"_g", "_sk"},                       // glow
    {"_p"},                              // parallax
    {"_e"},                              // cubemap
    {"_em", "_envmask", "_m", "_rmaos"}, // env mask / rmaos
    {"_cnr", "_f", "_i", "_s"},          // multilayer / coat / fuzz
    {"_b", "_bl", "_flow"},              // backlight
    {},
}};

// PGNIFUtil::texBase(path, slot): lower case, no extension, the slot's suffix cut.
std::string texBase(std::string path, size_t slot)
{
    std::string s = stripExtension(lower(std::move(path)));
    for (const auto &suffix : kSlotSuffixes[slot])
        if (s.ends_with(suffix))
            return s.substr(0, s.size() - suffix.size());
    return s;
}

std::string texturesPath(std::string_view path)
{
    std::string s = world::NormalizeVirtualPath(path);
    if (s.empty() || s.starts_with("textures\\"))
        return s;
    return "textures\\" + s;
}

std::string lowerVirtual(std::string_view path)
{
    std::string s = world::NormalizeVirtualPath(path);
    if (s.empty())
        return lower(std::string(path));
    std::ranges::replace(s, '/', '\\');
    return lower(std::move(s));
}

bool isTrue(const json &j, const char *key)
{
    auto it = j.find(key);
    return it != j.end() && it->is_boolean() && it->get<bool>();
}

std::optional<bool> boolOf(const json &j, const char *key)
{
    auto it = j.find(key);
    return it != j.end() && it->is_boolean() ? std::optional(it->get<bool>()) : std::nullopt;
}

// '*' any run, '?' one character; both lower case.
bool wildcard(std::string_view pattern, std::string_view s)
{
    size_t p = 0, i = 0, star = std::string_view::npos, mark = 0;
    while (i < s.size())
    {
        if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == s[i]))
        {
            ++p, ++i;
        }
        else if (p < pattern.size() && pattern[p] == '*')
        {
            star = p++, mark = i;
        }
        else if (star != std::string_view::npos)
        {
            p = star + 1, i = ++mark;
        }
        else
        {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*')
        ++p;
    return p == pattern.size();
}

bool icontains(std::string_view haystackLower, const std::string &needleLower)
{
    return haystackLower.find(needleLower) != std::string_view::npos;
}

std::optional<std::string> readBytes(const fs::path &path)
{
    std::error_code ec;
    if (!fs::is_regular_file(path, ec))
        return std::nullopt;
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return std::nullopt;
    std::string bytes;
    in.seekg(0, std::ios::end);
    const auto size = in.tellg();
    if (size < 0 || size > (64ll << 20))
        return std::nullopt;
    bytes.resize(static_cast<size_t>(size));
    in.seekg(0);
    if (size && !in.read(bytes.data(), size))
        return std::nullopt;
    return bytes;
}

std::optional<json> parseJson(const std::string &bytes)
{
    try
    {
        auto j = json::parse(bytes.begin(), bytes.end());
        if (!j.is_discarded())
            return j;
    }
    catch (const std::exception &)
    {
    }
    return std::nullopt;
}

struct Root
{
    std::string name; // empty = stock data
    fs::path path;
    bool stock = false;
};

struct ModRule
{
    bool enabled = false;
    int priority = -1;
};

struct Entry
{
    uint32_t config = 0;
    std::string matchField;
    std::string pathContains, nifFilter, rename;
    bool hasPathContains = false, hasNifFilter = false, hasRename = false;
    bool del = false, lockDiffuse = false, lockNormal = false, lockEmissive = false, lockParallax = false;
    bool lockCubemap = false, lockRmaos = false, lockCnr = false, lockSubsurface = false;
    std::optional<bool> emissive, parallax;
    std::optional<std::string> cubemap;
    bool coatNormal = false, fuzzTexture = false, subsurface = false;
    std::array<std::optional<std::string>, 8> slot; // slot1..slot8
    std::optional<float> roughnessScale, specularLevel; // TruePBR scalar material inputs
};
} // namespace

struct PbrMaterialRules::Impl
{
    struct Config
    {
        fs::path file;
        std::string rel;
        std::optional<int64_t> rank; // nullopt: disabled by PGLite modrules.json
    };

    const world::VirtualFileSystem *textures = nullptr;
    std::vector<Root> roots;
    std::vector<std::string> blocklist, allowlist;
    bool looseOrder = true;
    bool pgliteInstalled = false;
    bool active = false;
    uint64_t key = 0;
    std::vector<Config> configs;
    std::vector<Entry> entries;
    std::unordered_map<std::string, std::vector<uint32_t>> normalSuffix, diffuseSuffix;
    std::vector<uint32_t> pathContains;
    std::array<std::unordered_map<std::string, std::vector<uint32_t>>, 8> matchX;
    std::unordered_map<std::string, ModRule> modRules;

    mutable std::mutex ownerMutex;
    mutable std::unordered_map<std::string, std::optional<int64_t>> ownerRankCache;

    mutable std::atomic<uint64_t> shapesExamined{0}, shapesPatched{0}, diffuseChanged{0}, normalChanged{0};
    mutable std::atomic<uint64_t> skippedBlockedPath{0}, skippedMissingTexture{0}, skippedDeleteEntry{0};

    [[nodiscard]] std::optional<fs::path> findInRoots(std::string_view rel) const
    {
        const auto relPath = fs::path(std::u8string(reinterpret_cast<const char8_t *>(rel.data()), rel.size()));
        for (const auto &root : roots)
        {
            std::error_code ec;
            auto candidate = root.path / relPath;
            if (fs::exists(candidate, ec))
                return candidate;
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<uint64_t> readRootFile(std::string_view rel, std::string *outBytes = nullptr) const
    {
        const auto relPath = fs::path(std::u8string(reinterpret_cast<const char8_t *>(rel.data()), rel.size()));
        for (const auto &root : roots)
        {
            const auto candidate = root.path / relPath;
            if (auto bytes = readBytes(candidate))
            {
                if (outBytes)
                    *outBytes = *bytes;
                return 1;
            }
        }
        return std::nullopt;
    }

    // Rank of the mod that owns a file, using the same rules as PGLite's
    // default patcher (shape keeps its own texture when its mod outranks the
    // config's mod). A value is the superior rank; nullopt means "not a
    // participating default patcher" (disabled or unknown mod, or no mod).
    [[nodiscard]] std::optional<int64_t> ownerRank(std::string_view file)
    {
        std::string keyPath = world::NormalizeVirtualPath(file);
        if (keyPath.empty())
            return std::nullopt;
        {
            const std::lock_guard lock(ownerMutex);
            if (const auto it = ownerRankCache.find(keyPath); it != ownerRankCache.end())
                return it->second;
        }
        const auto path = fs::path(std::u8string(reinterpret_cast<const char8_t *>(keyPath.data()), keyPath.size()));
        std::optional<int64_t> result;
        for (size_t i = 0; i < roots.size(); ++i)
        {
            std::error_code ec;
            if (!fs::exists(roots[i].path / path, ec))
                continue;
            const auto &root = roots[i];
            if (root.stock || root.name.empty())
                result = std::nullopt;
            else
            {
                const auto rule = modRules.find(lower(root.name));
                if (rule == modRules.end())
                    result = std::nullopt; // mod not known to PGLite yet and ships no shader
                else if (!rule->second.enabled)
                    result = std::nullopt;
                else if (looseOrder)
                    result = -static_cast<int64_t>(i);
                else
                    result = static_cast<int64_t>(rule->second.priority);
            }
            break;
        }
        const std::lock_guard lock(ownerMutex);
        ownerRankCache.emplace(std::move(keyPath), result);
        return result;
    }

};

namespace
{
// XXH64 is used by the rest of the cooker, but keeping the key as a plain
// function here avoids pulling another header into the PBR unit.
uint64_t mixKey(uint64_t key, std::string_view text)
{
    key ^= text.size() + 0x9e3779b97f4a7c15ull + (key << 6) + (key >> 2);
    for (unsigned char c : text)
    {
        key ^= c;
        key *= 1099511628211ull;
    }
    return key;
}

void parseRules(PbrMaterialRules::Impl &impl, std::string *outError)
{
    auto &r = impl;
    const auto collect = [&]() -> std::vector<std::tuple<fs::path, std::string, size_t>> {
        std::vector<std::tuple<fs::path, std::string, size_t>> out;
        std::unordered_set<std::string> seen;
        for (size_t rootIndex = 0; rootIndex < r.roots.size(); ++rootIndex)
        {
            const auto base = r.roots[rootIndex].path / "PBRNifPatcher";
            std::error_code ec;
            if (!fs::is_directory(base, ec))
                continue;
            fs::recursive_directory_iterator it(base, fs::directory_options::skip_permission_denied, ec), end;
            for (; !ec && it != end; it.increment(ec))
            {
                if (!it->is_regular_file(ec) || it->path().extension() != ".json")
                    continue;
                auto relFs = fs::relative(it->path(), r.roots[rootIndex].path, ec);
                if (ec)
                    continue;
                auto rel = world::NormalizeVirtualPath(relFs.generic_string());
                if (rel.empty() || !seen.insert(rel).second)
                    continue; // higher-priority mod's file wins
                out.emplace_back(it->path(), std::move(rel), rootIndex);
            }
        }
        std::ranges::sort(out, [](const auto &a, const auto &b) { return std::get<1>(a) < std::get<1>(b); });
        return out;
    };

    const auto files = collect();
    r.configs.clear();
    r.entries.clear();
    r.normalSuffix.clear();
    r.diffuseSuffix.clear();
    r.pathContains.clear();
    for (auto &map : r.matchX)
        map.clear();

    uint64_t key = 14695981039346656037ull;
    key = mixKey(key, "snans-pbr-v1");
    key = mixKey(key, r.looseOrder ? "loose" : "pgpatcher");
    for (const auto &pat : r.blocklist)
        key = mixKey(key, "B" + pat);
    for (const auto &pat : r.allowlist)
        key = mixKey(key, "A" + pat);

    const auto rankOfRoot = [&](size_t rootIndex, bool shipsShader) -> std::optional<int64_t> {
        const auto &root = r.roots[rootIndex];
        if (root.stock || root.name.empty())
            return std::numeric_limits<int64_t>::min();
        const auto it = r.modRules.find(lower(root.name));
        if (it == r.modRules.end())
        {
            if (!shipsShader)
                return std::nullopt;
            if (r.looseOrder)
                return -static_cast<int64_t>(rootIndex);
            return static_cast<int64_t>(std::numeric_limits<int64_t>::max() - int64_t(rootIndex));
        }
        if (!it->second.enabled)
            return std::nullopt;
        return r.looseOrder ? -static_cast<int64_t>(rootIndex) : static_cast<int64_t>(it->second.priority);
    };

    static const std::vector<std::string> selectors = {"texture", "match_normal", "match_diffuse", "path_contains",
                                                       "nif_filter", "rename", "match1", "match2", "match3",
                                                       "match4", "match5", "match6", "match7", "match8"};
    for (const auto &[file, rel, rootIndex] : files)
    {
        const auto bytes = readBytes(file);
        if (!bytes)
            continue;
        key = mixKey(key, rel);
        key = mixKey(key, *bytes);
        key = mixKey(key, r.roots[rootIndex].name);
        auto j = parseJson(*bytes);
        if (!j)
        {
            if (outError && outError->empty())
                *outError = "PBR config is not valid JSON: " + file.string();
            continue;
        }
        json defaults = json::object(), list;
        if (j->is_object())
        {
            if (!j->contains("default") || !j->contains("entries"))
                continue;
            defaults = (*j)["default"];
            list = (*j)["entries"];
        }
        else
        {
            list = std::move(*j);
        }
        if (!list.is_array())
            continue;
        const uint32_t config = static_cast<uint32_t>(r.configs.size());
        r.configs.push_back({file, rel, rankOfRoot(rootIndex, true)});
        for (auto &e : list)
        {
            if (!e.is_object())
                continue;
            if (defaults.is_object())
                for (auto &[k, v] : defaults.items())
                    if (!e.contains(k))
                        e[k] = v;
            if (std::ranges::any_of(selectors, [&](const std::string &k) { return e.contains(k) && !e[k].is_string(); }))
                continue;
            if (e.contains("texture"))
                e["match_diffuse"] = e["texture"];
            auto field = [&](const char *k) {
                std::string s = e[k].get<std::string>();
                if (!s.starts_with('\\'))
                    s.insert(s.begin(), '\\');
                return s;
            };
            Entry x;
            x.config = config;
            const uint32_t id = static_cast<uint32_t>(r.entries.size());
            if (e.contains("match_normal"))
                r.normalSuffix[stripExtension(lower(field("match_normal")))].push_back(id);
            if (e.contains("match_diffuse"))
                r.diffuseSuffix[stripExtension(lower(field("match_diffuse")))].push_back(id);
            if (e.contains("match_normal") || e.contains("match_diffuse"))
                x.matchField = stripExtension(lower(field(e.contains("match_normal") ? "match_normal" : "match_diffuse")));
            if ((x.hasPathContains = e.contains("path_contains")))
            {
                x.pathContains = lower(e["path_contains"].get<std::string>());
                r.pathContains.push_back(id);
            }
            if ((x.hasNifFilter = e.contains("nif_filter")))
                x.nifFilter = lower(e["nif_filter"].get<std::string>());
            if ((x.hasRename = e.contains("rename")))
                x.rename = lower(field("rename"));
            for (int i = 0; i < 8; ++i)
                if (const std::string k = "match" + std::to_string(i + 1); e.contains(k))
                {
                    std::string m = lower(e[k].get<std::string>());
                    if (!m.empty() && !m.starts_with("textures\\"))
                        m.insert(0, "textures\\");
                    r.matchX[i][m].push_back(id);
                }
            x.del = isTrue(e, "delete");
            x.lockDiffuse = isTrue(e, "lock_diffuse");
            x.lockNormal = isTrue(e, "lock_normal");
            x.lockEmissive = isTrue(e, "lock_emissive");
            x.lockParallax = isTrue(e, "lock_parallax");
            x.lockCubemap = isTrue(e, "lock_cubemap");
            x.lockRmaos = isTrue(e, "lock_rmaos");
            x.lockCnr = isTrue(e, "lock_cnr");
            x.lockSubsurface = isTrue(e, "lock_subsurface");
            x.emissive = boolOf(e, "emissive");
            x.parallax = boolOf(e, "parallax");
            if (auto it = e.find("cubemap"); it != e.end() && it->is_string())
                x.cubemap = lower(it->get<std::string>());
            x.coatNormal = isTrue(e, "coat_normal");
            if (auto it = e.find("fuzz"); it != e.end() && it->is_object())
                x.fuzzTexture = isTrue(*it, "texture");
            x.subsurface = isTrue(e, "subsurface_foliage") || isTrue(e, "subsurface") || isTrue(e, "coat_diffuse");
            if (auto it = e.find("roughness_scale"); it != e.end() && it->is_number())
            {
                const float v = it->get<float>();
                if (std::isfinite(v) && v > 0.0f && v <= 16.0f)
                    x.roughnessScale = v;
            }
            if (auto it = e.find("specular_level"); it != e.end() && it->is_number())
            {
                const float v = it->get<float>();
                if (std::isfinite(v) && v >= 0.0f && v <= 1.0f)
                    x.specularLevel = v;
            }
            for (int i = 0; i < 8; ++i)
                if (auto it = e.find("slot" + std::to_string(i + 1)); it != e.end() && it->is_string())
                {
                    std::string s = lower(it->get<std::string>());
                    if (!s.empty() && !s.starts_with("textures\\"))
                        s.insert(0, "textures\\");
                    x.slot[i] = std::move(s);
                }
            r.entries.push_back(std::move(x));
        }
    }
    r.key = key;
}
} // namespace

std::unique_ptr<PbrMaterialRules> PbrMaterialRules::Create(const world::VirtualFileSystem &textures,
                                                           std::span<const PbrModRoot> roots, Mode mode,
                                                           std::string *outError, std::string *outReport)
{
    if (mode == Mode::Off)
        return nullptr;
    auto impl = std::make_unique<Impl>();
    impl->textures = &textures;
    for (const auto &root : roots)
    {
        if (root.path.empty())
            continue;
        Root r;
        r.name = root.name;
        r.path = root.path;
        r.stock = root.name.empty();
        impl->roots.push_back(std::move(r));
    }
    if (impl->roots.empty())
    {
        if (mode == Mode::On && outError)
            *outError = "PBR requested, but no enabled profile roots were supplied";
        return nullptr;
    }

    // PGLite's defaults when it has written no settings yet.
    bool truePbr = true, looseOrder = true;
    std::vector<std::string> blocklist{"*\\cameras\\*", "*\\dyndolod\\*", "*\\lod\\*", "*_lod_*", "*_lod.*",
                                       "*\\markers\\*"},
        allowlist;
    for (const auto &root : impl->roots)
    {
        std::error_code ec;
        if (fs::exists(root.path / "SKSE" / "Plugins" / "PGLite.dll", ec))
        {
            impl->pgliteInstalled = true;
            break;
        }
    }
    if (mode == Mode::Auto && !impl->pgliteInstalled)
        return nullptr;

    std::string settingsBytes, modRulesBytes;
    if (auto settings = impl->readRootFile("SKSE\\Plugins\\PGLite\\settings.json", &settingsBytes))
    {
        if (auto j = parseJson(settingsBytes); j && j->contains("params") && (*j)["params"].is_object())
        {
            const json &p = (*j)["params"];
            if (auto sp = p.find("shaderpatcher"); sp != p.end() && sp->is_object())
                truePbr = boolOf(*sp, "truepbr").value_or(true);
            if (auto mm = p.find("modmanager"); mm != p.end() && mm->is_object())
                looseOrder = boolOf(*mm, "mo2useloosefileorder").value_or(true);
            if (auto pr = p.find("processing"); pr != p.end() && pr->is_object())
            {
                auto list = [&](const char *k, std::vector<std::string> &out) {
                    if (auto it = pr->find(k); it != pr->end() && it->is_array())
                    {
                        out.clear();
                        for (auto &v : *it)
                            if (v.is_string())
                                out.push_back(lowerVirtual(v.get<std::string>()));
                    }
                };
                list("blocklist", blocklist);
                list("allowlist", allowlist);
            }
        }
    }
    if (!truePbr && mode != Mode::On)
    {
        if (outReport)
            *outReport = "PBR materials: PGLite TruePBR is off in settings.json\n";
        return nullptr;
    }
    impl->blocklist = std::move(blocklist);
    impl->allowlist = std::move(allowlist);
    impl->looseOrder = looseOrder;

    if (impl->readRootFile("SKSE\\Plugins\\PGLite\\modrules.json", &modRulesBytes))
    {
        if (auto m = parseJson(modRulesBytes); m && m->is_object())
            for (auto &[name, v] : m->items())
                if (v.is_object())
                {
                    const auto p = v.find("priority");
                    impl->modRules[lower(name)] = {
                        boolOf(v, "enabled").value_or(false),
                        p != v.end() && p->is_number_integer() ? p->get<int>() : -1};
                }
    }

    parseRules(*impl, outError);
    if (impl->configs.empty())
    {
        if (outReport)
            *outReport = "PBR materials: PGLite " + std::string(impl->pgliteInstalled ? "present" : "not found") +
                         ", no PBRNifPatcher configs in enabled mods\n";
        return nullptr;
    }
    impl->active = true;
    auto result = std::unique_ptr<PbrMaterialRules>(new PbrMaterialRules(std::move(impl)));
    if (outReport)
        *outReport = result->summary();
    return result;
}

PbrMaterialRules::PbrMaterialRules(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
PbrMaterialRules::~PbrMaterialRules() = default;

bool PbrMaterialRules::active() const noexcept
{
    return impl_ && impl_->active;
}

uint64_t PbrMaterialRules::key() const noexcept
{
    return impl_ && impl_->active ? impl_->key : 0;
}

PbrMaterialStats PbrMaterialRules::stats() const noexcept
{
    PbrMaterialStats s;
    if (!impl_)
        return s;
    const auto &r = *impl_;
    s.active = r.active;
    s.configFiles = r.configs.size();
    s.configs = static_cast<size_t>(std::ranges::count_if(r.configs, [](const auto &c) { return c.rank.has_value(); }));
    s.entries = r.entries.size();
    s.shapesExamined = r.shapesExamined.load();
    s.shapesPatched = r.shapesPatched.load();
    s.diffuseChanged = r.diffuseChanged.load();
    s.normalChanged = r.normalChanged.load();
    s.skippedBlockedPath = r.skippedBlockedPath.load();
    s.skippedMissingTexture = r.skippedMissingTexture.load();
    s.skippedDeleteEntry = r.skippedDeleteEntry.load();
    return s;
}

std::string PbrMaterialRules::summary() const
{
    const auto s = stats();
    if (!s.active)
        return "PBR materials: inactive\n";
    return "PBR materials: " + std::to_string(s.configs) + " active configs (" + std::to_string(s.configFiles) +
           " files, " + std::to_string(s.entries) + " entries), " + std::to_string(s.shapesPatched) + "/" +
           std::to_string(s.shapesExamined) + " shapes patched (" + std::to_string(s.diffuseChanged) +
           " diffuse, " + std::to_string(s.normalChanged) + " normal)\n";
}

bool PbrMaterialRules::patchable(std::string_view meshPath) const
{
    if (!active())
        return false;
    const std::string p = lowerVirtual(meshPath);
    if (!impl_->allowlist.empty() &&
        std::ranges::none_of(impl_->allowlist, [&](const std::string &w) { return wildcard(w, p); }))
        return false;
    return std::ranges::none_of(impl_->blocklist, [&](const std::string &w) { return wildcard(w, p); });
}

std::size_t PbrMaterialRules::Apply(std::string_view meshPath, std::span<RawSubmeshInput> shapes) const
{
    if (!active())
        return 0;
    Impl &r = *impl_;
    if (!patchable(meshPath))
    {
        r.skippedBlockedPath.fetch_add(shapes.size());
        return 0;
    }
    const std::string filterPath = lowerVirtual(meshPath);
    const auto &vfs = *r.textures;

    std::size_t patched = 0;
    const auto applyShape = [&](SnanMaterialRecord &material) {
        r.shapesExamined.fetch_add(1);
        std::array<std::string, 9> old;
        if (std::ranges::any_of(material.textureSlots, [](const std::string &s) { return !s.empty(); }))
            old = material.textureSlots;
        else
        {
            old[0] = material.diffusePath;
            old[1] = material.normalPath;
            old[2] = material.maskOrGlowPath;
            old[4] = material.envMapPath;
        }
        for (size_t i = 0; i < 9; ++i)
            old[i] = texturesPath(old[i]);

        const auto unPbr = [](std::string s) {
            return s.starts_with("textures\\pbr\\") ? "textures\\" + s.substr(13) : s;
        };
        const std::string diffuse = old[0].empty() ? std::string() : unPbr(stripExtension(old[0]));
        const std::string normal = old[1].empty() ? std::string() : unPbr(texBase(old[1], 1));

        std::map<uint32_t, std::string> matched; // entry -> chosen new base (first insertion wins)
        const auto insert = [&](uint32_t id, const std::string &texName) {
            const Entry &e = r.entries[id];
            if (e.hasNifFilter && !icontains(filterPath, e.nifFilter))
                return;
            std::string texPath = texName;
            if (texPath.starts_with("textures\\") && !texPath.starts_with("textures\\pbr\\"))
                texPath.replace(0, 9, "textures\\pbr\\");
            std::string field = e.matchField.empty() ? texPath : e.matchField;
            texPath.erase(texPath.size() - std::min(field.size(), texPath.size()));
            if (e.hasRename && lower(field) != e.rename)
                field = e.rename;
            matched.try_emplace(id, lower(texPath + field));
        };
        // Entries whose path is a suffix of the prefix, at a folder boundary.
        const auto bySuffix = [&](const std::unordered_map<std::string, std::vector<uint32_t>> &map,
                                  const std::string &prefix) {
            if (prefix.empty() || map.empty())
                return;
            std::vector<uint32_t> ids;
            for (size_t p = prefix.find('\\'); p != std::string::npos; p = prefix.find('\\', p + 1))
                if (auto it = map.find(prefix.substr(p)); it != map.end())
                    ids.insert(ids.end(), it->second.begin(), it->second.end());
            std::ranges::sort(ids);
            for (uint32_t id : ids)
                insert(id, prefix);
        };
        bySuffix(r.normalSuffix, normal);
        bySuffix(r.diffuseSuffix, diffuse);
        for (uint32_t id : r.pathContains)
            if (icontains(diffuse, r.entries[id].pathContains))
                insert(id, diffuse);
        for (size_t i = 0; i < 8; ++i)
            if (!old[i].empty())
                if (auto it = r.matchX[i].find(old[i]); it != r.matchX[i].end())
                    for (uint32_t id : it->second)
                        insert(id, texBase(old[i], i));
        if (matched.empty())
            return;

        const auto patchSlots = [&](std::array<std::string, 9> &s, const Entry &e, const std::string &m) {
            if (!e.lockDiffuse)
                s[0] = m + ".dds";
            if (!e.lockNormal)
                s[1] = m + "_n.dds";
            if (e.emissive && !e.lockEmissive)
                s[2] = *e.emissive ? m + "_g.dds" : std::string();
            if (e.parallax && !e.lockParallax)
                s[3] = *e.parallax ? m + "_p.dds" : std::string();
            s[4] = e.cubemap && !e.lockCubemap ? *e.cubemap : std::string();
            if (!e.lockRmaos)
                s[5] = m + "_rmaos.dds";
            if (!e.lockCnr)
                s[6] = e.fuzzTexture ? m + "_f.dds" : e.coatNormal ? m + "_cnr.dds" : std::string();
            if (!e.lockSubsurface)
                s[7] = e.subsurface ? m + "_s.dds" : std::string();
            for (size_t i = 0; i < 8; ++i)
                if (e.slot[i])
                    s[i] = *e.slot[i];
        };

        // One candidate per config file; its entries apply in config order. A
        // candidate whose new slots name a missing texture is dropped.
        std::map<uint32_t, std::vector<uint32_t>> byConfig;
        for (auto &[id, path] : matched)
            byConfig[r.entries[id].config].push_back(id);
        const std::vector<uint32_t> *best = nullptr;
        bool bestDeletes = false;
        int64_t bestRank = 0;
        std::array<std::string, 9> bestSlots;
        for (auto &[config, ids] : byConfig)
        {
            if (!r.configs[config].rank)
                continue;
            const bool deletes = std::ranges::any_of(ids, [&](uint32_t id) { return r.entries[id].del; });
            std::array<std::string, 9> s = old;
            if (!deletes)
            {
                for (uint32_t id : ids)
                    patchSlots(s, r.entries[id], matched.at(id));
                if (std::ranges::any_of(s, [&](const std::string &t) { return !t.empty() && !vfs.Exists(t); }))
                {
                    r.skippedMissingTexture.fetch_add(1);
                    continue;
                }
            }
            if (best && *r.configs[config].rank <= bestRank)
                continue;
            best = &ids;
            bestDeletes = deletes;
            bestSlots = s;
            bestRank = *r.configs[config].rank;
        }
        if (!best)
            return;
        // The shape's own diffuse and normal are matches too (PGPatcher's
        // Default patcher, which changes nothing): when the owning mod
        // outranks the config's mod, the shape keeps its textures.
        for (size_t i = 0; i < 2; ++i)
            if (!old[i].empty() && vfs.Exists(old[i]))
                if (const auto rank = r.ownerRank(old[i]); rank && *rank > bestRank)
                    return;
        if (bestDeletes)
        {
            // Deleting a shape would change the SNAN submesh contract. Keep
            // the shape and its original material instead of silently
            // producing geometry that no longer matches the mesh definition.
            r.skippedDeleteEntry.fetch_add(1);
            return;
        }
        float roughnessScale = 1.0f, specularLevel = 0.04f;
        for (uint32_t id : *best)
        {
            const Entry &e = r.entries[id];
            if (e.roughnessScale)
                roughnessScale = *e.roughnessScale;
            if (e.specularLevel)
                specularLevel = *e.specularLevel;
        }
        const auto &pbrMaskPath = bestSlots[5];
        const bool pbrChanged = material.pbrMaskPath != pbrMaskPath ||
                                material.pbrRoughnessScale != roughnessScale ||
                                material.pbrSpecularLevel != specularLevel;
        if (bestSlots == old && !pbrChanged)
            return;
        const bool diffuseChanged = bestSlots[0] != old[0];
        const bool normalChanged = bestSlots[1] != old[1];
        material.textureSlots = bestSlots;
        material.diffusePath = bestSlots[0];
        material.normalPath = bestSlots[1];
        material.maskOrGlowPath = bestSlots[2];
        // Slot 4 is the environment/cubemap. Slot 5 is the environment
        // mask / _rmaos slot and is kept in textureSlots, never conflated
        // with envMapPath.
        material.envMapPath = bestSlots[4];
        material.pbrMaskPath = pbrMaskPath;
        material.pbrRoughnessScale = roughnessScale;
        material.pbrSpecularLevel = specularLevel;
        r.shapesPatched.fetch_add(1);
        ++patched;
        if (diffuseChanged)
            r.diffuseChanged.fetch_add(1);
        if (normalChanged)
            r.normalChanged.fetch_add(1);
    };

    for (auto &shape : shapes)
        applyShape(shape.material);
    return patched;
}
} // namespace snan::pipeline
