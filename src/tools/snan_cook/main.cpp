#include "core/NifLoader.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cwctype>
#include <iostream>
#include <mutex>
#include <random>
#include <thread>

namespace fs = std::filesystem;
using namespace snan;
namespace
{
struct Job
{
    fs::path input, output;
};
struct Stats
{
    size_t files{}, failed{}, triangles{}, clusters{}, groups{}, levels{};
    uintmax_t inputBytes{}, outputBytes{};
};
std::wstring extension(fs::path path)
{
    auto ext = path.extension().wstring();
    for (auto &c : ext)
        c = static_cast<wchar_t>(std::towlower(c));
    return ext;
}
size_t positive(const fs::path &arg)
{
    auto str = arg.string();
    size_t value{};
    auto [end, err] = std::from_chars(str.data(), str.data() + str.size(), value);
    if (err != std::errc{} || end != str.data() + str.size() || !value)
        throw std::invalid_argument("Expected a positive integer, got " + str);
    return value;
}
Stats cook(const Job &job)
{
    std::vector<RawSubmeshInput> meshes;
    SnanAsset asset;
    uint64_t hash;
    std::string error;
    if (!LoadNif(job.input, {}, meshes, hash, &error) || !BuildSnanAsset(meshes, {}, asset, &error))
        throw std::runtime_error(error);
    asset.sourceHash = hash;
    Stats result;
    for (const auto &m : meshes)
        result.triangles += m.indices.size() / 3;
    result.clusters = asset.clusters.size();
    result.groups = asset.groups.size();
    for (const auto &s : asset.submeshes)
        result.levels += s.levelCount;
    result.inputBytes = fs::file_size(job.input);
    // Publish a complete file even if an earlier cook exists at this destination.
    auto temp = job.output;
    temp += L"." + std::to_wstring(std::random_device{}()) + L".tmp";
    try
    {
        if (!SaveSnanFile(temp, asset, &error))
            throw std::runtime_error(error);
        result.outputBytes = fs::file_size(temp);
        fs::rename(temp, job.output);
    }
    catch (...)
    {
        std::error_code ignored;
        fs::remove(temp, ignored);
        throw;
    }
    return result;
}
int run(const std::vector<fs::path> &args)
{
    std::vector<Job> jobs;
    size_t threads = std::max(1u, std::thread::hardware_concurrency());
    if (args.size() == 2 && args[0] != L"--dir")
    {
        if (extension(args[1]) != L".snan")
            throw std::invalid_argument("Output must have .snan extension");
        jobs.push_back({args[0], args[1]});
    }
    else if (args.size() >= 4 && args[0] == L"--dir" && args[2] == L"--out")
    {
        size_t limit = SIZE_MAX;
        for (size_t i = 4; i < args.size(); i += 2)
        {
            if (i + 1 == args.size())
                throw std::invalid_argument("Missing option value");
            if (args[i] == L"--limit")
                limit = positive(args[i + 1]);
            else if (args[i] == L"--threads")
                threads = positive(args[i + 1]);
            else
                throw std::invalid_argument("Unknown option " + args[i].string());
        }
        for (const auto &entry :
             fs::recursive_directory_iterator(args[1], fs::directory_options::skip_permission_denied))
        {
            if (!entry.is_regular_file() || extension(entry.path()) != L".nif")
                continue;
            auto output = args[3] / entry.path().lexically_relative(args[1]);
            jobs.push_back({entry.path(), output.replace_extension(".snan")});
            if (jobs.size() == limit)
                break;
        }
    }
    else
    {
        std::cerr << "snan_cook <input.nif> <output.snan>\nsnan_cook --dir <input_dir> --out <output_dir> "
                     "[--limit N] [--threads T]\n";
        return 2;
    }
    if (jobs.empty())
        throw std::runtime_error("No NIF files found");
    std::atomic<size_t> next{};
    Stats total;
    std::mutex mutex;
    const auto start = std::chrono::steady_clock::now();
    {
        std::vector<std::jthread> workers;
        for (size_t w = 0; w < std::min(threads, jobs.size()); ++w)
        {
            workers.emplace_back([&] {
                for (;;)
                {
                    size_t i = next.fetch_add(1);
                    if (i >= jobs.size())
                        break;
                    try
                    {
                        auto s = cook(jobs[i]);
                        std::lock_guard lock(mutex);
                        ++total.files;
                        total.inputBytes += s.inputBytes;
                        total.outputBytes += s.outputBytes;
                        total.triangles += s.triangles;
                        total.clusters += s.clusters;
                        total.groups += s.groups;
                        total.levels += s.levels;
                    }
                    catch (const std::exception &e)
                    {
                        std::lock_guard lock(mutex);
                        ++total.failed;
                        std::cerr << jobs[i].input << " failed: " << e.what() << '\n';
                    }
                }
            });
        }
    }
    auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::cout << "Succeeded " << total.files << ", failed " << total.failed << ", input triangles "
              << total.triangles << ", clusters " << total.clusters << ", groups " << total.groups
              << ", submesh levels " << total.levels << ", compile ms " << elapsed << ", NIF bytes "
              << total.inputBytes << ", SNAN bytes " << total.outputBytes << ", SNAN/NIF "
              << (total.inputBytes ? double(total.outputBytes) / double(total.inputBytes) : 0) << '\n';
    return total.failed ? 1 : 0;
}
} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t **argv)
#else
int main(int argc, char **argv)
#endif
{
    try
    {
        return run({argv + 1, argv + argc});
    }
    catch (const std::exception &e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
