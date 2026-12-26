#include "Bake.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <sstream>

namespace snan::autocook {
namespace {
struct Close { void operator()(HANDLE h) const { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); } };
using Handle = std::unique_ptr<void, Close>;
[[noreturn]] void fail(const char* what) { throw std::system_error(int(GetLastError()), std::system_category(), what); }

struct Stopped {};
struct MissingTool : std::runtime_error { using runtime_error::runtime_error; };

bool present(const fs::path& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }
// A virus scanner may still hold a new file for a moment.
template <class F> void retry(F work) {
    for (int attempt = 0;; ++attempt) {
        std::error_code ec;
        work(ec);
        if (!ec) return;
        if (attempt == 20) throw std::system_error(ec);
        Sleep(250);
    }
}
void removeAll(const fs::path& path) {
    std::error_code ec;
    for (int attempt = 0; attempt < 8 && present(path); ++attempt) {
        fs::remove_all(path, ec);
        if (present(path)) Sleep(250);
    }
}
// Also if they are the same folder.
bool within(const fs::path& folder, const fs::path& other) {
    std::error_code ec;
    const auto a = fs::weakly_canonical(folder, ec);
    const auto b = ec ? fs::path{} : fs::weakly_canonical(other, ec);
    if (ec) return true;
    for (auto part = a;; part = part.parent_path()) {
        if (part == b || fs::equivalent(part, b, ec)) return true;
        if (part == part.parent_path()) return false;
    }
}
std::uint64_t folderBytes(const fs::path& folder) {
    std::uint64_t bytes = 0;
    for (const auto& e : fs::recursive_directory_iterator(folder))
        if (e.is_regular_file()) bytes += e.file_size();
    return bytes;
}
std::string worldFolder(const fs::path& cooked) {
    std::ifstream in(cooked / L"world.swld", std::ios::binary);
    std::uint32_t id{};
    if (!in.seekg(16).read(reinterpret_cast<char*>(&id), sizeof(id)) || !id) throw std::runtime_error("The cooker left no world behind");
    return std::format("{:08X}", id);
}
std::uint32_t numberAfter(std::string_view line, std::string_view label) {
    std::uint32_t n{};
    if (const auto at = line.find(label); at != line.npos)
        std::from_chars(line.data() + at + label.size(), line.data() + line.size(), n);
    return n;
}
// Another world beside the first one takes 2 or 3 GB more.
bool roomy() {
    MEMORYSTATUSEX memory{sizeof(memory)};
    return GlobalMemoryStatusEx(&memory) && memory.ullAvailPhys > (12ull << 30);
}
std::string buildName() {
    const auto now = std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now());
    auto name = std::format("build-{:%Y%m%d-%H%M%S}", now);
    std::ranges::replace(name, '.', '-');
    std::ranges::replace(name, ',', '-');
    return name;
}

class Worker {
    const BakeRequest& request_;
    const std::function<void(const BakeProgress&)>& report_;
    std::stop_token stop_;
    std::unique_ptr<std::ostream> log_;
    std::string lastError_;
    double base_{}, share_{}, shown_{};
    std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();

public:
    std::uint32_t missingMeshes{}, missingPlacements{};

    Worker(const BakeRequest& request, const std::function<void(const BakeProgress&)>& report, std::stop_token stop,
           std::unique_ptr<std::ostream> log)
        : request_(request), report_(report), stop_(stop), log_(std::move(log)) {}
    void Log(std::string_view line) { *log_ << line << "\r\n" << std::flush; }
    void Range(double base, double share) { base_ = base, share_ = share; }
    void Report(const std::string& step, double done) {
        shown_ = std::max(shown_, base_ + share_ * std::clamp(done, 0., 1.));
        report_({step, shown_});
    }
    const std::string& LastError() const { return lastError_; }
    void CheckStop() const { if (stop_.stop_requested()) throw Stopped{}; }

    // `season` hears about each season that the cooker starts after the usual world, and returns its label.
    DWORD Run(const wchar_t* tool, const std::vector<std::wstring>& arguments, std::string label, bool cook,
              const std::function<std::string(const std::string&)>& season = {}) {
        CheckStop();
        const auto exe = request_.tools / tool;
        if (!present(exe)) throw MissingTool("Missing tool: " + Utf8(exe) + ". Install the whole mod again");
        std::wstring command = Quote(exe.native());
        for (const auto& a : arguments) command += L' ' + Quote(a);
        Log("> " + Utf8(command));
        lastError_.clear();

        // A tool started at the same time must not get this pipe too, or it would keep the pipe open.
        static std::mutex starting;
        std::unique_lock alone(starting);
        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        HANDLE rawRead{}, rawWrite{};
        if (!CreatePipe(&rawRead, &rawWrite, &inherit, 1 << 16)) fail("CreatePipe");
        Handle read(rawRead), write(rawWrite);
        SetHandleInformation(rawRead, HANDLE_FLAG_INHERIT, 0);
        Handle null(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr));
        Handle job(CreateJobObjectW(nullptr, nullptr));
        if (!job) fail("CreateJobObject");
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits));

        STARTUPINFOW start{sizeof(start)};
        start.dwFlags = STARTF_USESTDHANDLES;
        start.hStdInput = null.get();
        start.hStdOutput = start.hStdError = rawWrite;
        PROCESS_INFORMATION info{};
        // The tools' own folder keeps a renderer mod's d3d11.dll in the game folder out of them.
        if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                            request_.tools.c_str(), &start, &info))
            fail(("Cannot start " + Utf8(exe)).c_str());
        Handle process(info.hProcess), thread(info.hThread);
        if (!AssignProcessToJobObject(job.get(), info.hProcess)) {
            TerminateProcess(info.hProcess, 1);
            fail("AssignProcessToJobObject");
        }
        ResumeThread(info.hThread);
        write.reset();
        null.reset();
        alone.unlock();
        const std::stop_callback cancel(stop_, [&] { TerminateJobObject(job.get(), 1); });

        CookSteps steps;
        std::string text;
        bool usual = true;
        std::array<char, 16384> block;
        for (DWORD n{}; ReadFile(rawRead, block.data(), DWORD(block.size()), &n, nullptr) && n;) {
            text.append(block.data(), n);
            size_t from = 0;
            for (size_t end; (end = text.find('\n', from)) != text.npos; from = end + 1) {
                std::string_view line(text.data() + from, end - from);
                if (line.ends_with('\r')) line.remove_suffix(1);
                if (cook && steps.Line(line)) {
                    Report(label.empty() ? steps.Step() : steps.Step() + " (" + label + ")", steps.Done());
                    if (line.starts_with("Building: "))
                        Log(std::format("{} after {:.1f} s", line,
                                        std::chrono::duration<double>(std::chrono::steady_clock::now() - start_).count()));
                    continue;
                }
                if (line.empty()) continue;
                Log(line);
                if (season && line.starts_with("Season: ")) {
                    label = season(std::string(line.substr(8)));
                    steps = {};
                    usual = false;
                    continue;
                }
                lastError_ = line;
                if (usual && line.starts_with("Missing models: ")) { // A season misses the same ones again.
                    missingMeshes += numberAfter(line, "Missing models: ");
                    missingPlacements += numberAfter(line, "placements: ");
                }
            }
            text.erase(0, from);
        }
        WaitForSingleObject(info.hProcess, INFINITE);
        CheckStop();
        DWORD code{};
        GetExitCodeProcess(info.hProcess, &code);
        Log(std::format("< exit code {}", code));
        return code;
    }
};
} // namespace

std::wstring Quote(const std::wstring& s) {
    if (!s.empty() && s.find_first_of(L" \t\"") == s.npos) return s;
    std::wstring out = L"\"";
    size_t slashes = 0;
    for (const auto c : s) {
        if (c == L'\\') { ++slashes; continue; }
        out.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        out += c;
    }
    out.append(slashes * 2, L'\\');
    return out + L'"';
}

bool CookSteps::Line(std::string_view line) {
    // Shares of a first Nolvus build with a new cache. Later builds go through the same steps.
    struct Part { std::string_view name; const char* shown; double from, to; };
    static constexpr Part parts[]{
        {"Reading enabled mods and archives", "Reading your mods", 0., .03},
        {"Finding objects placed by your plugins", "Finding trees, rocks and buildings", .03, .1},
        {"Preparing distant models", "Preparing models", .1, .68},
        {"Preparing grass", "Preparing grass", .68, .71},
        {"Preparing colors and foliage", "Preparing textures", .71, .91},
        {"Preparing surface textures", "Preparing surface detail", .91, .95},
        {"Checking the finished world against your profile", "Checking the result", .95, 1.},
    };
    if (line.starts_with("Building: ")) {
        line.remove_prefix(10);
        for (const auto& part : parts)
            if (part.name == line) from_ = part.from, to_ = part.to, step_ = part.shown;
        if (step_.empty()) step_ = line;
        return true;
    }
    if (!line.starts_with("Progress: ")) return false;
    line.remove_prefix(10);
    double done{};
    const auto parsed = std::from_chars(line.data(), line.data() + line.size(), done);
    if (parsed.ec != std::errc{} || !(done >= 0 && done <= 1)) return true;
    for (const auto& part : parts)
        if (part.shown == step_) from_ = std::max(from_, part.from + (part.to - part.from) * done);
    return true;
}

std::vector<std::wstring> CookArguments(const BakeRequest& r, const std::string& world, const fs::path& reuse,
                                        const fs::path& out) {
    std::vector<std::wstring> a;
    const auto add = [&](auto&&... text) { (a.emplace_back(text), ...); };
    const auto text = [](const std::string& s) { return FromUtf8(s).wstring(); };
    add(L"--game-data", r.game.data.wstring(), L"--plugin-lists", r.game.pluginLists.wstring());
    add(L"--lenient", L"--package", L"--progress", L"--track-parents", L"--landscape-textures", L"--terrain-shadows");
    add(L"--atlas-size", std::to_wstring(r.plan.AtlasSize()), L"--max-atlas-slices", L"4096", L"--format", L"bc3");
    add(L"--grass-stride", std::to_wstring(r.plan.GrassStride()));
    if (r.plan.detail != Detail::High) add(L"--with-grass-lod");
    if (r.plan.snow) add(L"--projected-snow");
    if (world == "Tamriel") add(L"--city-buildings");
    else add(L"--world", text(world));
    // Without this, a profile whose grass comes per season has none for the usual world.
    if (!r.plan.seasons.empty()) add(L"--grass-season", L"sum");
    if (world == "Tamriel")
        for (const auto& season : r.plan.seasons) add(L"--with-season", text(season));
    add(L"--dark-ground-noise");
    if (!reuse.empty()) add(L"--reuse-cache", reuse.wstring(), L"--fast-reuse", L"--link-reuse");
    add(L"--out", out.wstring());
    return a;
}

BakeResult Bake(const BakeRequest& request, const std::function<void(const BakeProgress&)>& report, std::stop_token stop) {
    const auto start = std::chrono::steady_clock::now();
    BakeResult result;
    const auto name = buildName();
    const auto work = request.folder / FromUtf8(name + ".tmp");
    try {
        fs::create_directories(request.log.parent_path());
        Worker worker(request, report, stop, std::make_unique<std::ofstream>(request.log, std::ios::binary | std::ios::app));
        fs::create_directories(work);
        // Leftovers of a build that was cut short by a power loss or the task manager.
        for (const auto& e : fs::directory_iterator(request.folder))
            if (e.is_directory() && e.path().extension() == L".tmp" && e.path() != work) removeAll(e.path());

        fs::path old;
        if (const auto record = LoadRecord(request.previous); record && record->detail == request.plan.detail)
            old = request.previous / FromUtf8(record->build);
        const auto reuseFor = [&](const std::string& world) -> fs::path {
            if (old.empty()) return {};
            for (const auto& folder : WorldFolders(old))
                if (ReadText(folder / L"world.txt") == world && present(folder / L"geometry.sidx")) return folder;
            return {};
        };

        // A season is mostly done by the time that the usual world is.
        constexpr double kSeason = .03;
        // Cooks one world and gives it its final name, within a part of the progress bar. Returns what went wrong.
        const auto cook = [&](Worker& worker, size_t index, double first, double share) -> std::string {
            const auto& world = request.plan.worlds[index];
            const bool tamriel = world == "Tamriel";
            const double units = 1 + (tamriel ? kSeason * double(request.plan.seasons.size()) : 0);
            double before = 0;
            const auto range = [&](double unit, double part, double from = 0) {
                worker.Range(first + share * (before + unit * from) / units, share * unit * part / units);
            };
            const auto cooked = work / FromUtf8("world-" + std::to_string(index));
            const std::string label = tamriel ? "" : world == "DLC2SolstheimWorld" ? "Solstheim" :
                                      world == "DLC01FalmerValley" ? "Forgotten Vale" : world;
            range(1, .97);
            // 1 only says that some models are missing.
            const auto code = worker.Run(L"snan_cook_world.exe", CookArguments(request, world, reuseFor(world), cooked), label, true,
                                         [&](const std::string& season) {
                before += before == 0 ? 1 : kSeason;
                range(kSeason, 1);
                return season == "win" ? "winter" : season == "aut" ? "autumn" : season;
            });
            before = 0;
            if (code > 1 || !present(cooked / L"world.ssrc")) {
                auto problem = worker.LastError().empty() ? std::format("The cooker stopped with code 0x{:X}", code) : worker.LastError();
                removeAll(cooked);
                if (tamriel) throw std::runtime_error(problem);
                worker.Log("Left out " + world + ". " + problem);
                return problem;
            }
            // Second names of files that the builder kit still knows.
            for (const auto* alias : {L"tamriel.sman", L"tamriel_diffuse.satl", L"tamriel_normal.satl"}) removeAll(cooked / alias);
            const auto addGrass = [&](const fs::path& folder) {
                // Fall back to the separate process if the optional in-process bake failed.
                if (request.plan.detail == Detail::High || !present(folder / L"grass.sgrs") || present(folder / L"grass.slod")) return;
                worker.Report("Preparing distant grass", 0);
                if (worker.Run(L"snan_grass_lod.exe", {folder.wstring()}, {}, false)) removeAll(folder / L"grass.slod");
            };
            range(units, .03, .97);
            addGrass(cooked);
            if (tamriel)
                for (const auto& season : request.plan.seasons)
                    if (present(cooked / FromUtf8(season) / L"world.ssrc")) addGrass(cooked / FromUtf8(season));
            {
                std::ofstream label2(cooked / L"world.txt", std::ios::binary);
                label2 << world;
            }
            const auto target = work / FromUtf8(worldFolder(cooked));
            retry([&](std::error_code& ec) { fs::rename(cooked, target, ec); });
            return {};
        };

        const auto count = request.plan.worlds.size();
        std::vector<std::string> problems(count);
        if (count > 1 && roomy()) {
            // The smaller worlds take less time together than the first one, so they go beside it.
            std::mutex mutex;
            BakeProgress latest;
            const std::function<void(const BakeProgress&)> keep = [&](const BakeProgress& p) {
                const std::lock_guard lock(mutex);
                latest = p;
            };
            auto text = std::make_unique<std::ostringstream>();
            const auto& log = *text; // Goes into the other log afterwards.
            std::stop_source quit;
            Worker other(request, keep, quit.get_token(), std::move(text));
            auto rest = std::async(std::launch::async, [&] {
                for (size_t i = 1; i < count; ++i)
                    problems[i] = cook(other, i, double(i - 1) / double(count - 1), 1 / double(count - 1));
            });
            const std::stop_callback cancel(stop, [&] { quit.request_stop(); });
            std::exception_ptr failure;
            try {
                constexpr double first = .9;
                problems[0] = cook(worker, 0, 0, first);
                while (rest.wait_for(std::chrono::milliseconds(200)) != std::future_status::ready) {
                    worker.Range(first, 1 - first);
                    const std::lock_guard lock(mutex);
                    if (!latest.step.empty()) worker.Report(latest.step, latest.done);
                }
            } catch (...) {
                failure = std::current_exception();
                quit.request_stop();
            }
            try {
                rest.get();
            } catch (...) {
                if (!failure) failure = std::current_exception();
            }
            std::istringstream lines(log.str());
            for (std::string line; std::getline(lines, line);) worker.Log(line.ends_with('\r') ? line.substr(0, line.size() - 1) : line);
            worker.missingMeshes += other.missingMeshes;
            worker.missingPlacements += other.missingPlacements;
            if (failure) std::rethrow_exception(failure);
        } else
            for (size_t i = 0; i < count; ++i) problems[i] = cook(worker, i, double(i) / double(count), 1 / double(count));
        const auto missing = std::ranges::count_if(problems, [](const auto& p) { return !p.empty(); });
        if (size_t(missing) == count) throw std::runtime_error(count ? problems.back() : "Nothing to build");

        worker.Range(0, 1);
        worker.Report("Finishing", 1);
        auto& record = result.record;
        record.build = name;
        record.key = request.key;
        record.detail = request.plan.detail;
        record.rebuiltFor = request.rebuiltFor;
        record.failedMeshes = worker.missingMeshes;
        record.failedPlacements = worker.missingPlacements;
        record.bytes = folderBytes(work);
        record.seconds = std::uint32_t(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() + .5);
        SYSTEMTIME now{};
        GetLocalTime(&now);
        record.finished = std::format("{:04}-{:02}-{:02} {:02}:{:02}", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute);
        worker.CheckStop();
        retry([&](std::error_code& ec) { fs::rename(work, request.folder / FromUtf8(name), ec); });
        SaveRecord(request.folder, record);
        ClearRequests(request.folder);
        // Only now is the older build free to go.
        for (const auto& e : fs::directory_iterator(request.folder))
            if (e.is_directory() && e.path().filename().wstring().starts_with(L"build-") && e.path().filename() != FromUtf8(name))
                removeAll(e.path());
        if (!request.previous.empty() && !within(request.folder, request.previous)) removeAll(request.previous);
        worker.Log(std::format("Finished in {} s, {:.1f} GB. {} models with {} placements are missing from your mods.", record.seconds,
                               double(record.bytes) / 1e9, record.failedMeshes, record.failedPlacements));
        result.code = Built;
    } catch (const Stopped&) {
        removeAll(work);
        result.code = Skipped;
    } catch (const std::exception& e) {
        removeAll(work);
        result.code = Failed;
        result.message = e.what();
        result.temporary = dynamic_cast<const MissingTool*>(&e) != nullptr;
        std::ofstream(request.log, std::ios::binary | std::ios::app) << "Failed: " << e.what() << "\r\n";
    }
    return result;
}
} // namespace snan::autocook
