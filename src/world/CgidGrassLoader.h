#pragma once
#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace snan::world
{
struct CgidFormatError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct CgidGrassInstance
{
    std::array<float, 3> pos; // World units.
    std::array<float, 9> rotation; // Row-major mesh-to-world rotation.
    float brightness, scaleVariation; // Axis scale = 1 + scaleVariation * shader ScaleMask.
    std::array<float, 2> extra;
};

struct CgidGrassBatch
{
    std::array<float, 3> center, halfExtent; // World-space bounds.
    uint32_t unknown;
    size_t firstInstance;
    uint32_t instanceCount;
};

struct CgidGrassShape
{
    std::string meshPath;
    uint32_t formId;
    float distance; // Raw per-shape float. Interpretation is not encoded in the cache.
    std::array<uint8_t, 3> flags;
    std::vector<CgidGrassBatch> batches;
    std::vector<CgidGrassInstance> instances;
};

struct CgidCellGrass
{
    std::filesystem::path filename; // Retains seasonal variants when scanning the same cell.
    std::string worldspaceName;
    int32_t cellX{}, cellY{};
    std::vector<CgidGrassShape> shapes;
    uint64_t totalInstances{};
};

struct CgidScanResult
{
    size_t parsedFiles{}, totalShapes{};
    uint64_t totalInstances{};
    std::vector<std::string> uniqueMeshPaths;
    std::vector<std::string> errors;
    std::vector<CgidCellGrass> cells; // Populated when retainCells is true, in filename order.
};

bool ParseCgidFilename(const std::filesystem::path &path, std::string &worldspace, int32_t &x, int32_t &y);
bool ParseCgidFile(const std::filesystem::path &path, CgidCellGrass &outCell, std::string *error = nullptr);

// Only the components used for distant grass. The visitor sees each shape
// in file order, with its unthinned count and the retained instances. All
// fields of all instances still have to be finite. Shape data is valid only
// during the callback. Discard partial results if a later record throws.
struct CgidGrassSample
{
    std::array<float, 3> pos;
    float brightness, yawX, yawY, scaleVariation;
};
using CgidShapeVisitor = std::function<void(const std::string &, size_t, std::span<const CgidGrassSample>)>;
void VisitCgidSamples(const std::filesystem::path &path, uint32_t stride, int32_t &x, int32_t &y,
                      const CgidShapeVisitor &visitor);

// Each seasonal variant counts as a separate file. Zero maxCells scans the entire directory.
CgidScanResult ScanGrassCacheDirectory(const std::filesystem::path &grassDir, std::string_view worldspaceFilter = {},
                                      size_t maxCells = 0, bool retainCells = true);
}
