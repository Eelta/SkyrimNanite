#include "PCH.h"
#include "Startup.h"
#include <Psapi.h>
#include <array>
#include <chrono>
#include <format>

namespace snan::skse {
namespace {
namespace fs = std::filesystem;

// SkyrimNaniteBuilder.exe, or nothing if it could not run at all.
std::optional<DWORD> RunBuilder(const fs::path& gameFolder, const fs::path& ini, const std::string& reason) {
    const auto virtualExe = gameFolder / L"Data/SKSE/Plugins/SkyrimNanite/Tools/SkyrimNaniteBuilder.exe";
    // From its real folder it finds the other tools next to it, whatever the mod manager does.
    auto exe = autocook::PhysicalPath(virtualExe);
    if (exe.empty()) exe = virtualExe;
    std::error_code ec;
    if (!fs::is_regular_file(exe, ec)) {
        spdlog::error("[Cache] Missing {}. Install the whole mod again.", autocook::Utf8(virtualExe));
        return {};
    }
    const auto quote = [](const std::wstring& s) { return L" \"" + s + L"\""; };
    auto text = reason;
    std::erase(text, '"');
    std::wstring command = L"\"" + exe.wstring() + L"\" --game" + quote(gameFolder.wstring()) + L" --ini" + quote(ini.wstring()) +
                           L" --reason" + quote(autocook::FromUtf8(text).wstring()) + L" --parent " +
                           std::to_wstring(::GetCurrentProcessId());
    STARTUPINFOW start{sizeof(start)};
    PROCESS_INFORMATION info{};
    if (!::CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr,
                          exe.parent_path().c_str(), &start, &info)) {
        spdlog::error("[Cache] Cannot start {}: error {}", autocook::Utf8(exe), ::GetLastError());
        return {};
    }
    // Closing the game must not leave a build behind that nobody waits for.
    const auto job = ::CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (job && ::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
        ::AssignProcessToJobObject(job, info.hProcess);
    ::AllowSetForegroundWindow(info.dwProcessId);
    ::ResumeThread(info.hThread);
    ::WaitForSingleObject(info.hProcess, INFINITE);
    DWORD code = autocook::Failed;
    ::GetExitCodeProcess(info.hProcess, &code);
    ::CloseHandle(info.hThread);
    ::CloseHandle(info.hProcess);
    if (job) ::CloseHandle(job);
    return code;
}

bool HasKitCache(const fs::path& data) {
    std::error_code ec;
    for (const auto& world : fs::directory_iterator(data / L"SKSE/Plugins/SkyrimNanite/Cache", ec))
        if (fs::is_regular_file(world.path() / L"world.ssrc", ec)) return true;
    return false;
}

void Prepare(const fs::path& gameFolder, Startup& s) {
    const auto start = std::chrono::steady_clock::now();
    const auto ms = [&] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(); };
    const auto game = autocook::FindGame(gameFolder);
    const auto mo2 = autocook::FindModOrganizer(game);
    const auto id = autocook::ProfileId(game, mo2);
    s.own = autocook::OwnSettings(id);
    const auto config = Config::Load(s.ini, s.own, s.environment);
    if (HasKitCache(game.data)) {
        s.status = "Uses the build in the Data folder, which another mod installed";
        spdlog::info("[Cache] {}", s.status);
        return;
    }
    if (game.pluginLists.empty()) {
        s.status = "Skyrim has no plugin list yet. The distance is built at the next start.";
        spdlog::warn("[Cache] {}", s.status);
        return;
    }
    const auto settings = autocook::Settings::Load(s.ini, s.own);
    const auto plan = autocook::MakePlan(game, settings);
    if (plan.worlds.empty()) {
        s.status = "None of the selected DLC worlds are installed";
        spdlog::info("[Cache] {}", s.status);
        return;
    }
    const auto location = [&](const autocook::Settings& now) {
        return autocook::ChooseLocation(now, gameFolder, id) / autocook::FromUtf8(id);
    };
    s.automatic = true;
    s.profile = location(settings);
    const auto verdict = autocook::Inspect(game, plan, s.profile);
    spdlog::info("[Cache] {} mod list {} in {}: {} (checked in {:.0f} ms)", mo2 ? "Mod Organizer" : "Data folder", id,
                 autocook::Utf8(s.profile), verdict.Current() ? "up to date" : verdict.reason, ms());
    const auto use = [&] {
        s.build = autocook::LoadRecord(s.profile);
        if (!s.build) return;
        s.cache = s.profile / autocook::FromUtf8(s.build->build);
        s.environment.balanced = s.build->detail == autocook::Detail::Balanced;
        s.status = std::format("Built {}, {:.1f} GB", s.build->finished, double(s.build->bytes) / 1e9);
    };
    if (verdict.Current()) return use();
    if (!verdict.failed.empty()) {
        s.status = "The last build failed: " + verdict.failed;
        spdlog::error("[Cache] {}. Not tried again until your mods change. The game's own distance stays.", s.status);
        return;
    }
    if (!settings.automatic || !config || !config->enabled || config->benchmarkReferenceOnly) {
        s.status = verdict.reason + ". Building is turned off.";
        spdlog::info("[Cache] {}", s.status);
        return;
    }
    if (auto logger = spdlog::default_logger()) logger->flush();
    const auto code = RunBuilder(gameFolder, s.ini, verdict.reason);
    spdlog::info("[Cache] The builder returned {} after {:.0f} s", code ? std::to_string(*code) : "nothing", ms() / 1000);
    if (code == DWORD(autocook::Built)) {
        // The player may have picked another folder.
        s.profile = location(autocook::Settings::Load(s.ini, s.own));
        use();
        if (s.build && s.build->failedMeshes)
            spdlog::info("[Cache] {} models with {} placements are missing from the installed mods and were left out",
                         s.build->failedMeshes, s.build->failedPlacements);
        return;
    }
    s.status = code == DWORD(autocook::Skipped) ? "Skipped for this launch. The distance is built at the next start."
                                                : "The distance could not be built. See " + autocook::Utf8(autocook::UserFolder() / L"Logs/build.log");
    spdlog::warn("[Cache] {}", s.status);
}
} // namespace

bool EnbLoaded() {
    std::array<HMODULE, 2048> modules{};
    DWORD bytes{};
    if (!::K32EnumProcessModules(::GetCurrentProcess(), modules.data(), sizeof(modules), &bytes)) return false;
    const auto count = std::min(modules.size(), bytes / sizeof(HMODULE));
    for (std::size_t i = 0; i < count; ++i)
        if (::GetProcAddress(modules[i], "ENBGetSDKVersion")) return true;
    return false;
}

Startup PrepareDistance(const fs::path& gameFolder, const fs::path& ini) {
    Startup s;
    s.ini = ini;
    s.environment.enb = EnbLoaded();
    try {
        Prepare(gameFolder, s);
    } catch (const std::exception& e) {
        s.status = std::string("The distance could not be checked: ") + e.what();
        spdlog::error("[Cache] {}", s.status);
        s.cache.clear();
    }
    return s;
}
} // namespace snan::skse
