#include "Bake.h"
#include "pipeline/ProfileSources.h"
#include <Windows.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <fstream>
#include <random>
using namespace snan;
using namespace snan::autocook;

namespace {
struct Folder {
    fs::path path = fs::temp_directory_path() / ("snan-autocook-" + std::to_string(std::random_device{}()));
    Folder() {
        fs::create_directories(path);
        SetEnvironmentVariableW(L"SKYRIMNANITE_USER_FOLDER", (path / "user").c_str());
    }
    ~Folder() {
        SetEnvironmentVariableW(L"SKYRIMNANITE_USER_FOLDER", nullptr);
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};
void write(const fs::path& file, std::string_view text) {
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << text;
}
Game makeGame(const fs::path& root) {
    write(root / "Data/Skyrim.esm", "TES4");
    write(root / "Data/Mod.esp", "TES4");
    write(root / "Skyrim.ccc", "ccTest.esl\r\n");
    write(root / "lists/plugins.txt", "# comment\r\n*Mod.esp\r\nOff.esp\r\n");
    return {root / "Data", root / "lists", root / "SkyrimPrefs.ini"};
}
} // namespace

TEST_CASE("The seasons to bake follow the plugin's own setting", "[synthetic][autocook]") {
    using V = std::vector<std::string>;
    CHECK(SeasonsToBake("") == V{});
    CHECK(SeasonsToBake("[Settings]\r\nSeason Type = 0\r\n") == V{});
    CHECK(SeasonsToBake("[Settings]\nSeason Type = 1\n") == V{"win"});
    CHECK(SeasonsToBake("[Settings]\nSeason Type = 3\n") == V{});
    CHECK(SeasonsToBake("[Settings]\nSeason Type = 4\n") == V{"aut"});
    CHECK(SeasonsToBake("; note\n[Settings]\nseason type=5 ; calendar\n") == V{"win", "aut"});
    CHECK(SeasonsToBake("[Settings]\nOther = 1\n") == V{"win", "aut"});
    CHECK(SimpleSnow("[Display]\nbEnableImprovedSnow=0\n"));
    CHECK_FALSE(SimpleSnow("[Display]\nbEnableImprovedSnow=1\n"));
    CHECK_FALSE(SimpleSnow("[Other]\nbEnableImprovedSnow=0\n"));
}

TEST_CASE("The cache goes to the first drive with comfortable room", "[synthetic][autocook]") {
    CHECK(PickDrive({{"C:/a", 21 * kGiB}, {"E:/b", 900 * kGiB}}) == "C:/a");
    CHECK(PickDrive({{"C:/a", 19 * kGiB}, {"E:/b", 900 * kGiB}}) == "E:/b");
    CHECK(PickDrive({{"C:/a", 9 * kGiB}, {"E:/b", 12 * kGiB}}) == "E:/b");
    CHECK(PickDrive({}).empty());
    Folder temp;
    Settings settings;
    settings.location = "Q:/mine";
    CHECK(ChooseLocation(settings, "C:/Skyrim", "id") == "Q:/mine");
}

TEST_CASE("Another drive takes the cache when the usual ones are full", "[synthetic][autocook]") {
    Folder temp;
    const auto c = temp.path / "c", game = temp.path / "game", d = temp.path / "d", e = temp.path / "e";
    int asked = 0;
    const auto choose = [&](std::uint64_t user, std::uint64_t own, std::vector<Drive> others) {
        asked = 0;
        return ChooseDrive({{c, user * kGiB}, {game, own * kGiB}}, [&] { ++asked; return others; }, "id");
    };
    CHECK(choose(7, 7, {{d, 30 * kGiB}, {e, 160 * kGiB}}) == e);
    CHECK(choose(7, 7, {{d, 160 * kGiB}, {e, 30 * kGiB}}) == d);
    CHECK(choose(7, 25, {{d, 160 * kGiB}}) == game);
    CHECK(choose(20, 7, {{d, 160 * kGiB}}) == c);
    CHECK(choose(7, 7, {{d, 12 * kGiB}, {e, 9 * kGiB}}) == d);
    CHECK(choose(7, 9, {{d, 8 * kGiB}}) == game);
    CHECK(choose(7, 7, {}) == c);

    const auto build = [](const fs::path& drive) {
        fs::create_directories(drive / "id" / "build-1");
        Record r;
        r.build = "build-1";
        SaveRecord(drive / "id", r);
    };
    // A build stays where it is, also after room was made on the usual drive.
    build(d);
    CHECK(choose(90, 90, {{d, 2 * kGiB}, {e, 500 * kGiB}}) == d);
    CHECK(asked == 1);
    // With one on a usual drive nobody wakes the others.
    build(game);
    CHECK(choose(7, 7, {{d, 500 * kGiB}}) == game);
    CHECK(asked == 0);
}

TEST_CASE("Asking whether a drive can be written leaves nothing behind", "[synthetic][autocook]") {
    Folder temp;
    CHECK(Writable(temp.path / "not yet" / "there"));
    CHECK(fs::is_empty(temp.path));
    CHECK_FALSE(Writable("\\\\?\\Volume{00000000-0000-0000-0000-000000000000}\\SkyrimNaniteCache"));
}

TEST_CASE("Settings come from the mod, then from the player", "[synthetic][autocook]") {
    Folder temp;
    write(temp.path / "mod.ini", "[Cache]\nAutoBuild=true\nDetail=auto\nCachePath=\nWorlds=0x3C, DLC2SolstheimWorld, bad\"name, 0x04000801, tamriel\n");
    auto s = Settings::Load(temp.path / "mod.ini", temp.path / "own.ini");
    CHECK(s.automatic);
    CHECK(s.detail == Detail::Auto);
    CHECK(s.location.empty());
    CHECK(s.worlds == std::vector<std::string>{"Tamriel", "DLC2SolstheimWorld", "0x04000801"});
    write(GlobalSettings(), "[Cache]\nCachePath=D:\\Cache\nDetail=balanced\n");
    write(temp.path / "own.ini", "[Cache]\nDetail=high\nAutoBuild=false\n");
    s = Settings::Load(temp.path / "mod.ini", temp.path / "own.ini");
    CHECK(s.detail == Detail::High);
    CHECK_FALSE(s.automatic);
    CHECK(s.location == "D:\\Cache");
}

TEST_CASE("Only installed DLC joins the default bake, independently of plugins.txt", "[synthetic][autocook]") {
    Folder temp;
    const auto game = makeGame(temp.path);
    using Worlds = std::vector<std::string>;
    const auto settings = Settings::Load(temp.path / "missing.ini", {});
    CHECK(settings.worlds == Worlds{"Tamriel", "DLC2SolstheimWorld", "DLC01FalmerValley"});
    const auto plan = [&] { return MakePlan(game, settings); };
    CHECK(plan().worlds == Worlds{"Tamriel"});
    const auto key = InputKey(game, plan());
    write(game.data / "Dragonborn.esm", "TES4");
    CHECK(plan().worlds == Worlds{"Tamriel", "DLC2SolstheimWorld"});
    CHECK(InputKey(game, plan()) != key);
    write(game.data / "Dawnguard.esm", "TES4");
    CHECK(plan().worlds == settings.worlds);
    fs::remove(game.data / "Dragonborn.esm");
    CHECK(plan().worlds == Worlds{"Tamriel", "DLC01FalmerValley"});
    write(temp.path / "own.ini", "[Cache]\nWorlds=dlc2solstheimworld,MyIsland,0x06000800\n");
    CHECK(MakePlan(game, Settings::Load({}, temp.path / "own.ini")).worlds == Worlds{"MyIsland", "0x06000800"});
    fs::remove(game.data / "Dawnguard.esm");
    CHECK(InputKey(game, plan()) == key);
}

TEST_CASE("The key changes with the mod list and not with noise around it", "[synthetic][autocook]") {
    Folder temp;
    const auto game = makeGame(temp.path);
    const Plan plan = MakePlan(game, {});
    const auto key = [&] { return InputKey(game, plan); };
    const auto first = key();
    CHECK(key() == first);
    write(temp.path / "lists/plugins.txt", "# another comment\n*mod.esp\nOff.esp\n");
    CHECK(key() == first);
    write(game.data / "readme.txt", "unrelated");
    CHECK(key() == first);
    write(temp.path / "lists/plugins.txt", "*Mod.esp\n*Off.esp\n");
    const auto enabled = key();
    CHECK(enabled != first);
    write(game.data / "New.bsa", "BSA");
    const auto archive = key();
    CHECK(archive != enabled);
    write(game.data / "Trees_SWAP.ini", "[Forms]\n");
    const auto swap = key();
    CHECK(swap != archive);
    // Written again at every start by a plugin of the list, with the same text.
    fs::last_write_time(game.data / "Trees_SWAP.ini", fs::last_write_time(game.data / "Trees_SWAP.ini") + std::chrono::hours(1));
    CHECK(key() == swap);
    write(game.data / "Trees_SWAP.ini", "[Forms]!");
    CHECK(key() != swap);
    write(game.data / "Trees_SWAP.ini", "[Forms]\n1|2\n");
    CHECK(key() != swap);
    const auto grass = key();
    write(game.data / "Grass/Tamrielx0000y0000.cgid", "grass");
    CHECK(key() != grass);
    auto other = plan;
    other.detail = Detail::Balanced;
    CHECK(InputKey(game, other) != key());
}

TEST_CASE("A build is current until something it used changes", "[synthetic][autocook]") {
    Folder temp;
    const auto game = makeGame(temp.path);
    const Plan plan = MakePlan(game, {});
    const auto folder = temp.path / "cache/Profile-1";
    CHECK(Inspect(game, plan, folder).build.empty());
    CHECK_FALSE(Inspect(game, plan, folder).reason.empty());

    write(game.data / "meshes/rock.nif", "rock");
    const auto world = folder / "build-1/0000003C";
    write(world / "world.swld", "placements");
    write(world / "world.sman", "geometry");
    pipeline::ProfileSources sources;
    sources.world = 60;
    sources.assets = {pipeline::IdentifyProfileFile("meshes\\rock.nif", game.data / "meshes/rock.nif"),
                      pipeline::IdentifyProfileFile("meshes\\missing.nif", game.data / "meshes/missing.nif", true)};
    sources.plugins = {pipeline::IdentifyProfileFile("skyrim.esm", game.data / "Skyrim.esm")};
    sources.full = {"skyrim.esm"};
    pipeline::SaveProfileSources(world / "world.ssrc", sources);
    Record record;
    record.build = "build-1";
    record.key = InputKey(game, plan);
    record.rebuiltFor = "first";
    record.failedMeshes = 7;
    record.failedPlacements = 13;
    SaveRecord(folder, record);
    auto v = Inspect(game, plan, folder);
    INFO(v.reason);
    CHECK(v.Current());
    // No DLC installed. A Tamriel-only build stays current until a master appears.
    CHECK(Inspect(game, MakePlan(game, {}), folder).Current());
    write(game.data / "Dragonborn.esm", "TES4");
    CHECK_FALSE(Inspect(game, MakePlan(game, {}), folder).Current());
    fs::remove(game.data / "Dragonborn.esm");
    CHECK(Inspect(game, MakePlan(game, {}), folder).Current());
    const auto loaded = LoadRecord(folder);
    REQUIRE(loaded);
    CHECK(loaded->failedMeshes == 7);
    CHECK(loaded->failedPlacements == 13);
    CHECK(loaded->rebuiltFor == "first");

    // The game loaded something else. That is worth one new build, not one per launch.
    CHECK_FALSE(ReportMismatch(folder, "first"));
    CHECK(Inspect(game, plan, folder).Current());
    CHECK(ReportMismatch(folder, "Full slot 3 differs"));
    CHECK(Inspect(game, plan, folder).reason == "Full slot 3 differs");
    ClearRequests(folder);

    write(game.data / "meshes/missing.nif", "now it is here");
    CHECK_FALSE(Inspect(game, plan, folder).Current());
    fs::remove(game.data / "meshes/missing.nif");
    CHECK(Inspect(game, plan, folder).Current());
    write(game.data / "meshes/rock.nif", "a bigger rock");
    v = Inspect(game, plan, folder);
    CHECK_FALSE(v.Current());
    CHECK(v.reason.contains("rock.nif"));

    SaveFailure(folder, {v.key, "No space\nleft"});
    CHECK(Inspect(game, plan, folder).failed == "No space left");
    RequestRebuild(folder, "You asked");
    CHECK(Inspect(game, plan, folder).failed.empty());
    fs::remove_all(folder / "build-1");
    CHECK_FALSE(LoadRecord(folder));
}

TEST_CASE("A list of mods keeps its name between launches", "[synthetic][autocook]") {
    const Game game{"C:/Skyrim/Data", "C:/lists", {}};
    const auto id = ProfileId(game, ModOrganizer{"E:/MO2", "Nanite - ENB (2)"});
    CHECK(id.starts_with("Nanite-ENB-2-"));
    CHECK(id == ProfileId(game, ModOrganizer{"e:/mo2", "Nanite - ENB (2)"}));
    CHECK(id != ProfileId(game, ModOrganizer{"E:/Other", "Nanite - ENB (2)"}));
    CHECK(ProfileId(game, {}).starts_with("Skyrim-"));
}

TEST_CASE("Outside a virtual file system the real path is the path", "[synthetic][autocook]") {
    Folder temp;
    write(temp.path / "file.txt", "text");
    CHECK(fs::equivalent(PhysicalPath(temp.path / "file.txt"), temp.path / "file.txt"));
    CHECK(fs::equivalent(PhysicalPath(temp.path), temp.path));
    CHECK(PhysicalPath(temp.path / "none").empty());
}

TEST_CASE("A damaged install is tried again and leaves nothing behind", "[synthetic][autocook]") {
    Folder temp;
    BakeRequest r;
    r.game = makeGame(temp.path);
    r.plan.detail = Detail::High;
    // More worlds are built beside the first one if there is memory for it, and fail the same way.
    r.plan.worlds = GENERATE(as<std::vector<std::string>>{}, std::vector<std::string>{"Tamriel"},
                             std::vector<std::string>{"Tamriel", "DLC2SolstheimWorld", "DLC01FalmerValley"});
    r.tools = temp.path / "no tools";
    r.folder = r.previous = temp.path / "cache/Profile-1";
    r.log = temp.path / "build.log";
    const auto result = Bake(r, [](const BakeProgress&) {}, {});
    CHECK(result.code == Failed);
    CHECK(result.temporary);
    CHECK(result.message.contains("snan_cook_world.exe"));
    CHECK(fs::is_empty(r.folder));
}

TEST_CASE("Tool output becomes steps that only move forward", "[synthetic][autocook]") {
    CookSteps steps;
    CHECK_FALSE(steps.Line("Missing models: 7, placements: 13"));
    CHECK(steps.Line("Building: Preparing distant models"));
    CHECK(steps.Step() == "Preparing models");
    const auto start = steps.Done();
    CHECK(steps.Line("Progress: 0.5000"));
    const auto half = steps.Done();
    CHECK(half > start);
    CHECK(steps.Line("Progress: 0.2500"));
    CHECK(steps.Done() == half);
    CHECK(steps.Line("Progress: nonsense"));
    CHECK(steps.Done() == half);
    CHECK(steps.Line("Building: Preparing surface textures"));
    CHECK(steps.Done() > half);
}

TEST_CASE("Arguments survive the command line", "[synthetic][autocook]") {
    CHECK(Quote(L"plain") == L"plain");
    CHECK(Quote(L"") == L"\"\"");
    CHECK(Quote(L"C:\\a b\\") == L"\"C:\\a b\\\\\"");
    CHECK(Quote(L"say \"hi\"") == L"\"say \\\"hi\\\"\"");

    BakeRequest r;
    r.game = {"C:/Skyrim/Data", "C:/lists", {}};
    r.plan.detail = Detail::Balanced;
    r.plan.seasons = {"win"};
    const auto has = [](const std::vector<std::wstring>& a, const wchar_t* text) { return std::ranges::contains(a, text); };
    const auto usual = CookArguments(r, "Tamriel", {}, "out");
    CHECK(has(usual, L"--game-data"));
    CHECK(has(usual, L"--plugin-lists"));
    CHECK(has(usual, L"--lenient"));
    CHECK(has(usual, L"256"));
    CHECK(has(usual, L"--grass-season"));
    CHECK(has(usual, L"--with-grass-lod"));
    CHECK_FALSE(has(usual, L"--reuse-cache"));
    CHECK(has(usual, L"--with-season"));
    const auto again = CookArguments(r, "Tamriel", "old", "out");
    CHECK(has(again, L"--reuse-cache"));
    CHECK(has(again, L"--link-reuse"));
    CHECK(has(again, L"--with-grass-lod"));
    // Rocks and banks need the ground texture their plugin asks for, whatever is built.
    r.plan.detail = Detail::High;
    const auto high = CookArguments(r, "DLC2SolstheimWorld", {}, "out");
    for (const auto* arguments : {&usual, &again, &high}) CHECK(has(*arguments, L"--landscape-textures"));
    CHECK_FALSE(has(high, L"--with-season")); // Seasons only change Tamriel.
    CHECK_FALSE(has(high, L"--with-grass-lod"));
}
