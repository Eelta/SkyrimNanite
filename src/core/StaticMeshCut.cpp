#include "core/StaticMeshCut.h"

#include "core/Quantization.h"
#include "core/SnanFormat.h"
#include <algorithm>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <limits>
#include <meshoptimizer.h>
#include <clusterlod.h>
#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace snan::active {
namespace {
Point XYZ(const float* p) { return {p[0], p[1], p[2]}; }
Point Sub(Point a, Point b) { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
Point Mul(Point a, float b) { return {a[0] * b, a[1] * b, a[2] * b}; }
Point Cross(Point a, Point b) {
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}
float Dot(Point a, Point b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
float Length(Point a) { return std::sqrt(Dot(a, a)); }
float Side(Plane p, Point a) { return Dot(XYZ(p.data()), a) + p[3]; }
bool Valid(Point a) {
    return std::all_of(a.begin(), a.end(), [](float f) { return std::abs(f) < 1e7f; });
}
bool Valid(Sphere s) { return Valid(s.center) && s.radius >= 0 && s.radius < 1e7f; }
Sphere Bounds(const clodBounds& b) { return {XYZ(b.center), b.radius}; }

template<class T> T Read(const std::byte* p) {
    T result;
    std::memcpy(&result, p, sizeof(T));
    return result;
}
struct Face {
    std::uint64_t key;
    unsigned value;
    bool operator<(Face b) const { return key < b.key || (key == b.key && value < b.value); }
};

// Cyclic rotations preserve winding. Use the full key, including repetition,
// so opposite windings and unequal duplicate multiplicities cannot alias.
std::uint64_t Oriented(const unsigned* p) {
    auto key = [](std::uint64_t a, std::uint64_t b, std::uint64_t c) { return (a << 32) | (b << 16) | c; };
    return std::min({key(p[0], p[1], p[2]), key(p[1], p[2], p[0]), key(p[2], p[0], p[1])});
}

float MinAltitude(std::span<const unsigned> indices, std::span<const Point> positions) {
    float result = FLT_MAX;
    for (std::size_t i = 0; i < indices.size(); i += 3) {
        const auto a = positions[indices[i]], b = positions[indices[i + 1]], c = positions[indices[i + 2]];
        auto ab = Sub(b, a), ac = Sub(c, a);
        const auto longest = std::max({Length(ab), Length(ac), Length(Sub(c, b))});
        if (!(longest > 0)) return 0;
        result = std::min(result, Length(Cross(ab, ac)) / longest);
    }
    return result;
}

// This camera-specific hierarchy is for a stationary, paired-depth
// comparison. Preserve boundaries in the original index topology, including
// authored splits. Protect triangles incident to an apparent contour. The
// private raster comparison remains authoritative for coverage and lighting.
std::vector<unsigned char> ContourLocks(std::span<const Point> vertices, std::span<const unsigned> src,
                                        const Point& eye) {
    std::vector<unsigned char> sides(vertices.size()), locks(vertices.size());
    std::vector<std::uint64_t> edges;
    edges.reserve(src.size());
    for (std::size_t i = 0; i < src.size(); i += 3) {
        const auto a = vertices[src[i]], b = vertices[src[i + 1]], c = vertices[src[i + 2]];
        const auto normal = Cross(Sub(b, a), Sub(c, a));
        const float signedArea = Dot(normal, Sub(eye, a));
        const float radius = std::max({Length(Sub(eye, a)), Length(Sub(eye, b)), Length(Sub(eye, c))});
        const float margin = .035f * radius * Length(normal);
        // A grazing or degenerate triangle is ambiguous on both sides.
        const unsigned char side = signedArea > margin ? 1 : signedArea < -margin ? 2 : 3;
        for (unsigned j = 0; j < 3; ++j) {
            const auto u = src[i + j], v = src[i + (j + 1) % 3];
            sides[u] |= side;
            // Original indices have already been validated as 16-bit.
            const auto key = (std::uint64_t(std::min(u, v)) << 16) | std::max(u, v);
            edges.push_back((key << 1) | unsigned(u > v));
        }
    }
    std::sort(edges.begin(), edges.end());
    for (std::size_t begin = 0, end; begin < edges.size(); begin = end) {
        const auto key = edges[begin] >> 1;
        end = begin + 1;
        while (end < edges.size() && (edges[end] >> 1) == key) ++end;
        if (end - begin != 2 || edges[begin] == edges[begin + 1]) {
            // Open, non-manifold or inconsistently wound edge.
            sides[key >> 16] = sides[key & 0xffff] = 3;
        }
    }
    for (std::size_t i = 0; i < src.size(); i += 3) {
        if (sides[src[i]] == 3 || sides[src[i + 1]] == 3 || sides[src[i + 2]] == 3) {
            for (unsigned j = 0; j < 3; ++j) locks[src[i + j]] = meshopt_SimplifyVertex_Lock;
        }
    }
    return locks;
}

struct Builder {
    Mesh mesh;
    std::vector<Face> faces;
    std::vector<Point> positions;

    bool Append(std::span<const unsigned> indices, unsigned group, int refined) {
        if (indices.empty() || indices.size() > kMaxClusterTriangles * 3 || indices.size() % 3 ||
            (refined != -1 && unsigned(refined) >= group)) return false;
        for (auto i : indices) if (i >= positions.size()) return false;
        auto b = meshopt_computeClusterBounds(indices.data(), indices.size(), positions[0].data(),
                                              positions.size(), sizeof(Point));
        auto id = unsigned(mesh.clusters.size());
        Meshlet c{{XYZ(b.center), b.radius}, XYZ(b.cone_axis), b.cone_cutoff, MinAltitude(indices, positions),
                  group, 0, unsigned(indices.size()), refined};
        if (!Valid(c.sphere)) return false;
        c.low = c.high = positions[indices.front()];
        for (auto i : indices) {
            for (unsigned j = 0; j < 3; ++j) {
                c.low[j] = std::min(c.low[j], positions[i][j]);
                c.high[j] = std::max(c.high[j], positions[i][j]);
            }
        }
        // meshoptimizer returns a zero sphere at the origin when the
        // entire cluster is degenerate. Three collinear positions can
        // still form a rasterized sliver after vertex transformation.
        if (c.sphere.radius == 0) {
            c.sphere.center = c.low;
            c.sphere.radius = Length(Sub(c.high, c.low));
            if (!Valid(c.sphere)) return false;
        }
        if (!(c.cutoff >= 0 && c.cutoff < 1 && Valid(c.axis) && std::abs(Length(c.axis) - 1) < 1e-4f))
            c.cutoff = 1;
        if (refined == -1) {
            ++mesh.leaves;
            for (std::size_t i = 0; i < indices.size(); i += 3)
                faces.push_back({Oriented(indices.data() + i), id});
        } else {
            c.first = unsigned(mesh.indices.size());
            for (auto i : indices) mesh.indices.push_back(std::uint16_t(i));
        }
        mesh.clusters.push_back(c);
        return true;
    }

    bool MatchSorted(std::span<const unsigned> native, std::span<unsigned> owner) {
        std::vector<Face> ordered;
        ordered.reserve(faces.size());
        for (unsigned i = 0; i < native.size(); i += 3) ordered.push_back({Oriented(native.data() + i), i / 3});
        std::sort(ordered.begin(), ordered.end());
        std::sort(faces.begin(), faces.end());
        for (std::size_t i = 0; i < ordered.size(); ++i) {
            if (faces[i].key != ordered[i].key) return false;
            owner[ordered[i].value] = faces[i].value;
        }
        return true;
    }

    bool MatchLeaves(std::span<const unsigned> native, std::span<unsigned> owner) {
        // Append records faces in increasing cluster order. Link them
        // backwards so that repeated keys are consumed in that order,
        // just as a sort by (key, cluster) would pair them with the
        // original triangle positions.
        const unsigned count = unsigned(faces.size());
        const unsigned buckets = std::bit_ceil(std::max(count, 2u));
        const unsigned shift = 64 - std::bit_width(buckets - 1);
        auto bucket = [shift](std::uint64_t key) {
            return unsigned((key * 0x9e3779b97f4a7c15ull) >> shift);
        };
        // At most 65,535 triangles, so the largest position is 65,534.
        std::vector<std::uint16_t> links(buckets + count, UINT16_MAX);
        auto* next = links.data() + buckets;
        for (unsigned i = count; i > 0;) {
            --i;
            auto& head = links[bucket(faces[i].key)];
            next[i] = head;
            head = std::uint16_t(i);
        }
        // Never accept a hash match alone. Bound the total unsuccessful
        // probes, then use the complete sort for concentrated inputs.
        unsigned remaining = 4 * count;
        for (unsigned i = 0; i < count; ++i) {
            const auto key = Oriented(native.data() + 3 * i);
            auto* link = &links[bucket(key)];
            while (*link != UINT16_MAX && faces[*link].key != key) {
                if (!remaining) return MatchSorted(native, owner);
                --remaining;
                link = next + *link;
            }
            const auto match = *link;
            if (match == UINT16_MAX) return false;
            owner[i] = faces[match].value;
            *link = next[match];
        }
        return true;
    }

    bool Match(std::span<const unsigned> native) {
        if (faces.empty() || faces.size() > UINT16_MAX || faces.size() * 3 != native.size()) return false;
        std::vector<unsigned> owner(faces.size());
        if (!MatchLeaves(native, owner)) return false;
        // The multiset match above gives one leaf per original
        // triangle. Group IDs repeat within short stretches of the native
        // stream even when the meshlet builder interleaves their faces.
        for (std::size_t first = 0; first < owner.size(); first += LeafMask::width) {
            const auto count = std::min<std::size_t>(LeafMask::width, owner.size() - first);
            const auto begin = mesh.leafMasks.size();
            for (unsigned i = 0; i < count; ++i) {
                const auto id = owner[first + i];
                auto j = begin;
                while (j < mesh.leafMasks.size() && mesh.leafMasks[j].cluster != id) ++j;
                if (j == mesh.leafMasks.size()) mesh.leafMasks.push_back({id, 0});
                mesh.leafMasks[j].bits |= std::uint32_t{1} << i;
            }
        }
        return !mesh.leafMasks.empty();
    }
};

// A residual on each plane is not a model-space distance. For a wide
// projection a small X residual can move the reconstructed eye by several
// times the guard. Bound the correction with the three inverse columns.
bool ConsistentEye(const View& v) {
    const auto x = XYZ(v.x.data()), y = XYZ(v.y.data()), w = XYZ(v.forward.data());
    const auto xy = Cross(x, y), yw = Cross(y, w), wx = Cross(w, x);
    const float det = -Dot(xy, w);
    const auto residual = [&](const Plane& p) {
        return std::abs(double(p[0]) * v.eye[0] + double(p[1]) * v.eye[1] +
                        double(p[2]) * v.eye[2] + p[3]);
    };
    return det > 0 && Length(yw) * residual(v.x) + Length(wx) * residual(v.y) +
           Length(xy) * residual(v.forward) < .9999 * det * v.pad;
}

bool FacingView(const View& v) {
    if (!ReversedProjection(v) || !Valid(v.eye) || !(v.altitudeScale > 0 && v.altitudeScale < 1e6f) ||
        !(v.width >= 1 && v.height >= 1 && v.pad < 1e6f)) return false;
    for (const auto& p : v.sides)
        if (!(std::abs(Length(XYZ(p.data())) - 1) < 1.e-4f && std::isfinite(p[3]))) return false;
    return std::abs(Length(XYZ(v.forward.data())) - 1) < 1.e-4f && ConsistentEye(v);
}

FacingBound SeedFacing(const View& v, Point a, Point b, Point c) {
    const auto ab = Sub(b, a), ac = Sub(c, a);
    const float edge = std::max({Length(ab), Length(ac), Length(Sub(c, b))});
    const auto normal = Cross(ab, ac);
    const float area = Length(normal);
    if (!(edge > 0 && area > 1.e-4f * edge * edge)) return {};
    const auto delta = Sub(a, v.eye);
    const float radius = std::max({Length(delta), Length(Sub(b, v.eye)), Length(Sub(c, v.eye))});
    const float distance = Dot(normal, delta) / area;
    // Keep grazing, near-clipped and subpixel faces out of the candidate
    // bin. This seed test never suffices to hide a triangle.
    if (!(distance > v.pad + .035f * radius)) return {};
    const float wa = Side(v.forward, a), wb = Side(v.forward, b), wc = Side(v.forward, c);
    const float altitude = area / edge;
    if (!(std::min({wa, wb, wc}) > 16 * v.pad &&
          v.altitudeScale * altitude * (distance - v.pad) > .25f * std::max({wa, wb, wc}) * radius)) return {};
    return {distance, altitude * distance};
}

bool FacingLeaves(Builder& b, std::span<const unsigned> input, const View& seed) {
    constexpr unsigned window = 16;
    b.mesh.facingEye = seed.eye;
    b.mesh.groups.push_back({{}, FLT_MAX});
    while (!input.empty()) {
        const auto part = input.first(std::min<std::size_t>(window * 3, input.size()));
        input = input.subspan(part.size());
        unsigned bins[2][window * 3], count[2]{};
        FacingBound bound{FLT_MAX, FLT_MAX};
        for (std::size_t i = 0; i < part.size(); i += 3) {
            const auto f = SeedFacing(seed, b.positions[part[i]], b.positions[part[i + 1]], b.positions[part[i + 2]]);
            const unsigned bin = f.distance > 0;
            if (bin) {
                bound.distance = std::min(bound.distance, f.distance);
                bound.product = std::min(bound.product, f.product);
            }
            for (unsigned k = 0; k < 3; ++k) bins[bin][count[bin]++] = part[i + k];
        }
        for (unsigned j = 0; j < 2; ++j) {
            if (!count[j]) continue;
            if (!b.Append({bins[j], count[j]}, 0, -1)) return false;
            b.mesh.facing.push_back(j ? bound : FacingBound{});
        }
    }
    return true;
}

bool LeafOnly(Builder& b, std::span<const unsigned> input, bool fine) {
    const auto verts = fine ? 32u : kMaxClusterVertices;
    const auto tris = fine ? 32u : kMaxClusterTriangles;
    const auto limit = meshopt_buildMeshletsBound(input.size(), verts, tris);
    std::vector<meshopt_Meshlet> data(limit);
    std::vector<unsigned> vertices(input.size());
    std::vector<unsigned char> triangles(input.size() + limit * 3);
    const auto count = meshopt_buildMeshlets(data.data(), vertices.data(), triangles.data(), input.data(), input.size(),
                                             b.positions[0].data(), b.positions.size(), sizeof(Point),
                                             verts, tris, fine ? 0.6f : 0.25f);
    b.mesh.groups.push_back({{}, FLT_MAX});
    for (std::size_t i = 0; i < count; ++i) {
        const auto& m = data[i];
        unsigned expanded[3 * kMaxClusterTriangles];
        for (unsigned j = 0; j < m.triangle_count * 3; ++j)
            expanded[j] = vertices[m.vertex_offset + triangles[m.triangle_offset + j]];
        if (!fine) {
            if (!b.Append({expanded, m.triangle_count * 3}, 0, -1)) return false;
            continue;
        }
        // Keep faces with very different normals in separate cones. Match()
        // reconstructs the unmodified native triangle order after partitioning.
        unsigned bins[6][32 * 3], sizes[6]{};
        for (unsigned j = 0; j < m.triangle_count * 3; j += 3) {
            const auto p = b.positions[expanded[j]];
            const auto normal = Cross(Sub(b.positions[expanded[j + 1]], p), Sub(b.positions[expanded[j + 2]], p));
            unsigned axis = 0;
            for (unsigned k = 1; k < 3; ++k)
                if (std::abs(normal[k]) > std::abs(normal[axis])) axis = k;
            const auto bin = 2 * axis + unsigned(normal[axis] < 0);
            for (unsigned k = 0; k < 3; ++k) bins[bin][sizes[bin]++] = expanded[j + k];
        }
        for (unsigned k = 0; k < 6; ++k)
            if (sizes[k] && !b.Append({bins[k], sizes[k]}, 0, -1)) return false;
    }
    return true;
}
} // namespace

std::size_t Mesh::Bytes() const noexcept {
    return sizeof(*this) + groups.capacity() * sizeof(Group) + clusters.capacity() * sizeof(Meshlet) +
           leafMasks.capacity() * sizeof(LeafMask) + indices.capacity() * sizeof(std::uint16_t) +
           facing.capacity() * sizeof(FacingBound);
}

static std::optional<Mesh> BuildImpl(const Source& src, bool hierarchy, const View* seed) {
    if (src.contourEye && (!hierarchy || src.fine || !Valid(*src.contourEye))) return {};
    const auto stride = src.stride;
    if (stride < 16 || stride > 60 || stride % 4 || src.vertices.empty() || src.vertices.size() % stride ||
        src.vertices.size() / stride > UINT16_MAX || src.indices.empty() || src.indices.size() % 6 ||
        src.indices.size() / 6 > UINT16_MAX) return {};
    const auto n = src.vertices.size() / stride;
    auto fits = [stride](unsigned offset) { return offset >= 16 && offset <= stride - 4 && offset % 4 == 0; };
    if (hierarchy && (!fits(src.uvOffset) || !fits(src.normalOffset) || src.uvOffset == src.normalOffset)) return {};
    Builder b;
    b.positions.resize(n);
    std::vector<std::array<float, 5>> attr(hierarchy ? n : 0);
    for (unsigned i = 0; i < n; ++i) {
        const auto* vertex = src.vertices.data() + i * stride;
        b.positions[i] = Read<Point>(vertex);
        if (!Valid(b.positions[i])) return {};
        if (hierarchy) {
            const auto uv = UnpackHalf2(Read<std::uint32_t>(vertex + src.uvOffset));
            if (!std::isfinite(uv[0]) || !std::isfinite(uv[1])) return {};
            const auto normal = Read<std::array<std::uint8_t, 4>>(vertex + src.normalOffset);
            attr[i] = {normal[0] / 127.5f - 1, normal[1] / 127.5f - 1, normal[2] / 127.5f - 1, uv[0], uv[1]};
        }
    }
    b.mesh.original = unsigned(src.indices.size() / 2);
    b.mesh.indices.resize(b.mesh.original);
    std::memcpy(b.mesh.indices.data(), src.indices.data(), src.indices.size());
    std::vector<unsigned> indices(b.mesh.indices.begin(), b.mesh.indices.end());
    for (auto i : indices) if (i >= n) return {};
    b.faces.reserve(indices.size() / 3);
    if (seed) {
        if (!FacingLeaves(b, indices, *seed)) return {};
    } else if (!hierarchy) {
        if (!LeafOnly(b, indices, src.fine)) return {};
    } else {
        std::vector<unsigned char> locks;
        if (src.contourEye) {
            locks = ContourLocks(b.positions, indices, *src.contourEye);
            b.mesh.contourEye = src.contourEye;
            b.mesh.lockedVertices = unsigned(std::count_if(locks.begin(), locks.end(), [](auto v) { return v != 0; }));
        }
        const float weights[]{0.5f, 0.5f, 0.5f, 1.f, 1.f};
        clodMesh input{indices.data(), indices.size(), n, b.positions[0].data(), sizeof(Point), attr[0].data(),
                       sizeof(attr[0]), locks.empty() ? nullptr : locks.data(), weights, 5, 0x1f};
        auto cfg = clodDefaultConfig(kMaxClusterTriangles);
        cfg.max_vertices = kMaxClusterVertices;
        cfg.partition_size = 16;
        cfg.simplify_fallback_sloppy = false;
        cfg.simplify_dilate_borders = false;
        cfg.simplify_preserve_folds = true;
        if (src.contourEye) {
            cfg.simplify_permissive = false;
            cfg.simplify_ratio = .75f;
            cfg.simplify_threshold = .95f;
        }
        bool valid = true;
        clodBuild(cfg, input, [&](clodGroup g, const clodCluster* clusters, std::size_t count) {
            auto group = unsigned(b.mesh.groups.size());
            b.mesh.groups.push_back({Bounds(g.simplified), g.simplified.error});
            valid &= Valid(b.mesh.groups.back().sphere) && std::isfinite(g.simplified.error) && g.simplified.error >= 0;
            for (std::size_t i = 0; valid && i < count; ++i) {
                const auto& c = clusters[i];
                valid = b.Append({c.indices, c.index_count}, group, c.refined);
            }
            return int(group);
        });
        if (!valid) return {};
    }
    if (!b.Match(indices)) return {};
    return std::move(b.mesh);
}

std::optional<Mesh> Build(const Source& src, bool hierarchy) {
    return BuildImpl(src, hierarchy, nullptr);
}

std::optional<Mesh> BuildFacing(const Source& src, const View& seed) {
    if (src.fine || src.contourEye || !FacingView(seed)) return {};
    return BuildImpl(src, false, &seed);
}

std::optional<View> Project(Plane x, Plane y, Plane w, Point eye, float width, float height, float pad,
                            Plane z, float maxDepth) noexcept {
    if (!Valid(eye) || !(width >= 1 && width <= 16384 && height >= 1 && height <= 16384 &&
                         pad > 0 && pad < 1e6f)) return {};
    const float scale = Length(XYZ(w.data()));
    if (!(scale > 1e-5f && scale < 1e5f)) return {};
    for (auto* row : {&x, &y, &w}) {
        for (auto& f : *row) {
            f /= scale;
            if (!std::isfinite(f)) return {};
        }
        // All three planes must pass through the model-space camera.
        if (std::abs(Side(*row, eye)) > pad) return {};
    }
    View view{};
    view.eye = eye;
    view.pad = pad;
    view.forward = w;
    view.x = x;
    view.y = y;
    for (auto& n : z) n /= scale;
    view.z = z;
    view.width = width;
    view.height = height;
    view.maxDepth = maxDepth;
    const auto f = XYZ(w.data()), sx = Mul(XYZ(x.data()), width * 0.5f), sy = Mul(XYZ(y.data()), height * 0.5f);
    const float det = Dot(Cross(sx, sy), f);
    const auto ax = Length(Cross(sx, f)), ay = Length(Cross(sy, f));
    // World X right, Z up, Y forward, CCW front. A reflected basis or
    // non-perspective camera cannot use this cone orientation.
    if (!(ax > 0 && ay > 0 && ax < 1e6f && ay < 1e6f && det < -0.999f * ax * ay)) return {};
    view.projection = std::max(ax, ay);
    view.altitudeScale = -det / std::hypot(ax, ay);
    view.rasterScale = std::sqrt(Dot(sx, sx) + Dot(sy, sy));
    view.eyeSpan = 2 * Length(eye) + pad;
    view.depthSlope = Length(XYZ(z.data()));
    if (!ConsistentEye(view) || !(8 * FLT_EPSILON * view.eyeSpan < pad) ||
        !std::isfinite(view.rasterScale) || !std::isfinite(view.depthSlope) || !std::isfinite(z[3])) return {};
    for (unsigned i = 0; i < 4; ++i) {
        auto& p = view.sides[i];
        auto& row = i < 2 ? x : y;
        // Leave room for temporal jitter and raster subpixel rounding.
        const float guard = 1.f + 8.f / (i < 2 ? width : height);
        for (unsigned j = 0; j < 4; ++j) p[j] = w[j] * guard + ((i & 1) ? -row[j] : row[j]);
        const float length = Length(XYZ(p.data()));
        if (!(length >= 1e-5f)) return {};
        for (auto& v : p) v /= length;
    }
    return view;
}

std::optional<DepthProjection> ReversedProjection(const View& v) noexcept {
    if (!(v.maxDepth >= .999996f && v.maxDepth <= 1 && v.pad > 0)) return {};
    const auto& w = v.forward;
    const auto& z = v.z;
    const float slope = z[0] * w[0] + z[1] * w[1] + z[2] * w[2];
    for (unsigned j = 0; j < 3; ++j)
        if (!(std::abs(z[j] - slope * w[j]) < 1e-5f)) return {};
    // Z/W is affine in reciprocal W. Only the constant term receives
    // the viewport translation. Undo model scaling for the coefficient.
    const float offset = (z[3] - slope * w[3]) * v.maxDepth / v.pad;
    if (!(slope <= 0 && offset > 0 && std::isfinite(offset))) return {};
    return DepthProjection{v.DeviceDepth(slope), offset};
}

bool DepthPyramid::Build(std::span<const std::byte> source, unsigned width, unsigned height) {
    return BuildPitched(source, width, height, std::size_t(width) * 8);
}

bool DepthPyramid::BuildPitched(std::span<const std::byte> source, unsigned width, unsigned height, std::size_t pitch) {
    levels_.clear();
    width_ = height_ = 0;
    const std::size_t line = std::size_t(width) * 8;
    if (!width || !height || width > 16384 || height > 16384 || std::size_t(width) * height > 10000000 ||
        pitch < line || source.size() < line || (source.size() - line) / pitch != height - 1 ||
        (source.size() - line) % pitch != 0) return false;
    // The minimum in reversed Z is the farthest sample. A single clear
    // pixel prevents the tile from proving occlusion. Ignore stencil bits.
    // For D32 in [0, 1] the unsigned magnitudes already sort by depth.
    // Keep the first zero on ties, even when the caller flushes subnormals.
    constexpr auto one = std::bit_cast<std::uint32_t>(1.f);
    const auto reduce = [](float& current, std::uint32_t bits) {
        if ((bits & 0x7fffffffu) < (std::bit_cast<std::uint32_t>(current) & 0x7fffffffu))
            current = std::bit_cast<float>(bits);
    };
    Level level{(width + 3) / 4, (height + 3) / 4};
    level.depth.assign(std::size_t(level.width) * level.height, 1.f);
    for (unsigned y = 0; y < height; ++y) {
        const auto* row = source.data() + pitch * y;
        auto* tiles = level.depth.data() + (y / 4) * level.width;
        unsigned x = 0;
#if defined(_M_X64) || defined(__SSE2__)
        // Four D32S8 samples occupy 32 bytes. Shuffle out stencil and
        // padding before testing depth so unused bits cannot reject a row.
        for (; x + 4 <= width; x += 4) {
            const auto* p = row + x * 8;
            const auto z = _mm_shuffle_ps(Read<__m128>(p), Read<__m128>(p + 16), _MM_SHUFFLE(2, 0, 2, 0));
            // Inspect raw bits before using floating point. A sign or an
            // out-of-range word sends the rest of this row through the
            // scalar validator, which also handles negative zero.
            const auto bits = _mm_castps_si128(z);
            const auto over = _mm_cmpgt_epi32(bits, _mm_set1_epi32(static_cast<int>(one)));
            if (_mm_movemask_ps(_mm_or_ps(z, _mm_castsi128_ps(over)))) break;
            // Adding one to each exponent maps [0, 1] to normal floats
            // in the same order. MINPS is then independent of DAZ and FTZ.
            constexpr int bias = 1 << 23;
            const auto key = _mm_castsi128_ps(_mm_add_epi32(bits, _mm_set1_epi32(bias)));
            const auto pair = _mm_min_ps(_mm_shuffle_ps(key, key, _MM_SHUFFLE(3, 3, 1, 1)), key);
            const auto minimum = _mm_min_ss(_mm_movehl_ps(pair, pair), pair);
            reduce(tiles[x / 4], std::bit_cast<std::uint32_t>(_mm_cvtss_f32(minimum)) - bias);
        }
#endif
        for (; x < width; ++x) {
            const auto bits = Read<std::uint32_t>(row + x * 8);
            if (bits > one && bits != 0x80000000u) return false;
            reduce(tiles[x / 4], bits);
        }
    }
    for (;;) {
        levels_.push_back(std::move(level));
        const auto& last = levels_.back();
        if (last.width == 1 && last.height == 1) break;
        level = {(last.width + 1) / 2, (last.height + 1) / 2};
        level.depth.assign(std::size_t(level.width) * level.height, 1.f);
        for (unsigned y = 0; y < last.height; ++y)
            for (unsigned x = 0; x < last.width; ++x) {
                auto& d = level.depth[(y / 2) * level.width + x / 2];
                reduce(d, std::bit_cast<std::uint32_t>(last.depth[y * last.width + x]));
            }
    }
    width_ = width;
    height_ = height;
    return true;
}

bool DepthPyramid::Occluded(const Meshlet& c, const View& v) const noexcept {
    if (levels_.empty() || v.width != float(width_) || v.height != float(height_) ||
        !(v.maxDepth >= .999996f && v.maxDepth <= 1) || !(Side(v.z, v.eye) > 0)) return false;
    if (!(v.pad > 0 && v.pad < 1e6f) || !Valid(c.low) || !Valid(c.high)) return false;
    // A small pad can disappear in a float at large model coordinates.
    // Form the box in double precision and bound errors in the shader's
    // dot products and in normalization of each matrix row. Use absolute
    // products because a small W can be the difference of large terms.
    std::array<double, 3> low{}, high{}, reach{};
    for (unsigned j = 0; j < 3; ++j) {
        if (c.low[j] > c.high[j]) return false;
        low[j] = double(c.low[j]) - v.pad;
        high[j] = double(c.high[j]) + v.pad;
        reach[j] = std::max(std::abs(low[j]), std::abs(high[j]));
    }
    const auto error = [&](const Plane& row) {
        double magnitude = std::abs(row[3]);
        for (unsigned j = 0; j < 3; ++j) magnitude += std::abs(row[j]) * reach[j];
        return 16 * FLT_EPSILON * magnitude;
    };
    const double dw = error(v.forward), dz = error(v.z), dx = error(v.x), dy = error(v.y);

    // With W bounded above zero, each extremal ratio (including either
    // sign of the row errors) is linear-fractional on the box. Its
    // extrema occur at corners. Never extrapolate through a clip plane.
    double x0 = v.width, y0 = v.height, x1 = 0, y1 = 0;
    float nearest = 0;
    for (unsigned i = 0; i < 8; ++i) {
        const auto side = [&](const Plane& row) {
            double value = row[3];
            for (unsigned j = 0; j < 3; ++j) value += row[j] * ((i & (1u << j)) ? high[j] : low[j]);
            return value;
        };
        const double w = side(v.forward), z = side(v.z), minW = w - dw;
        if (!(minW > v.pad && z > dz && z + dz < minW)) return false;
        nearest = std::max(nearest, v.DeviceDepth(float((z + dz) / minW)));
        const auto expand = [&](double ratio, double delta, double half, double& lo, double& hi) {
            const double center = (1 + ratio) * half;
            const double radius = 4 + (delta + std::abs(ratio) * dw) / minW * half;
            if (!std::isfinite(center) || !std::isfinite(radius)) return false;
            lo = std::min(lo, center - radius);
            hi = std::max(hi, center + radius);
            return true;
        };
        if (!expand(side(v.x) / w, dx, v.width * .5, x0, x1) ||
            !expand(-side(v.y) / w, dy, v.height * .5, y0, y1)) return false;
    }
    if (x1 <= 0 || y1 <= 0 || x0 >= v.width || y0 >= v.height) return false;
    unsigned left = unsigned(std::max(0., x0)) / 4, top = unsigned(std::max(0., y0)) / 4;
    unsigned right = unsigned(std::min(v.width - 1., x1)) / 4, bottom = unsigned(std::min(v.height - 1., y1)) / 4;
    for (const auto& level : levels_) {
        if (right - left <= 7 && bottom - top <= 7) {
            const float guard = nearest + std::max(1e-6f, nearest * 2e-4f);
            for (unsigned y = top; y <= bottom; ++y)
                for (unsigned x = left; x <= right; ++x)
                    if (!(level.depth[y * level.width + x] > guard)) return false;
            return true;
        }
        left /= 2;
        top /= 2;
        right /= 2;
        bottom /= 2;
    }
    return false;
}

namespace {
// A long wall can have a sphere that straddles a side plane while its
// entire box lies outside. Both separation tests keep the temporal and
// model-space guards plus a roundoff margin for large cancelling terms.
constexpr float sideRoundoff = 8.f * FLT_EPSILON;
bool Outside(const Meshlet& c, const View& v) {
    for (const auto& p : v.sides) {
        const auto& center = c.sphere.center;
        const float distance = Side(p, center);
        if (!(distance < -v.pad)) continue;
        const float reach = c.sphere.radius + v.pad;
        if (distance < -reach) {
            // Side plane normals have unit length. The L1 norm bounds
            // the sum of the absolute products in their dot product.
            const float magnitude = std::abs(center[0]) + std::abs(center[1]) +
                                    std::abs(center[2]) + std::abs(p[3]) + reach;
            if (distance < -reach - sideRoundoff * magnitude) return true;
        }
        const float x = p[0] * (p[0] >= 0 ? c.high[0] : c.low[0]);
        const float y = p[1] * (p[1] >= 0 ? c.high[1] : c.low[1]);
        const float z = p[2] * (p[2] >= 0 ? c.high[2] : c.low[2]);
        const float scale = std::abs(x) + std::abs(y) + std::abs(z) + std::abs(p[3]);
        if (x + y + z + p[3] < -v.pad - sideRoundoff * scale) return true;
    }
    return false;
}

// Each call tests the same four side planes for every visited cluster.
// Transpose once per call and keep the scalar dot product order in
// each lane, including the final addition of the plane offset.
struct SidePlanes {
#if defined(_M_X64) || defined(__SSE2__)
    __m128 x, y, z, w;
    __m128 negativePad, absW;

    explicit SidePlanes(const View& view) {
        x = _mm_loadu_ps(view.sides[0].data());
        y = _mm_loadu_ps(view.sides[1].data());
        z = _mm_loadu_ps(view.sides[2].data());
        w = _mm_loadu_ps(view.sides[3].data());
        _MM_TRANSPOSE4_PS(x, y, z, w);
        negativePad = _mm_set1_ps(-view.pad);
        absW = _mm_andnot_ps(_mm_set1_ps(-0.f), w);
    }

    bool Rejects(const Meshlet& cluster, const View& view) const {
        const auto& center = cluster.sphere.center;
        const auto dx = _mm_mul_ps(x, _mm_set1_ps(center[0]));
        const auto dy = _mm_mul_ps(y, _mm_set1_ps(center[1]));
        const auto dz = _mm_mul_ps(z, _mm_set1_ps(center[2]));
        const auto distance = _mm_add_ps(_mm_add_ps(_mm_add_ps(dx, dy), dz), w);
        const auto edge = _mm_cmplt_ps(distance, negativePad);
        if (!_mm_movemask_ps(edge)) return false;
        // For a nonnegative radius, the protected sphere limit is
        // at least as far out as the padded center test.
        const auto reach = cluster.sphere.radius + view.pad;
        const auto norm = std::abs(center[0]) + std::abs(center[1]) + std::abs(center[2]);
        const auto magnitude = _mm_add_ps(_mm_add_ps(_mm_set1_ps(norm), absW), _mm_set1_ps(reach));
        const auto scale = _mm_set1_ps(sideRoundoff);
        const auto limit = _mm_sub_ps(_mm_set1_ps(-reach), _mm_mul_ps(scale, magnitude));
        if (_mm_movemask_ps(_mm_cmplt_ps(distance, limit))) return true;
        // Borderline centers still need the original box test.
        return Outside(cluster, view);
    }
#else
    explicit SidePlanes(const View&) {}
    bool Rejects(const Meshlet& cluster, const View& view) const { return Outside(cluster, view); }
#endif
};

// An unclipped triangle cannot flip winding if its projected minimum
// altitude exceeds twice the maximum displacement of a vertex. Bound
// the error of each affine dot product by the norm of its row times
// 8 eps * (|position| + |eye|). Perspective division contributes a
// second term from W. Retain near/far intersections and uncertain faces.
bool StableWinding(const View& v, Point center, float w, float radius, float reach, float product) {
    const float nearW = w - radius;
    const float err = 8 * FLT_EPSILON * (v.eyeSpan + reach);
    if (!(nearW > err && v.rasterScale > 0)) return false;
    if (v.z != Plane{}) {
        const float z = Side(v.z, center);
        const float spread = v.depthSlope * (radius + err) + 8 * FLT_EPSILON * std::abs(v.z[3]);
        if (!(z > spread && z + spread < nearW)) return false;
    }
    const float shift = v.rasterScale * err * (nearW + reach) / (nearW * (nearW - err));
    const float margin = std::max(.25f, .015625f + 2 * shift);
    return v.altitudeScale * product > margin * (w + radius) * reach;
}

bool Backface(const Meshlet& c, const View& v) {
    if (!(c.cutoff < 0.999f && c.altitude > 0)) return false;
    const auto center = c.sphere.center;
    const float radius = c.sphere.radius + v.pad;
    const float w = Side(v.forward, center);
    if (w <= radius) return false;
    const auto delta = Sub(center, v.eye);
    const float axial = Dot(delta, c.axis);
    if (!(axial > 0)) return false;
    // Bound n dot (p - eye) for every face in the normal cone and
    // every point in the sphere. Leave an angular safety margin.
    const float sine = c.cutoff + 0.001f;
    const float cosine = std::sqrt(1 - sine * sine);
    const float d = axial * cosine - sine * Length(Sub(delta, Mul(c.axis, axial))) - radius;
    if (!(d > 0)) return false;
    // Projected signed area scales by |det(X,Y,W)| * d / (w0*w1*w2).
    // Dividing by the longest projected edge cancels two w factors.
    // Keep very thin or subpixel faces whose raster winding can flip.
    return StableWinding(v, center, w, radius, Length(delta) + radius, c.altitude * d);
}

// Shifting the eye by t reduces any unit-normal signed distance by at
// most |t|. For d >= d_min, altitude * (d - t) is at least the stored
// minimum product times (1 - t / d_min). As in Backface, guard the
// raster winding and keep clipped or ambiguous geometry.
bool FacingBack(const Meshlet& c, const FacingBound& bound, const View& v, float motion) {
    if (!(bound.distance > motion && bound.product > 0)) return false;
    const auto center = c.sphere.center;
    const float radius = c.sphere.radius + v.pad;
    const float w = Side(v.forward, center);
    if (!(w > radius + 16 * v.pad)) return false;
    const float product = bound.product * (1 - motion / bound.distance);
    return StableWinding(v, center, w, radius, Length(Sub(center, v.eye)) + radius, product);
}

template<bool exactCull>
void SelectClusters(const Mesh& mesh, const View& view, Policy policy, Cut& cut, bool facing, float motion) {
    const SidePlanes planes(view);
    for (std::size_t i = 0; i < mesh.clusters.size(); ++i) {
        const auto& c = mesh.clusters[i];
        bool visible = exactCull ? c.refined < 0 :
            cut.refine[c.group] && (c.refined < 0 || !cut.refine[unsigned(c.refined)]);
        if (visible && (exactCull || policy.frustum) && planes.Rejects(c, view)) {
            ++cut.outside;
            visible = false;
        }
        if (visible && (exactCull || policy.cones) &&
            (facing ? FacingBack(c, mesh.facing[i], view, motion) : Backface(c, view))) {
            ++cut.backface;
            visible = false;
        }
        if (visible && !exactCull && policy.currentDepth && policy.currentDepth->Occluded(c, view)) {
            ++cut.occluded;
            visible = false;
        }
        if (visible) {
            cut.count += c.count;
            ++cut.selected;
            if constexpr (!exactCull) cut.simplified += c.refined >= 0;
        }
        cut.changed |= visible != (cut.visible[i] != 0);
        cut.visible[i] = visible;
    }
}
} // namespace

bool AllLeavesVisible(const Mesh& mesh, const View& view, bool cones) noexcept {
    if (!mesh.leaves || mesh.leaves != mesh.clusters.size() || !(view.projection > 0)) return false;
    const SidePlanes planes(view);
    for (const auto& cluster : mesh.clusters)
        if (planes.Rejects(cluster, view) || (cones && Backface(cluster, view))) return false;
    return true;
}

bool BelowCutThreshold(const Mesh& mesh, const View& view, bool cones, unsigned minIndices) noexcept {
    if (!mesh.leaves || mesh.leaves != mesh.clusters.size() || !(view.projection > 0) ||
        !minIndices || minIndices >= mesh.original) return false;
    const SidePlanes planes(view);
    unsigned visibleLimit = mesh.original - minIndices;
    for (const auto& cluster : mesh.clusters) {
        if (planes.Rejects(cluster, view) || (cones && Backface(cluster, view))) {
            if (cluster.count >= minIndices) return false;
            minIndices -= cluster.count;
        } else {
            if (cluster.count > visibleLimit) return true;
            visibleLimit -= cluster.count;
        }
    }
    return true;
}

bool AnyLeafVisible(const Mesh& mesh, const View& view, bool cones) noexcept {
    if (!mesh.leaves || mesh.leaves != mesh.clusters.size() || !(view.projection > 0)) return false;
    for (const auto& cluster : mesh.clusters)
        if (!Outside(cluster, view) && !(cones && Backface(cluster, view))) return true;
    return false;
}

std::optional<OmissionCounts> RecheckOmissions(const Mesh& mesh, const View& view, bool cones,
                                             std::span<const std::uint8_t> visible, unsigned kept) noexcept {
    if (!kept || kept >= mesh.original || kept % 3 || visible.size() != mesh.leaves ||
        mesh.leaves != mesh.clusters.size() || !(view.projection > 0 && view.pad > 0)) return {};
    const SidePlanes planes(view);
    unsigned omitted = 0;
    OmissionCounts result;
    for (std::size_t i = 0; i < visible.size(); ++i) {
        if (visible[i] == 1) continue;
        const auto& cluster = mesh.clusters[i];
        if (visible[i] || cluster.count > mesh.original - omitted) return {};
        if (planes.Rejects(cluster, view)) ++result.outside;
        else if (cones && Backface(cluster, view)) ++result.backface;
        else return {};
        omitted += cluster.count;
    }
    if (omitted != mesh.original - kept) return {};
    return result;
}

// A page may draw additional hidden leaves. It must contain every fresh
// leaf. Charge any extra triangles against all three caps before scanning.
std::optional<OmissionCounts> ReuseLargerCut(const Mesh& mesh, const View& view, bool cones,
                                             const Cut& fresh, std::span<const std::uint8_t> page,
                                             unsigned kept) noexcept {
    if (!fresh.count || fresh.count % 3 || kept <= fresh.count || kept >= mesh.original || kept % 3 ||
        mesh.original > 3u * UINT16_MAX || mesh.original != mesh.indices.size()) return {};
    const unsigned extra = kept - fresh.count;
    if (extra * 100 > mesh.original || extra * 20 > fresh.count || extra * 8 > mesh.original - fresh.count)
        return {};
    if (!mesh.leaves || mesh.leaves != mesh.clusters.size() || mesh.leaves > mesh.original / 3 ||
        mesh.contourEye || mesh.facingEye || fresh.visible.size() != mesh.leaves || page.size() != mesh.leaves ||
        fresh.simplified || fresh.occluded || !fresh.selected || fresh.selected >= mesh.leaves ||
        fresh.outside > mesh.leaves || fresh.backface > mesh.leaves || (!cones && fresh.backface) ||
        fresh.outside + fresh.backface + fresh.selected != mesh.leaves ||
        !(view.projection > 0 && std::isfinite(view.projection) && std::isfinite(view.width) &&
          std::isfinite(view.height) && std::isfinite(view.eyeSpan) && std::isfinite(view.rasterScale) &&
          std::isfinite(view.depthSlope)) || !FacingView(view)) return {};

    // The current selection already certified every zero bit. Reclassify
    // only differences to report the actual remaining omissions.
    const SidePlanes planes(view);
    OmissionCounts hidden{fresh.outside, fresh.backface};
    unsigned remaining = extra;
    auto restore = [&](unsigned i) {
        if (page[i] != 1 || fresh.visible[i]) return false;
        const auto& c = mesh.clusters[i];
        if (!c.count || c.count % 3 || c.count > remaining || c.refined >= 0) return false;
        remaining -= c.count;
        if (planes.Rejects(c, view)) {
            if (!hidden.outside) return false;
            --hidden.outside;
        } else {
            if (!cones || !hidden.backface || !Backface(c, view)) return false;
            --hidden.backface;
        }
        return true;
    };
    unsigned i = 0;
#if defined(_M_X64) || defined(__SSE2__)
    for (; mesh.leaves - i >= 16; i += 16) {
        const auto p = _mm_loadu_si128(reinterpret_cast<const __m128i*>(page.data() + i));
        const auto f = _mm_loadu_si128(reinterpret_cast<const __m128i*>(fresh.visible.data() + i));
        const auto flags = _mm_or_si128(p, f);
        const auto invalid = _mm_subs_epu8(flags, _mm_set1_epi8(1));
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(invalid, _mm_setzero_si128())) != 0xffff) return {};
        unsigned diff = unsigned(_mm_movemask_epi8(_mm_cmpeq_epi8(p, f))) ^ 0xffffu;
        while (diff) {
            if (!restore(i + unsigned(std::countr_zero(diff)))) return {};
            diff &= diff - 1;
        }
    }
#endif
    for (; i < mesh.leaves; ++i) {
        if ((page[i] | fresh.visible[i]) > 1 || (page[i] != fresh.visible[i] && !restore(i))) return {};
    }
    if (remaining) return {};
    return hidden;
}

bool Select(const Mesh& mesh, const View& view, Policy policy, Cut& cut) {
    cut.count = cut.selected = cut.outside = cut.backface = cut.simplified = cut.occluded = 0;
    if (mesh.contourEye && *mesh.contourEye != view.eye) return false;
    const bool facing = mesh.facingEye.has_value();
    if (facing && (mesh.facing.size() != mesh.leaves || mesh.leaves != mesh.clusters.size() ||
                   policy.currentDepth || policy.maxPixels != 0 || !policy.frustum || !policy.cones ||
                   !FacingView(view))) return false;
    const float motion = facing ? Length(Sub(view.eye, *mesh.facingEye)) + view.pad : 0;
    if (!mesh.original || !mesh.leaves || !(view.projection > 0 && policy.maxPixels >= 0 &&
                                         std::isfinite(policy.maxPixels))) return false;
    cut.changed = cut.visible.size() != mesh.clusters.size();
    cut.visible.resize(mesh.clusters.size());
    cut.refine.resize(mesh.groups.size());
    for (std::size_t i = 0; i < mesh.groups.size(); ++i) {
        const auto& g = mesh.groups[i];
        if (!policy.maxPixels || g.error == FLT_MAX) cut.refine[i] = 1;
        else {
            const float distance = Length(Sub(g.sphere.center, view.eye)) - g.sphere.radius;
            cut.refine[i] = distance <= view.pad || g.error * view.projection > distance * policy.maxPixels;
        }
    }
    // Coarsening a parent is allowed only if every child can coarsen.
    // The builder emits children first, with strictly smaller group IDs.
    if (policy.maxPixels > 0) {
        for (const auto& c : mesh.clusters)
            if (c.refined >= 0 && cut.refine[unsigned(c.refined)]) cut.refine[c.group] = 1;
    }
    // The common exact cut refines every group, so only terminal clusters
    // can contribute. Dispatch once instead of testing policy per cluster.
    if (policy.maxPixels == 0 && policy.frustum && policy.cones && !policy.currentDepth)
        SelectClusters<true>(mesh, view, policy, cut, facing, motion);
    else
        SelectClusters<false>(mesh, view, policy, cut, facing, motion);
    return cut.count > 0 && cut.count <= mesh.original && cut.count % 3 == 0;
}

namespace {
// Keep the original triangle order even if adjacent faces belong to
// different leaves. A full block copies directly. For partial blocks,
// take the lowest remaining bit each time, preserving duplicates.
bool EmitLeaves(const Mesh& mesh, const Cut& cut, std::span<std::uint16_t> output,
                bool omitted, unsigned& used) noexcept {
    if (!mesh.original || mesh.original % 3 || mesh.original / 3 > UINT16_MAX ||
        mesh.indices.size() < mesh.original || cut.visible.size() != mesh.clusters.size()) return false;
    constexpr unsigned block = 3 * LeafMask::width;
    const unsigned wanted = omitted ? 0u : 1u;
    auto cursor = mesh.leafMasks.begin();
    const auto end = mesh.leafMasks.end();
    for (unsigned first = 0; first < mesh.original; first += block) {
        const unsigned count = std::min(block, mesh.original - first);
        const auto full = UINT32_MAX >> (LeafMask::width - count / 3);
        std::uint32_t seen = 0, keep = 0;
        do {
            if (cursor == end) return false;
            const auto mask = *cursor++;
            if (!mask.bits || (seen & mask.bits) || mask.cluster >= cut.visible.size() ||
                cut.visible[mask.cluster] > 1) return false;
            seen |= mask.bits;
            keep |= mask.bits & (0u - unsigned(cut.visible[mask.cluster] == wanted));
        } while (seen < full);
        if (seen != full) return false;
        if (!keep) continue;
        const auto* src = mesh.indices.data() + first;
        if (keep == full) {
            if (count > output.size() - used) return false;
            if (count == block) std::memcpy(output.data() + used, src, block * sizeof(*src));
            else std::memcpy(output.data() + used, src, count * sizeof(*src));
            used += count;
        } else {
            while (keep) {
                if (output.size() - used < 3) return false;
                const auto offset = 3 * std::countr_zero(keep);
                std::memcpy(output.data() + used, src + offset, 3 * sizeof(*src));
                used += 3;
                keep &= keep - 1;
            }
        }
    }
    return cursor == end;
}
} // namespace

bool Emit(const Mesh& mesh, const Cut& cut, std::span<std::uint16_t> output) noexcept {
    if (!cut.count || cut.count % 3 || cut.count > mesh.original || cut.count > output.size()) return false;
    unsigned used = 0;
    if (!EmitLeaves(mesh, cut, output.first(cut.count), false, used)) return false;
    if (cut.simplified) {
        for (std::size_t i = 0; i < mesh.clusters.size(); ++i) {
            const auto& c = mesh.clusters[i];
            if (c.refined < 0 || !cut.visible[i]) continue;
            if (c.count > cut.count - used || c.first < mesh.original || c.first > mesh.indices.size() ||
                c.count > mesh.indices.size() - c.first) return false;
            std::memcpy(output.data() + used, mesh.indices.data() + c.first, c.count * sizeof(std::uint16_t));
            used += c.count;
        }
    }
    return used == cut.count;
}

bool EmitOmitted(const Mesh& mesh, const Cut& cut, std::span<std::uint16_t> output) noexcept {
    if (cut.simplified || cut.occluded || mesh.leaves != mesh.clusters.size() ||
        mesh.indices.size() != mesh.original || cut.count >= mesh.original || cut.count % 3) return false;
    const unsigned expected = mesh.original - cut.count;
    unsigned used = 0;
    return expected <= output.size() && EmitLeaves(mesh, cut, output.first(expected), true, used) && used == expected;
}
} // namespace snan::active
