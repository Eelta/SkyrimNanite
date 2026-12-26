#include "CgidGrassLoader.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <DirectXPackedVector.h>
#include <algorithm>
#include <atomic>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <thread>

namespace snan::world
{
namespace
{
std::string lower(std::string s)
{
    for (char &c : s)
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return s;
}

class Reader
{
    std::span<const char> bytes;
public:
    explicit Reader(std::span<const char> data) : bytes(data) {}
    size_t left() const { return bytes.size(); }
    auto take(size_t n)
    {
        if (n > left()) throw CgidFormatError("Truncated CGID record");
        auto chunk = bytes.first(n);
        bytes = bytes.subspan(n);
        return chunk;
    }
    template<class T> T read()
    {
        static_assert(std::endian::native == std::endian::little);
        T t;
        std::memcpy(&t, take(sizeof(T)).data(), sizeof(T));
        return t;
    }
};

float regionOrigin(int32_t cell)
{
    // Signed truncation: cells -11..11 share origin zero.
    return float(cell / 12) * 49152.f;
}

// A CGID instance is sixteen half floats. Validate four exponents at a time.
// After masking, adding one to each exponent reaches its sign bit only for
// infinity and NaN. The sum fits in each 16-bit lane.
bool finiteInstance(const std::array<uint16_t, 16> &packed)
{
    for (const auto word : std::bit_cast<std::array<uint64_t, 4>>(packed))
        if (((word & 0x7c007c007c007c00ull) + 0x0400040004000400ull) & 0x8000800080008000ull)
            return false;
    return true;
}

struct Sampling
{
    size_t raw{};
    uint32_t stride{}, skip{};
    std::vector<CgidGrassSample> kept;
};

CgidGrassShape readShape(Reader &r, float originX, float originY, Sampling *samples)
{
    // Bake profiles expand hundreds of millions of fields. Each bit pattern
    // always decodes to the same value, including signed zero and subnormals.
    static const auto halves = [] {
        std::array<float, 65536> table;
        for (unsigned i = 0; i < table.size(); ++i)
            table[i] = DirectX::PackedVector::XMConvertHalfToFloat(uint16_t(i));
        return table;
    }();
    CgidGrassShape s;
    auto name = r.take(r.read<uint32_t>());
    if (name.size() < 2 || name.back() != 0 || std::memchr(name.data(), 0, name.size() - 1))
        throw CgidFormatError("Invalid CGID mesh path");
    s.meshPath.assign(name.data(), name.size() - 1);
    s.distance = r.read<float>();
    if (!std::isfinite(s.distance)) throw CgidFormatError("Invalid grass distance");
    s.formId = r.read<uint32_t>();
    s.flags = r.read<decltype(s.flags)>();
    uint32_t batches = r.read<uint32_t>();
    if (batches > r.left() / 36) throw CgidFormatError("Invalid grass batch count");
    for (uint32_t i = 0; i < batches; ++i)
    {
        CgidGrassBatch batch;
        auto &b = samples ? batch : s.batches.emplace_back();
        b.center = r.read<decltype(b.center)>();
        b.halfExtent = r.read<decltype(b.halfExtent)>();
        for (unsigned axis = 0; axis < 3; ++axis)
            if (!std::isfinite(b.center[axis]) || !std::isfinite(b.halfExtent[axis]) || b.halfExtent[axis] < 0)
                throw CgidFormatError("Invalid grass batch bounds");
        b.unknown = r.read<uint32_t>();
        b.firstInstance = samples ? samples->raw : s.instances.size();
        b.instanceCount = r.read<uint32_t>();
        if (r.read<uint32_t>() != 16 || b.instanceCount > r.left() / 32)
            throw CgidFormatError("Invalid grass instance count or layout");
        if (samples) samples->raw += b.instanceCount;
        else s.instances.resize(b.firstInstance + b.instanceCount);
        for (size_t j = 0; j < b.instanceCount; ++j)
        {
            auto packed = r.read<std::array<uint16_t, 16>>();
            if (!finiteInstance(packed))
                throw CgidFormatError("Non-finite grass instance");
            if (samples)
            {
                // The stride runs continuously across batches and shapes in a cell.
                if (samples->skip) --samples->skip;
                else
                {
                    samples->skip = samples->stride - 1;
                    samples->kept.push_back({{originX + halves[packed[0]], originY + halves[packed[1]], halves[packed[2]]},
                                             halves[packed[3]], halves[packed[4]], halves[packed[5]], halves[packed[13]]});
                }
                continue;
            }
            auto &inst = s.instances[b.firstInstance + j];
            std::array<float, 16> f;
            for (size_t k = 0; k < f.size(); ++k)
                f[k] = halves[packed[k]];
            inst.pos = {originX + f[0], originY + f[1], f[2]};
            inst.brightness = f[3];
            inst.rotation = {f[4], f[5], f[6], f[8], f[9], f[10], f[12], f[7], f[11]};
            inst.scaleVariation = f[13];
            inst.extra = {f[14], f[15]};
        }
    }
    return s;
}
} // namespace

bool ParseCgidFilename(const std::filesystem::path &path, std::string &worldspace, int32_t &x, int32_t &y)
{
    auto filename = path.filename();
    if (lower(filename.extension().string()) != ".cgid") return false;
    auto stem = filename.stem();
    auto season = lower(stem.extension().string());
    if (season == ".win" || season == ".spr" || season == ".sum" || season == ".aut" || season == ".fal")
        stem = stem.stem();
    std::string original = stem.string(), name = lower(original);
    auto yy = name.rfind('y'), xx = name.rfind('x', yy);
    if (yy == name.npos || xx == name.npos || xx == 0 || xx >= yy) return false;
    auto parse = [&](size_t start, size_t end, int32_t &value) {
        auto [ptr, ec] = std::from_chars(name.data() + start, name.data() + end, value);
        return ec == std::errc{} && ptr == name.data() + end;
    };
    int32_t cx, cy;
    if (!parse(xx + 1, yy, cx) || !parse(yy + 1, name.size(), cy)) return false;
    worldspace = original.substr(0, xx);
    x = cx;
    y = cy;
    return true;
}

namespace
{
CgidCellGrass parse(const std::filesystem::path &path, uint32_t stride, const CgidShapeVisitor *visitor)
{
    CgidCellGrass cell;
    cell.filename = path.filename();
    if (!ParseCgidFilename(path, cell.worldspaceName, cell.cellX, cell.cellY))
        throw CgidFormatError("Invalid CGID filename");
    // Read and size the same handle. No zero fill or stream seeks per cell.
    const auto file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot open grass file");
    std::unique_ptr<void, decltype(&CloseHandle)> handle(file, CloseHandle);
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(file, &length)) throw std::runtime_error("Grass file size unavailable");
    if (length.QuadPart < 4) throw CgidFormatError("Truncated CGID record");
    const auto size = size_t(length.QuadPart);
    auto bytes = std::make_unique_for_overwrite<char[]>(size);
    for (size_t at = 0; at < size;)
    {
        DWORD count{};
        const auto request = DWORD(std::min<size_t>(size - at, 4u << 20));
        if (!ReadFile(file, bytes.get() + at, request, &count, nullptr) || !count)
            throw std::runtime_error("Grass file read failed");
        at += count;
    }
    Reader r({bytes.get(), size});
    auto shapes = r.read<uint32_t>();
    if (shapes > r.left() / 21) throw CgidFormatError("Invalid grass shape count");
    Sampling samples;
    samples.stride = stride;
    if (visitor) samples.kept.reserve(std::min<size_t>(8192, size / 32 / stride + 1));
    for (uint32_t i = 0; i < shapes; ++i)
    {
        samples.raw = 0;
        samples.kept.clear();
        auto s = readShape(r, regionOrigin(cell.cellX), regionOrigin(cell.cellY), visitor ? &samples : nullptr);
        if (visitor) (*visitor)(s.meshPath, samples.raw, samples.kept);
        else
        {
            cell.totalInstances += s.instances.size();
            cell.shapes.push_back(std::move(s));
        }
    }
    if (r.left()) throw CgidFormatError("Trailing CGID data");
    return cell;
}
} // namespace

void VisitCgidSamples(const std::filesystem::path &path, uint32_t stride, int32_t &x, int32_t &y,
                      const CgidShapeVisitor &visitor)
try
{
    if (!stride) throw std::invalid_argument("Grass stride must be positive");
    const auto cell = parse(path, stride, &visitor);
    x = cell.cellX;
    y = cell.cellY;
}
catch (const CgidFormatError &e)
{
    throw CgidFormatError(path.string() + ": " + e.what());
}
catch (const std::exception &e)
{
    throw std::runtime_error(path.string() + ": " + e.what());
}

bool ParseCgidFile(const std::filesystem::path &path, CgidCellGrass &out, std::string *error)
{
    try
    {
        out = parse(path, 1, nullptr);
        if (error) error->clear();
        return true;
    }
    catch (const std::exception &e)
    {
        if (error) *error = path.string() + ": " + e.what();
        return false;
    }
}

CgidScanResult ScanGrassCacheDirectory(const std::filesystem::path &dir, std::string_view filter,
                                      size_t limit, bool retainCells)
{
    auto wanted = lower(std::string(filter));
    std::vector<std::filesystem::path> files;
    for (const auto &entry : std::filesystem::directory_iterator(dir))
    {
        std::string world;
        int32_t x, y;
        if (entry.is_regular_file() && ParseCgidFilename(entry.path(), world, x, y) &&
            (wanted.empty() || lower(world) == wanted))
            files.push_back(entry.path());
    }
    std::ranges::sort(files);
    if (limit && files.size() > limit) files.resize(limit);

    CgidScanResult result;
    if (retainCells) result.cells.resize(files.size());
    std::vector<std::string> errors(files.size());
    std::set<std::string> paths;
    std::mutex summary;
    std::atomic<size_t> next{};
    auto worker = [&] {
        for (size_t i; (i = next++) < files.size(); )
        {
            CgidCellGrass cell;
            if (!ParseCgidFile(files[i], cell, &errors[i])) continue;
            std::lock_guard lock(summary);
            ++result.parsedFiles;
            result.totalShapes += cell.shapes.size();
            result.totalInstances += cell.totalInstances;
            for (auto &s : cell.shapes)
            {
                auto path = lower(s.meshPath);
                std::ranges::replace(path, '/', '\\');
                paths.insert(std::move(path));
            }
            if (retainCells) result.cells[i] = std::move(cell);
        }
    };
    {
        std::vector<std::jthread> workers;
        auto threads = std::clamp(std::thread::hardware_concurrency(), 1u, 16u);
        for (size_t i = 0; i < std::min<size_t>(threads, files.size()); ++i)
            workers.emplace_back(worker);
    }
    for (auto &err : errors)
        if (!err.empty()) result.errors.push_back(std::move(err));
    std::erase_if(result.cells, [](const auto &c) { return c.worldspaceName.empty(); });
    result.uniqueMeshPaths.assign(paths.begin(), paths.end());
    return result;
}
}
