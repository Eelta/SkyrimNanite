#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace snan::active {
using Point = std::array<float, 3>;
using Plane = std::array<float, 4>;

// GPU-buffer contents are copied into private storage before worker dispatch.
// Native SE/AE positions are float3 at offset 0. UVs and packed normals are
// optional inputs to simplification, never replacements for the native VB.
struct Source {
    std::span<const std::byte> vertices, indices;
    unsigned stride{}, uvOffset{}, normalOffset{};
    bool fine{};
    // Optional model-space eye for the isolated contour experiment.
    std::optional<Point> contourEye{};
};

struct Sphere {
    Point center{};
    float radius{};
};
struct Group {
    Sphere sphere;
    float error{};
};
struct Meshlet {
    Sphere sphere;
    Point axis{};
    float cutoff{1}, altitude{};
    unsigned group{}, first{}, count{};
    int refined{-1};
    Point low{}, high{};
};
// One bit per triangle in a consecutive block of the original stream.
// A block ends when its masks cover every bit (including a short tail).
struct LeafMask {
    static constexpr unsigned width = 32;
    unsigned cluster{};
    std::uint32_t bits{};
};
// For a group of triangles with unit normals n and points p, record
// lower bounds on n dot (p - seed eye) and its product with each
// triangle's minimum altitude. Zero never authorizes a rejection.
struct FacingBound {
    float distance{}, product{};
};
struct Mesh {
    std::vector<Group> groups;
    std::vector<Meshlet> clusters;
    std::vector<LeafMask> leafMasks;
    // Exact native triangle stream followed by optional coarser cuts.
    std::vector<std::uint16_t> indices;
    unsigned original{}, leaves{};
    std::optional<Point> contourEye{};
    unsigned lockedVertices{};
    std::optional<Point> facingEye{};
    std::vector<FacingBound> facing;
    std::size_t Bytes() const noexcept;
};

// Reject incomplete triangles, unknown layouts, invalid positions and out-of-range
// indices. The oriented multiset of leaf triangles must match the input exactly.
std::optional<Mesh> Build(const Source& source, bool hierarchy);

// Affine rows of model-to-clip. With a depth row, retain faces near
// either depth clip plane even if their unclipped winding is clear.
struct View {
    std::array<Plane, 4> sides{};
    Plane forward{};
    Point eye{};
    float projection{}, altitudeScale{}, pad{};
    Plane x{}, y{}, z{};
    float width{}, height{}, maxDepth{};
    // Absolute bounds used to keep projected winding stable under rounding.
    float eyeSpan{}, rasterScale{}, depthSlope{};

    bool operator==(const View&) const = default;

    // CS exposes the engine's [0, M] viewport but mirrors it to [1-M, 1].
    // Apply the same affine map to Z/W or the constant term of Z/W.
    float DeviceDepth(float zOverW) const noexcept {
        return zOverW * maxDepth + (1.f - maxDepth);
    }
};
struct DepthProjection {
    float scale{}, offset{}; // device depth = scale + offset / forward distance in game units
};
std::optional<DepthProjection> ReversedProjection(const View& view) noexcept;
std::optional<View> Project(Plane x, Plane y, Plane w, Point eye, float width, float height, float pad,
                            Plane z = {}, float maxDepth = 1) noexcept;

// Explicit paired experiment only. Split short runs of source triangles
// by their facing at the seed view. Each selection must recheck the
// current view. No simplification or change to native triangle order.
std::optional<Mesh> BuildFacing(const Source& source, const View& seed);

// Reference implementation for explicitly requested captures. Never query a
// preceding frame's depth, even for a stationary camera. D32S8 pixel stride 8.
class DepthPyramid {
public:
    bool Build(std::span<const std::byte> source, unsigned width, unsigned height);
    // Include row padding between rows. The span ends at the last D32S8 sample.
    bool BuildPitched(std::span<const std::byte> source, unsigned width, unsigned height, std::size_t pitch);
    bool Occluded(const Meshlet& cluster, const View& view) const noexcept;

private:
    struct Level {
        unsigned width{}, height{};
        std::vector<float> depth;
    };
    unsigned width_{}, height_{};
    std::vector<Level> levels_;
};

struct Policy {
    bool frustum{}, cones{};
    float maxPixels{}; // Zero always selects the exact leaf topology.
    const DepthPyramid* currentDepth{};
};
struct Cut {
    std::vector<std::uint8_t> visible, refine;
    unsigned count{}, selected{}, outside{}, backface{}, simplified{}, occluded{};
    bool changed{};
};

// Reuse scratch for a given mesh. An unsuccessful selection or write means the
// caller must keep the original draw. Never partially submit a cut.
bool Select(const Mesh& mesh, const View& view, Policy policy, Cut& scratch);
bool Emit(const Mesh& mesh, const Cut& cut, std::span<std::uint16_t> output) noexcept;

// Invert only an exact, unsimplified selection for the sample audit.
bool EmitOmitted(const Mesh& mesh, const Cut& cut, std::span<std::uint16_t> output) noexcept;

// Forecasts can only decline a substitution. The live selection is the
// sole authority for removing an entire draw.
bool AllLeavesVisible(const Mesh& mesh, const View& view, bool cones) noexcept;
bool AnyLeafVisible(const Mesh& mesh, const View& view, bool cones) noexcept;
// For an exact leaf mesh and 0 < minIndices < original. Equality still
// requires inspection. A complete omission always requires inspection.
bool BelowCutThreshold(const Mesh& mesh, const View& view, bool cones, unsigned minIndices) noexcept;

// Recheck every omission before reusing a resident partial cut.
struct OmissionCounts {
    unsigned outside{}, backface{};
};
std::optional<OmissionCounts> RecheckOmissions(const Mesh& mesh, const View& view, bool cones,
                                             std::span<const std::uint8_t> visible, unsigned kept) noexcept;

// The caller must supply the successful exact current cut for this mesh,
// view and cone policy. Never accept a missing visible leaf on count alone.
std::optional<OmissionCounts> ReuseLargerCut(const Mesh& mesh, const View& view, bool cones,
                                             const Cut& fresh, std::span<const std::uint8_t> page,
                                             unsigned kept) noexcept;

} // namespace snan::active
