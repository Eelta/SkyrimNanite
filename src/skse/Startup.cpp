#include "PCH.h"
#include "Startup.h"
#include <Psapi.h>
#include <array>
#include <chrono>
#include <format>

namespace snan::skse {
namespace {
namespace fs = std::filesystem;

void FlushLog() {
    if (auto logger = spdlog::default_logger()) logger->flush();
}

struct Close { void operator()(HANDLE h) const { ::CloseHandle(h); } };
using Handle = std::unique_ptr<void, Close>;

std::uint64_t Ticks(FILETIME t) {
    return (std::uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime;
}
BuilderLog ReadLogStamp(const fs::path& path) {
    WIN32_FILE_ATTRIBUTE_DATA file{};
    if (!::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &file) ||
        (file.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return {};
    return {(std::uint64_t(file.nFileSizeHigh) << 32) | file.nFileSizeLow, Ticks(file.ftLastWriteTime)};
}

BuilderActivity Activity(HANDLE job, HANDLE process, const fs::path& log) {
    // A cooker can be busy for minutes while its parent waits on a pipe. Account
    // for the entire job, including reads of progress lines that don't go to disk.
    JOBOBJECT_BASIC_AND_IO_ACCOUNTING_INFORMATION totals{};
    auto& cpu = totals.BasicInfo;
    auto& io = totals.IoInfo;
    std::uint64_t ticks{};
    if (job && ::QueryInformationJobObject(job, JobObjectBasicAndIoAccountingInformation, &totals, sizeof(totals), nullptr)) {
        ticks = cpu.TotalUserTime.QuadPart + cpu.TotalKernelTime.QuadPart;
    } else {
        FILETIME start{}, end{}, kernel{}, user{};
        if (::GetProcessTimes(process, &start, &end, &kernel, &user)) ticks = Ticks(kernel) + Ticks(user);
        ::GetProcessIoCounters(process, &io);
    }
    return {ticks, io.ReadTransferCount + io.WriteTransferCount, ReadLogStamp(log)};
}

BuilderResult RunBuilder(const fs::path& gameFolder, const fs::path& ini, const std::string& reason, const fs::path& log) {
    const auto virtualExe = gameFolder / L"Data/SKSE/Plugins/SkyrimNanite/Tools/SkyrimNaniteBuilder.exe";
    const bool usvfs = ::GetModuleHandleW(L"usvfs_x64.dll") != nullptr;
    const auto quote = [](const std::wstring& s) { return L" \"" + s + L"\""; };
    auto text = reason;
    std::erase(text, '"');
    const auto args = L" --game" + quote(gameFolder.wstring()) + L" --ini" + quote(ini.wstring()) +
                      L" --reason" + quote(autocook::FromUtf8(text).wstring()) + L" --parent " +
                      std::to_wstring(::GetCurrentProcessId());
    PROCESS_INFORMATION info{};
    const auto create = [&](const fs::path& exe) -> DWORD {
        // CreateProcessW can modify its command line, even on a failed attempt.
        auto command = L"\"" + exe.wstring() + L"\"" + args;
        STARTUPINFOW start{sizeof(start)};
        start.dwFlags = STARTF_USESHOWWINDOW;
        start.wShowWindow = SW_SHOWNORMAL;
        spdlog::info("[Cache] Starting {} (USVFS={})", autocook::Utf8(exe), usvfs);
        FlushLog();
        if (::CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr,
                             exe.parent_path().c_str(), &start, &info)) return ERROR_SUCCESS;
        const auto error = ::GetLastError();
        spdlog::warn("[Cache] CreateProcessW failed for {} (Win32 error {})", autocook::Utf8(exe), error);
        return error;
    };
    if (auto failure = TryBuilderPaths(virtualExe, autocook::PhysicalPath(virtualExe), usvfs, create)) return *failure;
    Handle process(info.hProcess), thread(info.hThread);
    // Closing the game must not leave a build behind that nobody waits for.
    Handle job(::CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job || !::SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)) ||
        !::AssignProcessToJobObject(job.get(), process.get())) {
        spdlog::warn("[Cache] Cannot track the builder job (error {}). Monitoring the builder process.", ::GetLastError());
        job.reset();
    }
    const auto stop = [&] {
        if (!job || !::TerminateJobObject(job.get(), autocook::Failed))
            ::TerminateProcess(process.get(), autocook::Failed);
        ::WaitForSingleObject(process.get(), 5000);
    };
    if (!::AllowSetForegroundWindow(info.dwProcessId))
        spdlog::info("[Cache] Windows declined foreground permission for the builder");
    if (::ResumeThread(thread.get()) == DWORD(-1)) {
        const auto error = ::GetLastError();
        stop();
        return {BuilderResult::Blocked, error};
    }
    spdlog::info("[Cache] Waiting for SkyrimNaniteBuilder.exe (PID {})", info.dwProcessId);
    FlushLog();
    BuilderWatchdog watchdog;
    for (;;) {
        const auto wait = ::WaitForSingleObject(process.get(), 5000);
        if (wait == WAIT_OBJECT_0) {
            DWORD code{};
            if (::GetExitCodeProcess(process.get(), &code)) return {BuilderResult::Exited, code};
            return {BuilderResult::WaitFailed, ::GetLastError()};
        }
        if (wait != WAIT_TIMEOUT) {
            const auto error = ::GetLastError();
            stop();
            return {BuilderResult::WaitFailed, error};
        }
        if (watchdog.Stalled(BuilderWatchdog::Clock::now(), Activity(job.get(), process.get(), log))) {
            if (::WaitForSingleObject(process.get(), 0) == WAIT_OBJECT_0) continue;
            spdlog::error("[Cache] No builder CPU, I/O or log progress for 10 minutes. Stopping PID {}.", info.dwProcessId);
            stop();
            return {BuilderResult::TimedOut};
        }
    }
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
    if (std::error_code ec; std::filesystem::is_regular_file(CustomIni(s.ini), ec))
        spdlog::info("[Config] {} wins over {}", autocook::Utf8(CustomIni(s.ini).filename()), autocook::Utf8(s.ini.filename()));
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
    if (plan.worlds.empty() && !plan.discover) {
        s.status = plan.excludeWorlds.empty()
            ? "None of the selected DLC worlds are installed"
            : "All selected worlds are excluded";
        spdlog::info("[Cache] {}", s.status);
        return;
    }
    const auto location = [&](const autocook::Settings& now) {
        return autocook::ChooseLocation(now, gameFolder, id) / autocook::FromUtf8(id);
    };
    s.automatic = true;
    s.profile = location(settings);
    spdlog::info("[Cache] Checking the installed build");
    FlushLog();
    const auto verdict = autocook::Inspect(game, plan, s.profile);
    spdlog::info("[Cache] {} mod list: {} (checked in {:.0f} ms)", mo2 ? "Mod Organizer" : "Data folder",
                 verdict.Current() ? "up to date" : verdict.reason, ms());
    FlushLog();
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
        spdlog::error("[Cache] {}. Retrying after a builder or mod change, or a manual rebuild.", s.status);
        return;
    }
    if (!settings.automatic || !config || !config->enabled || config->benchmarkReferenceOnly) {
        s.status = verdict.reason + ". Building is turned off.";
        spdlog::info("[Cache] {}", s.status);
        return;
    }
    const auto log = autocook::UserFolder() / L"Logs/build.log";
    const auto before = ReadLogStamp(log);
    const auto result = RunBuilder(gameFolder, s.ini, verdict.reason, log);
    if (result.state == BuilderResult::Exited)
        spdlog::info("[Cache] The builder returned {} after {:.0f} s", result.code, ms() / 1000);
    FlushLog();
    if (result.state == BuilderResult::Exited && result.code == autocook::Built) {
        // The player may have picked another folder.
        s.profile = location(autocook::Settings::Load(s.ini, s.own));
        use();
        if (s.build && s.build->failedMeshes)
            spdlog::info("[Cache] {} models with {} placements are missing from the installed mods and were left out",
                         s.build->failedMeshes, s.build->failedPlacements);
        return;
    }
    s.status = result.Status(ReadLogStamp(log).FreshSince(before) ? log : fs::path{});
    spdlog::warn("[Cache] {}", s.status);
    FlushLog();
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
