#include "Mo2Profile.h"
#include "WorldCacheFormat.h"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <stdexcept>
#include <unordered_set>

namespace fs = std::filesystem;
using namespace snan::world;
namespace {
constexpr auto usage = "snan_scan_world (--data <DataDir> [--plugins A.esm,B.esp ...] | --mo2-dir DIR --mo2-profile NAME [--stock-data DIR] [--include-dyndolod] [--season win|spr|sum|aut]) "
                       "[--list-worlds [--json]] [--world 0x0000003C|EditorID|all] [--out file.swld] [--verify-bsa]";
std::string jsonEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", c);
            out += buf;
        } else out.push_back(static_cast<char>(c));
    }
    return out;
}
std::optional<uint32_t> tryParseWorldId(std::string_view s) {
    if (s == "all" || s == "ALL") return 0u;
    bool hex = s.starts_with("0x") || s.starts_with("0X");
    if (hex) s.remove_prefix(2);
    else if (s.size() == 8 && std::ranges::all_of(s, [](char c) {
                 return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
             }))
        hex = true;
    uint32_t id{};
    auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), id, hex ? 16 : 10);
    if (error != std::errc{} || end != s.data() + s.size()) return std::nullopt;
    return id;
}
void mountArchives(VirtualFileSystem& vfs, const fs::path& data, const std::vector<fs::path>& plugins) {
    vfs.MountLooseRoot(data);
    std::vector<fs::path> archives;
    for (const auto& e : fs::directory_iterator(data))
        if (NormalizeVirtualPath(e.path().extension().string()) == ".bsa") archives.push_back(e.path());
    std::ranges::sort(archives);
    for (const auto& plugin : plugins) {
        auto stem = NormalizeVirtualPath(plugin.stem().string());
        for (const auto& path : archives) {
            auto archive = NormalizeVirtualPath(path.stem().string());
            if (archive == stem || archive.starts_with(stem + " - ")) vfs.MountArchive(path);
        }
    }
}
}

int main(int argc, char** argv) try {
    fs::path data, out;
    Mo2Options mo2;
    std::vector<fs::path> plugins;
    bool verify = false, listWorlds = false, jsonOut = false;
    std::string worldSpec = "0x3c";
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto next = [&]() -> std::string {
            if (++i == argc || std::string_view(argv[i]).starts_with("--")) throw std::runtime_error(usage);
            return argv[i];
        };
        if (arg == "--data") data = next();
        else if (arg == "--mo2-dir") mo2.directory = next();
        else if (arg == "--mo2-profile") mo2.profile = next();
        else if (arg == "--season") mo2.season = next();
        else if (arg == "--stock-data") mo2.stockData = next();
        else if (arg == "--include-dyndolod") mo2.includeDynDolod = true;
        else if (arg == "--list-worlds") listWorlds = true;
        else if (arg == "--json") jsonOut = true;
        else if (arg == "--out") out = next();
        else if (arg == "--world") worldSpec = next();
        else if (arg == "--verify-bsa") verify = true;
        else if (arg == "--plugins") {
            do {
                auto list = next();
                for (size_t pos = 0; pos < list.size();) {
                    auto end = list.find_first_of(",;", pos);
                    auto name = list.substr(pos, end == list.npos ? end : end - pos);
                    if (name.empty()) throw std::runtime_error("Empty plugin name");
                    plugins.emplace_back(name);
                    if (end == list.npos) break;
                    pos = end + 1;
                }
            } while (i + 1 < argc && !std::string_view(argv[i+1]).starts_with("--"));
        } else if (arg == "--help") { std::cout << usage << '\n'; return 0; }
        else throw std::runtime_error(usage);
    }
    VirtualFileSystem vfs;
    Mo2Profile profile;
    if (!mo2.directory.empty() || !mo2.profile.empty()) {
        if (!data.empty() || !plugins.empty()) throw std::invalid_argument(usage);
        auto start = std::chrono::steady_clock::now();
        profile = MountMo2Profile(vfs, mo2);
        plugins = profile.plugins;
        if (!jsonOut)
            std::cout << "MO2: " << profile.modCount << " mods, " << profile.archiveCount << " archives, "
                      << profile.omittedRecords.size() << " generated plugins omitted, "
                      << std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count() << " s mount\n";
    } else {
        if (data.empty()) throw std::invalid_argument(usage);
        if (plugins.empty()) plugins = {"Skyrim.esm","Update.esm","Dawnguard.esm","HearthFires.esm","Dragonborn.esm"};
        for (auto& p : plugins) p = data / p;
        if (verify) mountArchives(vfs, data, plugins);
    }
    if (listWorlds) {
        const auto worlds = EnumerateWorldspaces(plugins, profile.omittedRecords);
        if (jsonOut) {
            std::cout << "[\n";
            for (size_t i = 0; i < worlds.size(); ++i) {
                const auto& w = worlds[i];
                char fidBuf[16], parentBuf[16];
                std::snprintf(fidBuf, sizeof(fidBuf), "%08X", w.formId);
                std::snprintf(parentBuf, sizeof(parentBuf), "%08X", w.parentWorld);
                std::cout << "  {\"form_id\":\"" << fidBuf << "\",\"editor_id\":\"" << jsonEscape(w.editorId)
                          << "\",\"owner_plugin\":\"" << jsonEscape(w.ownerPlugin)
                          << "\",\"parent_world\":\"" << parentBuf
                          << "\",\"parent_use_flags\":" << w.parentUseFlags
                          << ",\"flags\":" << static_cast<unsigned>(w.flags)
                          << ",\"cells\":" << w.cellCount
                          << ",\"land_cells\":" << w.landCellCount
                          << ",\"refs\":" << w.refCount
                          << ",\"bounds\":[" << w.minCellX << "," << w.minCellY << "," << w.maxCellX << "," << w.maxCellY << "]"
                          << ",\"out_of_window\":" << (w.outOfActiveCellWindow ? "true" : "false")
                          << ",\"lod_candidate\":" << (w.hasLodCandidate ? "true" : "false") << "}"
                          << (i + 1 < worlds.size() ? ",\n" : "\n");
            }
            std::cout << "]\n";
        } else {
            std::cout << "FormID    LOD  Refs     Cells  Land  Flags  Parent    EditorID (Owner)\n";
            for (const auto& w : worlds) {
                char line[256];
                std::snprintf(line, sizeof(line), "%08X  %-3s  %7u  %5u  %4u  0x%02X   %08X  ",
                              w.formId, w.hasLodCandidate ? "yes" : "no", w.refCount, w.cellCount, w.landCellCount,
                              static_cast<unsigned>(w.flags), w.parentWorld);
                std::cout << line << w.editorId << " (" << w.ownerPlugin << ")\n";
            }
        }
        return 0;
    }
    uint32_t world = 0x3c;
    if (auto parsed = tryParseWorldId(worldSpec)) {
        world = *parsed;
    } else {
        const auto worlds = EnumerateWorldspaces(plugins, profile.omittedRecords);
        world = ResolveWorldspaceSpec(worlds, worldSpec, true);
    }
    EmittanceCatalog emittance;
    const auto scan = ScanWorldspace(plugins, world, profile.omittedRecords, nullptr, nullptr, nullptr, nullptr, false,
                                     false, &emittance, nullptr, false, profile.swaps, &profile.season);
    const auto& s = scan.stats;
    std::cout << "World 0x" << std::hex << world << std::dec << ", " << s.plugins << " plugins, "
              << std::fixed << std::setprecision(2) << s.parseMs << " ms\n"
              << s.refsSeen << " REFR records, " << s.deleted << " deleted, " << s.disabled
              << " initially disabled, " << s.editorMarkers << " editor markers omitted\n"
              << s.active << " active, " << s.uniqueNifs << " unique NIFs, "
              << s.trees << " trees, " << s.statics << " statics\n"
              << s.swapped << " objects swapped by " << s.swapRules << " Base Object Swapper rules, "
              << s.swapUnresolved << " unresolved. " << profile.swapWarning << '\n';
    if (profile.season.Active())
        std::cout << "Season " << profile.season.season << ": " << s.seasonSwapped << " objects swapped and " << s.seasonHidden
                  << " hidden by " << s.seasonRules << " rules, " << s.seasonUnresolved << " unresolved (ground rules need a bake). "
                  << profile.seasonWarning << '\n';
    std::vector<uint32_t> counts(scan.meshes.size()), order(scan.meshes.size());
    constexpr std::array labels{"STAT", "TREE", "MSTT", "ACTI", "DOOR", "FURN", "CONT"};
    std::array<uint32_t, labels.size()> placements{};
    std::array<std::unordered_set<uint32_t>, labels.size()> models;
    for (const auto& r : scan.instances) {
        ++counts[r.meshIndex];
        const auto type = static_cast<size_t>(r.type);
        ++placements[type];
        models[type].insert(r.meshIndex);
    }
    std::cout << "Form type  Instances  Unique NIFs\n";
    for (size_t i = 0; i < labels.size(); ++i)
        std::cout << labels[i] << std::setw(15) << placements[i] << std::setw(13) << models[i].size() << '\n';
    std::iota(order.begin(), order.end(), 0u);
    std::stable_sort(order.begin(), order.end(), [&](auto a, auto b) { return counts[a] > counts[b]; });
    std::cout << "Most frequent meshes\n";
    for (size_t i = 0; i < std::min<size_t>(15, order.size()); ++i)
        std::cout << counts[order[i]] << "  " << scan.meshes[order[i]].path << '\n';
    std::cout << scan.snow.size() << " directional snow base records\n";
    if (!emittance.sources.empty())
        std::cout << emittance.sources.size() << " XEMI emittance sources (" << emittance.assignments.size()
                  << " placements)\n";
    if (!out.empty()) {
        SaveSwldFile(out, scan);
        if (!emittance.sources.empty()) {
            auto semi = out;
            semi.replace_extension(".semi");
            SaveEmittanceCatalog(semi, emittance);
        }
    }
    if (verify) {
        size_t hits = 0;
        std::vector<uint8_t> bytes;
        for (const auto& mesh : scan.meshes) {
            if (vfs.ReadFile(mesh.path, bytes) && bytes.size() >= 20 &&
                std::string_view(reinterpret_cast<const char*>(bytes.data()), 20) == "Gamebryo File Format") ++hits;
            else std::cout << "Missing or invalid NIF: " << mesh.path << '\n';
        }
        std::cout << hits << '/' << scan.meshes.size() << " valid NIF headers ("
                  << (scan.meshes.empty() ? 0. : 100. * hits / scan.meshes.size()) << "%)\n";
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}

