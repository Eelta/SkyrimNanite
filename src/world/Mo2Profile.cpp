#include "Mo2Profile.h"
#include "core/Parallel.h"
#include <algorithm>
#include <array>
#include <fstream>
#include <unordered_map>
#include <unordered_set>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#pragma comment(lib, "version.lib")

namespace snan::world {
namespace {
namespace fs = std::filesystem;
std::vector<std::string> lines(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) throw std::runtime_error("Cannot open " + p.string());
    std::vector<std::string> result;
    for (std::string s; std::getline(in, s);) {
        if (s.starts_with("\xef\xbb\xbf")) s.erase(0, 3);
        if (s.ends_with('\r')) s.pop_back();
        if (!s.empty() && s.front() != '#' && s.front() != ';') result.push_back(std::move(s));
    }
    if (in.bad()) throw std::runtime_error("Cannot read " + p.string());
    return result;
}
fs::path utf8Path(std::string_view name) {
    return std::u8string(reinterpret_cast<const char8_t*>(name.data()), name.size());
}
bool ascii(std::string_view name) {
    return std::ranges::all_of(name, [](unsigned char c) { return c < 128; });
}
UINT legacyCodePage() {
    // The cooker and builder opt into UTF-8 in their manifests. In those processes
    // CP_ACP may itself be UTF-8 even though the mod manager wrote system ANSI.
    if (const UINT acp = GetACP(); acp != CP_UTF8) return acp;
    wchar_t number[8]{};
    if (GetLocaleInfoW(LOCALE_SYSTEM_DEFAULT, LOCALE_IDEFAULTANSICODEPAGE, number, 8))
        if (const auto page = _wtoi(number); page > 0) return UINT(page);
    return CP_UTF8;
}
std::wstring decode(std::string_view bytes, UINT page) {
    if (bytes.size() > INT_MAX) return {};
    std::wstring text(bytes.size(), L'\0');
    const int size = MultiByteToWideChar(page, MB_ERR_INVALID_CHARS, bytes.data(), int(bytes.size()), text.data(), int(text.size()));
    text.resize(size);
    return text;
}
fs::path stockPath(const Mo2Options& o) {
    if (!o.stockData.empty()) return o.stockData;
    auto stock = o.directory / "Stock Game" / "Data";
    if (fs::is_directory(stock)) return stock;
    stock = o.directory / "STOCK GAME" / "Data";
    if (fs::is_directory(stock)) return stock;
    for (auto s : lines(o.directory / "ModOrganizer.ini")) {
        if (!s.starts_with("gamePath=")) continue;
        s.erase(0, 9);
        if (s.starts_with("@ByteArray(") && s.ends_with(')')) s = s.substr(11, s.size()-12);
        for (size_t pos = 0; (pos = s.find("\\\\", pos)) != s.npos; ++pos) s.erase(pos, 1);
        return o.directory / utf8Path(s) / "Data";
    }
    throw std::runtime_error("Cannot locate stock Data directory. Supply --stock-data.");
}
// Selection and seeding depend on the winning DLL, even for the same INI.
std::pair<unsigned, unsigned> dllVersion(const fs::path& file) {
    DWORD unused{};
    const auto size = GetFileVersionInfoSizeW(file.c_str(), &unused);
    std::vector<uint8_t> data(size);
    VS_FIXEDFILEINFO* info{};
    UINT length{};
    if (!size || !GetFileVersionInfoW(file.c_str(), 0, size, data.data()) ||
        !VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &length) || !info) return {};
    return {HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS)};
}
void findSwaps(Mo2Profile& result, const std::vector<fs::path>& roots,
               const std::unordered_map<std::string, fs::path>& files) {
    std::vector<SwapFile> swaps;
    for (const auto& [name, path] : files) {
        if (name.contains('\\') || path.extension() != L".ini") continue;
        const auto real = path.filename().string();
        if (real.contains("_SWAP")) swaps.push_back({real, path});
    }
    if (swaps.empty()) return;
    const auto dll = fs::path("SKSE") / "Plugins" / "po3_BaseObjectSwapper.dll";
    const auto owner = std::ranges::find_if(roots, [&](const auto& r) { return fs::exists(r / dll); });
    if (owner == roots.end()) return;
    const auto [major, minor] = dllVersion(*owner / dll);
    if (major != 3 && !(major == 2 && minor == 6)) {
        result.swapWarning = "Base Object Swapper " + std::to_string(major) + "." + std::to_string(minor) +
                             " is not supported. Its swapped objects keep their original models at a distance.";
        return;
    }
    constexpr std::array versions{SwapVersion::v30, SwapVersion::v31, SwapVersion::v32,
                                  SwapVersion::v33, SwapVersion::v34, SwapVersion::v35};
    const auto version = major == 2 ? SwapVersion::v26 : versions[std::min<size_t>(minor, versions.size() - 1)];
    for (auto& swap : swaps) swap.version = version;
    std::ranges::sort(swaps, {}, &SwapFile::name);
    result.swaps = std::move(swaps);
}
// The few roots with SKSE plugins. Asking every mod for each file takes a while in a big profile.
std::vector<fs::path> skseRoots(const std::vector<fs::path>& roots) {
    std::vector<char> found(roots.size());
    ParallelFor(roots.size(), std::thread::hardware_concurrency(), [&](size_t i) {
        std::error_code ec; // Without a clear answer the root stays, and the question for the file decides.
        found[i] = fs::status(roots[i] / "SKSE" / "Plugins", ec).type() != fs::file_type::not_found;
    });
    std::vector<fs::path> out;
    for (size_t i = 0; i < roots.size(); ++i) if (found[i]) out.push_back(roots[i]);
    return out;
}
Mo2Season findSeason(const std::string& season, const std::vector<fs::path>& roots,
                     const std::unordered_map<std::string, fs::path>& files) {
    Mo2Season result;
    if (season.empty()) return result;
    if (!IsSeason(season)) throw std::invalid_argument("The season must be win, spr, sum or aut");
    const auto owner = [&](const char* name) {
        const auto file = fs::path("SKSE") / "Plugins" / name;
        const auto it = std::ranges::find_if(roots, [&](const auto& r) { return fs::exists(r / file); });
        return it == roots.end() ? fs::path{} : *it / file;
    };
    if (owner("po3_SeasonsOfSkyrim.dll").empty()) throw std::runtime_error("Seasons of Skyrim is not enabled in this profile");
    auto& out = result.files;
    out.settings = owner("po3_SeasonsOfSkyrim.ini");
    if (out.settings.empty()) throw std::runtime_error("po3_SeasonsOfSkyrim.ini is missing. Start the game once to create it.");
    out.season = season;
    const auto suffix = "_" + season + ".ini";
    constexpr std::string_view generated = "seasons\\mainformswap_win.ini";
    for (const auto& [name, path] : files)
        if (name.starts_with("seasons\\") && name.find('\\', 8) == name.npos && name.ends_with(suffix) && name != generated)
            out.files.push_back({path.filename().string(), path});
    std::ranges::sort(out.files, {}, [](const SwapFile& f) { return NormalizeVirtualPath(f.name); });
    if (season != "win") return result;
    for (const auto& [name, path] : files)
        if (name.starts_with("seasons\\") && name.find('\\', 8) == name.npos && name.ends_with("_nosnow.ini"))
            out.noSnow.push_back({path.filename().string(), path});
    std::ranges::sort(out.noSnow, {}, [](const SwapFile& f) { return NormalizeVirtualPath(f.name); });
    std::ifstream in(out.settings, std::ios::binary);
    const std::string settings(std::istreambuf_iterator<char>(in), {});
    if (!SeasonSwaps::UsesGeneratedList(settings)) return result;
    if (const auto main = files.find(std::string(generated)); main != files.end())
        out.files.insert(out.files.begin(), {main->second.filename().string(), main->second});
    else result.warning = "MainFormSwap_WIN.ini is missing, so most rocks and buildings stay bare in winter. "
                                "Start the game once with this load order, then build again.";
    return result;
}
bool master(const fs::path& file, const std::string& name) {
    if (name.ends_with(".esm") || name.ends_with(".esl")) return true;
    std::array<uint32_t, 3> header{};
    std::ifstream in(file, std::ios::binary);
    return in.read(reinterpret_cast<char*>(header.data()), sizeof(header)) && header[0] == 0x34534554 && (header[2] & 1);
}
bool baseArchive(const std::string& name) {
    return name.starts_with("skyrim - ") || name == "_resourcepack.bsa";
}
std::vector<std::string> selectFiles(Mo2Profile& result, const Mo2Options& o, const fs::path& profile,
                                     const std::vector<fs::path>& roots,
                                     const std::unordered_map<std::string, fs::path>& files) {
    const bool plain = !o.gameData.empty();
    PluginNames pluginNames;
    for (const auto& [key, path] : files)
        if (!key.contains('\\') && (key.ends_with(".esm") || key.ends_with(".esp") || key.ends_with(".esl")))
            pluginNames.Add(key);
    std::unordered_set<std::string> active;
    std::vector<std::string> fallback;
    for (auto name : {"skyrim.esm", "update.esm", "dawnguard.esm", "hearthfires.esm", "dragonborn.esm"}) {
        if (files.contains(name)) { active.insert(name); fallback.emplace_back(name); }
    }
    // MO2 keeps loadorder.txt in step with the game. Elsewhere it may be left over from another tool,
    // so the Creation Club list and plugins.txt decide, as they do in the game.
    const auto orderFile = plain ? o.gameData.parent_path() / "Skyrim.ccc" : profile / "loadorder.txt";
    auto order = fs::exists(orderFile) ? lines(orderFile) : std::vector<std::string>{};
    if (plain) order.insert(order.begin(), fallback.begin(), fallback.end());
    for (auto& line : order) {
        line = pluginNames.Match(line);
        if (plain && !files.contains(line)) continue;
        if ((line.starts_with("cc") && (line.ends_with(".esm") || line.ends_with(".esl"))) ||
            line == "_resourcepack.esl") active.insert(line);
    }
    for (const auto& line : lines(profile / "plugins.txt")) {
        if (!line.starts_with('*')) continue;
        auto name = pluginNames.Match(std::string_view(line).substr(1));
        if (name.contains('\\') || !(name.ends_with(".esm") || name.ends_with(".esp") || name.ends_with(".esl"))) {
            if (o.lenient) { result.skipped.push_back("Invalid active plugin: " + line); continue; }
            throw std::runtime_error("Invalid active plugin: " + line);
        }
        active.insert(name);
        fallback.push_back(name);
    }
    order.append_range(fallback);
    if (plain) std::ranges::stable_partition(order, [&](const auto& name) {
        const auto it = files.find(name);
        return it != files.end() && master(it->second, name);
    });
    std::vector<std::string> stems;
    std::unordered_set<std::string> included;
    for (const auto& name : order) {
        if (included.contains(name)) continue;
        auto it = files.find(name);
        const bool listed = active.erase(name) != 0;
        // MO2/the engine loads master-flagged .esp files as masters even when
        // plugins.txt omits them (USSEP is the common example). loadorder.txt
        // still names them; a non-flagged .esp or a disabled plugin in the
        // load order must keep the old behaviour and stay inactive.
        const bool autoMasterEsp = name.ends_with(".esp") && it != files.end() && master(it->second, name);
        if (!listed && !autoMasterEsp) continue;
        if (it == files.end()) {
            // No file means no runtime slot. A present file with a missing master
            // is different: the scanner keeps its slot and omits only its records.
            included.insert(name);
            if (o.lenient) { result.skipped.push_back("Missing active plugin: " + name); continue; }
            throw std::runtime_error("Missing active plugin: " + name);
        }
        included.insert(name);
        result.plugins.push_back(it->second);
        if (!o.includeDynDolod && (name == "dyndolod.esm" || name == "dyndolod.esp" || name == "occlusion.esp"))
            result.omittedRecords.push_back(name);
        else stems.push_back(name.substr(0, name.size() - 4));
    }
    std::unordered_set<std::string> enabled(stems.begin(), stems.end());
    std::unordered_map<std::string, std::vector<std::string>> archives;
    std::vector<std::string> stock;
    for (const auto& [name, path] : files) {
        if (!name.ends_with(".bsa") || name.contains('\\')) continue;
        if (baseArchive(name)) { stock.push_back(name); continue; }
        auto stem = name.substr(0, name.size() - 4);
        while (!enabled.contains(stem)) {
            auto pos = stem.rfind(" - ");
            if (pos == stem.npos) break;
            stem.resize(pos);
        }
        if (enabled.contains(stem)) archives[stem].push_back(name);
    }
    std::vector<std::string> mounted;
    auto mount = [&](std::vector<std::string>& names) {
        std::ranges::sort(names, [](const auto& a, const auto& b) {
            // The unsuffixed archive mounts before any secondary archives.
            return a.size() == b.size() ? a < b : a.size() < b.size();
        });
        mounted.append_range(names);
        names.clear(); // An .esm and an .esp can share one archive.
    };
    mount(stock);
    for (auto& stem : stems) if (auto it = archives.find(stem); it != archives.end()) mount(it->second);
    const auto skse = skseRoots(roots);
    findSwaps(result, skse, files);
    auto season = findSeason(o.season, skse, files);
    result.season = std::move(season.files);
    result.seasonWarning = std::move(season.warning);
    for (const auto& name : o.moreSeasons) result.moreSeasons.push_back(findSeason(name, skse, files));
    return mounted;
}
}

bool PluginNames::Less::operator()(const std::wstring& a, const std::wstring& b) const {
    return CompareStringOrdinal(a.data(), int(a.size()), b.data(), int(b.size()), TRUE) == CSTR_LESS_THAN;
}
void PluginNames::Add(const std::string& name) {
    if (!ascii(name)) nonAscii_.emplace(utf8Path(name).wstring(), name);
}
std::string PluginNames::Match(std::string_view bytes) const {
    if (ascii(bytes)) return NormalizeVirtualPath(bytes);
    // Decode before normalizing: even a backslash can be part of a multibyte character.
    const auto utf8 = decode(bytes, CP_UTF8);
    if (!utf8.empty())
        if (const auto it = nonAscii_.find(utf8); it != nonAscii_.end()) return it->second;
    static const UINT page = legacyCodePage();
    const auto ansi = decode(bytes, page);
    if (!ansi.empty())
        if (const auto it = nonAscii_.find(ansi); it != nonAscii_.end()) return it->second;
    const auto text = fs::path(utf8.empty() ? ansi : utf8).u8string();
    return NormalizeVirtualPath({reinterpret_cast<const char*>(text.data()), text.size()});
}

Mo2Profile MountMo2Profile(VirtualFileSystem& vfs, const Mo2Options& o, const std::function<void(const Mo2Profile&)>& ready) {
    Mo2Profile result;
    std::vector<fs::path> roots;
    const bool plain = !o.gameData.empty();
    const auto profile = plain ? o.pluginLists : o.directory / "profiles" / o.profile;
    if (plain) {
        if (o.pluginLists.empty() || !o.directory.empty() || !o.profile.empty())
            throw std::invalid_argument("The game's Data folder needs the folder with plugins.txt and no MO2 profile");
        roots.push_back(o.gameData);
        result.modRoots.push_back({"", o.gameData});
    } else {
        if (o.directory.empty() || o.profile.empty() || o.profile.has_parent_path() ||
            o.profile == "." || o.profile == "..") throw std::invalid_argument("Supply --mo2-dir and --mo2-profile NAME");
        // Resolve the shared roots once. MO2 instances with junction-backed mod directories
        // can otherwise exceed Win32 path limits just by adding the instance prefix.
        const auto mods = fs::weakly_canonical(o.directory / "mods");
        if (fs::is_directory(o.directory / "overwrite")) {
            roots.push_back(fs::canonical(o.directory / "overwrite"));
            result.modRoots.push_back({"overwrite", roots.back()});
        }
        for (const auto& line : lines(profile / "modlist.txt")) {
            if (!line.starts_with('+')) continue;
            auto name = line.substr(1);
            auto path = utf8Path(name);
            if (name.empty() || path.has_parent_path() || path == "." || path == "..")
                throw std::runtime_error("Invalid MO2 mod name: " + name);
            if (NormalizeVirtualPath(name).ends_with("_separator")) continue;
            if (o.lenient && !fs::is_directory(mods / path)) {
                result.skipped.push_back("Missing mod folder: " + name);
                continue;
            }
            roots.push_back(mods / path);
            result.modRoots.push_back({name, roots.back()});
            ++result.modCount;
        }
        const auto stock = stockPath(o);
        roots.push_back(stock);
        result.modRoots.push_back({"", stock});
    }
    constexpr std::array<std::string_view, 4> folders{"meshes", "textures", "grass", "seasons"};
    std::vector<std::string> mounted;
    vfs.MountIndexedLooseRoots(roots, folders, [&] {
        mounted = selectFiles(result, o, profile, roots, vfs.IndexedLoose());
        if (ready) ready(result);
    });
    const auto& files = vfs.IndexedLoose();
    std::vector<fs::path> paths;
    for (const auto& name : mounted) paths.push_back(files.at(name));
    const auto errors = vfs.MountArchives(paths, !o.lenient);
    for (size_t i = 0; i < mounted.size(); ++i) {
        if (!errors[i].empty()) {
            result.skipped.push_back("Unreadable archive: " + mounted[i] + " (" + errors[i] + ")");
            continue;
        }
        result.archives.push_back(std::move(paths[i]));
        ++result.archiveCount;
    }
    return result;
}
}
