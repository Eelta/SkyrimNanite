#include "core/StaticMeshCut.h"
#include "core/Quantization.h"
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <cstring>
#include <sstream>
#include <limits>
#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace {
using namespace snan::active;
struct Vertex {
    Point p;
    float w{};
    std::uint16_t u{}, v{};
    std::uint32_t n{0xff800080u};
};
static_assert(sizeof(Vertex) == 24);

struct Scene {
    std::vector<Vertex> vertices;
    std::vector<std::uint16_t> indices;

    void Grid(float left, unsigned extent, bool reverse = false) {
        const unsigned begin = unsigned(vertices.size());
        for (unsigned j = 0; j <= extent; ++j)
            for (unsigned i = 0; i <= extent; ++i)
                vertices.push_back({{left + float(i), 60.f, float(j) - float(extent) * 0.5f}, 0,
                                    snan::FloatToHalf(float(i)), snan::FloatToHalf(float(j))});
        for (unsigned j = 0; j < extent; ++j)
            for (unsigned i = 0; i < extent; ++i) {
                unsigned a = begin + j * (extent + 1) + i, b = a + 1, c = a + extent + 1, d = c + 1;
                for (auto k : {a, b, c, b, d, c}) indices.push_back(std::uint16_t(k));
                if (reverse) {
                    std::swap(indices[indices.size() - 6], indices[indices.size() - 5]);
                    std::swap(indices[indices.size() - 3], indices[indices.size() - 2]);
                }
            }
    }
    Source Data() const {
        return {std::as_bytes(std::span(vertices)), std::as_bytes(std::span(indices)), sizeof(Vertex), 16, 20};
    }
};

View Camera(float y = 0) {
    auto v = Project({1, 0, 0, 0}, {0, 0, 1, 0}, {0, 1, 0, -y}, {0, y, 0}, 1920, 1080, 0.25f);
    REQUIRE(v);
    return *v;
}
} // namespace

TEST_CASE("Guarded frustum tests reject a whole thin box only beyond the jitter margin", "[active-cell]") {
    for (unsigned axis : {0u, 2u}) {
        for (const auto sign : {-1.f, 1.f}) {
            for (float nearest : {59.f, 60.f, 60.5f, 62.f}) {
                CAPTURE(axis, sign, nearest);
                Scene scene;
                scene.Grid(0, 1);
                for (auto& v : scene.vertices) {
                    auto x = v.p[0], z = v.p[2];
                    v.p[axis] = sign * (nearest + x);
                    v.p[2 - axis] = z * 60.f;
                }
                auto m = Build(scene.Data(), false);
                REQUIRE(m);
                REQUIRE(m->leaves == 1);
                const auto& sphere = m->clusters[0].sphere;
                auto v = Camera();
                for (const auto& p : v.sides) {
                    const float s = p[0] * sphere.center[0] + p[1] * sphere.center[1] +
                                    p[2] * sphere.center[2] + p[3];
                    REQUIRE(s >= -sphere.radius - v.pad);
                }
                const bool visible = nearest < 62.f;
                Cut cut;
                CHECK(Select(*m, v, {true, false}, cut) == visible);
                CHECK(AllLeavesVisible(*m, v, false) == visible);
                CHECK(AnyLeafVisible(*m, v, false) == visible);
                CHECK(cut.outside == (visible ? 0u : 1u));
                REQUIRE(Select(*m, v, {}, cut));
                CHECK(cut.count == 6);
            }
        }
    }
}

TEST_CASE("A corner rejection leaves the whole box beyond the padded plane", "[active-cell]") {
    // Compare the fast support test with all eight corners in double
    // precision, including mixed signs and large cancelling terms.
    Mesh mesh;
    mesh.original = 3;
    mesh.leaves = 1;
    mesh.groups.resize(1);
    mesh.clusters.resize(1);
    auto& box = mesh.clusters.front();
    box.count = 3;
    unsigned kept{}, hidden{};
    for (float offset : {0.f, 1000000.f, -1000000.f}) {
        box.low = {offset - 12, 42 - offset, offset - 48};
        box.high = {offset + 30, 52 - offset, offset + 12};
        box.sphere = {{offset + 9, 47 - offset, offset - 18}, 200};
        for (unsigned signs = 0; signs < 8; ++signs) {
            Plane p{1.f / 3, 2.f / 3, 2.f / 3, 0};
            for (unsigned j = 0; j < 3; ++j)
                if (signs & (1u << j)) p[j] = -p[j];
            double maximum = -std::numeric_limits<double>::infinity();
            for (unsigned mask = 0; mask < 8; ++mask) {
                double side = 0;
                for (unsigned j = 0; j < 3; ++j)
                    side += double(p[j]) * ((mask & (1u << j)) ? box.high[j] : box.low[j]);
                maximum = std::max(maximum, side);
            }
            for (float gap : {-16.f, -.375f, -.25f, -.125f, 0.f, 2.f}) {
                CAPTURE(offset, signs, gap);
                p[3] = float(gap - maximum);
                auto v = Camera();
                v.sides.fill({0, -0.f, 0, 1});
                v.sides[signs % 4] = p;
                Cut cut;
                const bool drawn = Select(mesh, v, {true}, cut);
                CHECK(AnyLeafVisible(mesh, v, false) == drawn);
                // These spheres intersect every test plane.
                if (!drawn) {
                    CHECK(maximum + p[3] < -v.pad);
                    ++hidden;
                } else {
                    CHECK(maximum + p[3] > -8);
                    ++kept;
                }
            }
        }
    }
    CHECK(kept >= 48);
    CHECK(hidden >= 24);
}

TEST_CASE("A rounded sphere distance cannot override the guard at large coordinates", "[active-cell]") {
    Mesh mesh;
    mesh.original = 3;
    mesh.leaves = 1;
    mesh.groups.resize(1);
    mesh.clusters.resize(1);
    auto& c = mesh.clusters.front();
    c.count = 3;
    c.low = c.high = c.sphere.center = {-1574715.625f, 2097134.f, -1079228.375f};
    auto view = Camera();
    Plane p{-.401908487f, .0545732975f, .914052129f, 239131.671875f};
    // The dot product can round to -0.265625 with float operations.
    double d = p[3];
    for (unsigned i = 0; i < 3; ++i) d += double(p[i]) * c.low[i];
    REQUIRE(d > -double(view.pad));
    view.sides.fill(p);
    Cut result;
    REQUIRE(Select(mesh, view, {true}, result));
    CHECK(result.outside == 0);
    // Move just one plane at a time. A missing or duplicated column
    // must not turn an outside point into an inside one.
    for (auto& plane : view.sides) {
        plane[3] -= 32;
        CHECK_FALSE(Select(mesh, view, {true}, result));
        CHECK(result.outside == 1);
        CHECK_FALSE(AnyLeafVisible(mesh, view, false));
        plane = p;
        REQUIRE(Select(mesh, view, {true}, result));
        CHECK(result.changed);
    }
}

TEST_CASE("Each omitted leaf needs a current rejection even at the end of a long draw", "[active-cell]") {
    Mesh mesh;
    mesh.groups.resize(1);
    mesh.leaves = 49;
    mesh.original = mesh.leaves * 3;
    mesh.clusters.resize(mesh.leaves);
    for (auto& c : mesh.clusters) {
        c.count = 3;
        c.low = c.high = c.sphere.center = {0, 60, 0};
    }

    // Reject only the last leaf, once per lane. An old omission exactly
    // on the padded plane is no longer safe, even with all other leaves kept.
    auto& last = mesh.clusters.back();
    last.low = last.high = last.sphere.center = {-1, 60, 0};
    Cut cut;
    for (unsigned i = 0; i < 4; ++i) {
        CAPTURE(i);
        auto v = Camera();
        v.sides.fill({0, 1, 0, 0});
        v.sides[i] = {1, 0, 0, 0};
        REQUIRE(Select(mesh, v, {true}, cut));
        REQUIRE(cut.selected == mesh.leaves - 1);
        REQUIRE(cut.visible.back() == 0);
        CHECK_FALSE(AllLeavesVisible(mesh, v, false));
        CHECK(AnyLeafVisible(mesh, v, false));
        auto checked = RecheckOmissions(mesh, v, false, cut.visible, cut.count);
        REQUIRE(checked);
        CHECK(checked->outside == 1);
        CHECK(checked->backface == 0);
        auto corrupt = cut.visible;
        corrupt.back() = 2;
        CHECK_FALSE(RecheckOmissions(mesh, v, false, corrupt, cut.count));

        v.sides[i][3] = 1 - v.pad;
        CHECK(AllLeavesVisible(mesh, v, false));
        CHECK_FALSE(RecheckOmissions(mesh, v, false, cut.visible, cut.count));
        REQUIRE(Select(mesh, v, {true}, cut));
        CHECK(cut.count == mesh.original);
    }
}

TEST_CASE("Reusing a hidden boxed leaf requires testing the current side planes", "[active-cell]") {
    Scene scene;
    // Fine clustering separates the two windings. The first quad stays
    // on screen, the second one just misses the guarded right edge.
    scene.Grid(-1, 1);
    scene.Grid(62, 1, true);
    for (auto& v : scene.vertices) v.p[2] *= 60.f;
    auto source = scene.Data();
    source.fine = true;
    auto mesh = Build(source, false);
    REQUIRE(mesh);
    REQUIRE(mesh->leaves == 2);
    const auto view = Camera();
    Cut cut;
    REQUIRE(Select(*mesh, view, {true}, cut));
    REQUIRE(cut.count == 6);
    REQUIRE(cut.outside == 1);
    const auto previous = cut.visible;
    const auto verified = RecheckOmissions(*mesh, view, false, previous, cut.count);
    REQUIRE(verified);
    CHECK(verified->outside == 1);
    const auto wider = Camera(-3);
    CHECK_FALSE(RecheckOmissions(*mesh, wider, false, previous, cut.count));
    REQUIRE(Select(*mesh, wider, {true}, cut));
    CHECK(cut.count == mesh->original);
    CHECK(cut.changed);
}

TEST_CASE("Static meshlets preserve native order, winding and duplicate faces", "[active-cell]") {
    Scene scene;
    scene.Grid(-8, 16);
    scene.indices.insert(scene.indices.end(), {0, 1, 17, 1, 17, 0, 17, 1, 0});
    auto m = Build(scene.Data(), false);
    REQUIRE(m);
    REQUIRE(m->leaves > 1);
    CHECK(m->Bytes() >= sizeof(Mesh) + scene.indices.size() * 2);
    Cut c;
    REQUIRE(Select(*m, Camera(), {}, c));
    CHECK(c.changed);
    CHECK(c.count == scene.indices.size());
    CHECK(c.selected == m->leaves);
    CHECK_FALSE(c.simplified);
    std::vector<std::uint16_t> out(c.count, UINT16_MAX);
    CHECK_FALSE(Emit(*m, c, std::span(out).subspan(1)));
    CHECK(std::ranges::all_of(out, [](auto i) { return i == UINT16_MAX; }));
    REQUIRE(Emit(*m, c, out));
    CHECK(out == scene.indices);
    CHECK(Select(*m, Camera(), {}, c));
    CHECK_FALSE(c.changed);
}

TEST_CASE("Leaf masks preserve both sides of every block boundary", "[active-cell]") {
    const std::uint16_t front[]{0, 1, 2}, back[]{0, 2, 1};
    for (unsigned count = 1; count <= 97; ++count) {
        CAPTURE(count);
        Scene scene;
        scene.vertices = {{{-1, 60, -1}}, {{1, 60, -1}}, {{0, 60, 1}}};
        std::vector<std::uint16_t> keep, omit;
        for (unsigned i = 0; i < count; ++i) {
            // Interleave leaves and repeat triangles with cyclic index
            // rotations. Include a full hidden block and a full kept one.
            const bool hidden = i < 32 ? (i % 5 == 1 || i == 31) : i < 64;
            for (unsigned j = 0; j < 3; ++j) {
                const auto ix = (hidden ? back : front)[(i + j) % 3];
                scene.indices.push_back(ix);
                (hidden ? omit : keep).push_back(ix);
            }
        }
        auto source = scene.Data();
        source.fine = true;
        auto m = Build(source, false);
        REQUIRE(m);
        Cut cut;
        REQUIRE(Select(*m, Camera(), {true, true}, cut));
        REQUIRE(cut.count == keep.size());
        std::vector<std::uint16_t> dst(scene.indices.size() + 2, UINT16_MAX);
        auto verify = [&](const auto& expected, auto emit) {
            if (expected.empty()) {
                CHECK_FALSE(emit(*m, cut, dst));
                return;
            }
            std::ranges::fill(dst, UINT16_MAX);
            auto output = std::span(dst).subspan(1, expected.size());
            CHECK_FALSE(emit(*m, cut, output.subspan(1)));
            CHECK(std::ranges::all_of(dst, [](auto n) { return n == UINT16_MAX; }));
            REQUIRE(emit(*m, cut, output));
            CHECK(std::ranges::equal(output, expected));
            CHECK(dst.front() == UINT16_MAX);
            CHECK(dst[1 + expected.size()] == UINT16_MAX);
        };
        verify(keep, Emit);
        verify(omit, EmitOmitted);
        std::ranges::fill(cut.visible, std::uint8_t{0});
        cut.count = 0;
        verify(scene.indices, EmitOmitted);
    }
}

TEST_CASE("Repeated triangles pair with the earliest remaining leaf up to the source limit", "[active-cell]") {
    Scene scene;
    scene.vertices = {{{-1, 60, -1}}, {{1, 60, -1}}, {{0, 60, 1}}};
    scene.indices.reserve(3u * (UINT16_MAX + 1u));
    const auto seed = Project({1, 0, 0, 0}, {0, 0, 1, 0}, {0, 1, 0, 0},
                              {}, 1920, 1080, 1, {0, 0, 0, 15});
    REQUIRE(seed);
    // All triples are the same oriented key. Their exact rotations must
    // still come from the original positions, even across leaf boundaries.
    for (unsigned i = 0; i < UINT16_MAX; ++i)
        for (unsigned j = 0; j < 3; ++j) scene.indices.push_back(std::uint16_t((i + j) % 3));
    const auto mesh = BuildFacing(scene.Data(), *seed);
    REQUIRE(mesh);
    REQUIRE(mesh->leaves > 1);
    Cut cut;
    std::vector<std::uint16_t> keep, omit;
    std::size_t cursor = 0;
    for (const auto& leaf : mesh->clusters) {
        REQUIRE(leaf.count <= scene.indices.size() - cursor);
        cut.visible.push_back(std::uint8_t(cut.visible.size() % 2));
        auto& dest = cut.visible.back() ? keep : omit;
        const auto indices = std::span(scene.indices).subspan(cursor, leaf.count);
        dest.insert(dest.end(), indices.begin(), indices.end());
        cursor += leaf.count;
    }
    REQUIRE(cursor == scene.indices.size());
    cut.count = unsigned(keep.size());
    std::vector<std::uint16_t> output(cursor);
    REQUIRE(Emit(*mesh, cut, std::span(output).first(cut.count)));
    REQUIRE(EmitOmitted(*mesh, cut, std::span(output).subspan(cut.count)));
    CHECK(std::ranges::equal(std::span(output).first(cut.count), keep));
    CHECK(std::ranges::equal(std::span(output).subspan(cut.count), omit));
    scene.indices.insert(scene.indices.end(), {0, 1, 2});
    CHECK_FALSE(BuildFacing(scene.Data(), *seed));
}

TEST_CASE("A maximum-size native mesh can assign every triangle to a different leaf", "[active-cell]") {
    Mesh mesh;
    mesh.leaves = UINT16_MAX;
    mesh.original = mesh.leaves * 3;
    mesh.clusters.resize(mesh.leaves);
    Cut cut;
    cut.visible.resize(mesh.leaves);
    std::vector<std::uint16_t> keep, omit;
    for (unsigned i = 0; i < mesh.leaves; ++i) {
        mesh.clusters[i].count = 3;
        cut.visible[i] = (i % 7 < 2 || i % 13 == 0);
        for (auto j : {i, (i + 1) % mesh.leaves, (i + 2) % mesh.leaves}) {
            mesh.indices.push_back(std::uint16_t(j));
            (cut.visible[i] ? keep : omit).push_back(std::uint16_t(j));
        }
    }
    // Supply each block in the opposite order to the index stream.
    for (unsigned first = 0; first < mesh.leaves; first += LeafMask::width) {
        auto n = std::min(LeafMask::width, mesh.leaves - first);
        while (n) {
            --n;
            mesh.leafMasks.push_back({first + n, std::uint32_t{1} << n});
        }
    }
    cut.count = unsigned(keep.size());
    std::vector<std::uint16_t> result(mesh.original);
    REQUIRE(Emit(mesh, cut, std::span(result).first(cut.count)));
    REQUIRE(EmitOmitted(mesh, cut, std::span(result).subspan(cut.count)));
    CHECK(std::ranges::equal(std::span(result).first(cut.count), keep));
    CHECK(std::ranges::equal(std::span(result).subspan(cut.count), omit));
}

TEST_CASE("Broken leaf coverage cannot produce a cut or an audit list", "[active-cell]") {
    Scene scene;
    scene.Grid(-1, 1);
    auto source = scene.Data();
    source.fine = true;
    auto mesh = Build(source, false);
    REQUIRE(mesh);
    Cut cut;
    REQUIRE(Select(*mesh, Camera(), {}, cut));
    REQUIRE(mesh->leafMasks.size() == 1);
    auto& masks = mesh->leafMasks;
    REQUIRE(masks[0].bits == 3);
    SECTION("missing triangle") { masks[0].bits = 1; }
    SECTION("overlapping assignments") { masks[0].bits = 1; masks.push_back({0, 3}); }
    SECTION("past the last triangle") { masks[0].bits = 7; }
    SECTION("invalid leaf") { masks[0].cluster = mesh->leaves; }
    SECTION("extra mask") { masks.push_back({0, 1}); }
    SECTION("invalid visibility") { cut.visible[0] = 2; }
    SECTION("truncated source") { mesh->indices.pop_back(); }
    SECTION("missing map") { masks.clear(); }
    std::vector<std::uint16_t> output(mesh->original);
    CHECK_FALSE(Emit(*mesh, cut, output));
    cut.count = 0;
    if (cut.visible[0] != 2) cut.visible[0] = 0;
    CHECK_FALSE(EmitOmitted(*mesh, cut, output));
}

TEST_CASE("Static cut rejects truncated and unsupported native inputs", "[active-cell]") {
    Scene scene;
    scene.Grid(0, 2);
    auto s = scene.Data();
    SECTION("odd stride") { s.stride = 7; }
    SECTION("incomplete buffer") { s.vertices = s.vertices.subspan(1); }
    SECTION("no vertex data") { s.vertices = {}; }
    SECTION("no indices") { s.indices = {}; }
    SECTION("partial triangle") { s.indices = s.indices.subspan(2); }
    SECTION("out of range") { scene.indices[0] = 65535; }
    SECTION("bad position") { scene.vertices[0].p[0] = std::numeric_limits<float>::quiet_NaN(); }
    CHECK_FALSE(Build(s, false));
    CHECK_FALSE(Build(s, true));
}

TEST_CASE("Filtered forecasts preserve every qualifying partial and empty selection", "[active-cell]") {
    Scene scene;
    scene.Grid(-10, 18);
    scene.Grid(20, 20, true);
    scene.Grid(150, 14);
    for (bool fine : {false, true}) {
        auto source = scene.Data();
        source.fine = fine;
        const auto mesh = Build(source, false);
        REQUIRE(mesh);
        CHECK_FALSE(BelowCutThreshold({}, Camera(), true, 3));
        CHECK_FALSE(BelowCutThreshold(*mesh, {}, true, 3));
        CHECK_FALSE(BelowCutThreshold(*mesh, Camera(), true, 0));
        CHECK_FALSE(BelowCutThreshold(*mesh, Camera(), true, mesh->original));
        for (bool cones : {false, true}) {
            Cut cut;
            for (int i = -24; i <= 24; ++i) {
                const auto view = Project({1.f, float(i) / 8.f, 0, 0}, {0, 0, 1, 0}, {0, 1, 0, 0},
                                          {}, 1920, 1080, .25f);
                REQUIRE(view);
                Select(*mesh, *view, {true, cones}, cut);
                const unsigned removed = mesh->original - cut.count;
                for (unsigned limit : {3u, 3072u, removed, removed + 3, mesh->original - 3}) {
                    CAPTURE(fine, cones, i, limit, removed);
                    CHECK(BelowCutThreshold(*mesh, *view, cones, limit) ==
                          (limit < mesh->original && removed < limit));
                }
            }
        }
    }
}

TEST_CASE("Jitter revalidation requires every omitted leaf to pass the new view", "[active-cell]") {
    Scene scene;
    scene.Grid(-10, 18);
    scene.Grid(20, 20, true);
    scene.Grid(150, 14);
    const auto mesh = Build(scene.Data(), false);
    REQUIRE(mesh);
    Cut original;
    REQUIRE(Select(*mesh, Camera(), {true, true}, original));
    REQUIRE(original.outside > 0);
    REQUIRE(original.backface > 0);
    REQUIRE_FALSE(AllLeavesVisible(*mesh, Camera(), true));
    CHECK(AnyLeafVisible(*mesh, Camera(), true));
    CHECK_FALSE(AnyLeafVisible({}, Camera(), true));
    CHECK_FALSE(AnyLeafVisible(*mesh, {}, true));
    CHECK_FALSE(RecheckOmissions(*mesh, Camera(), false, original.visible, original.count));
    CHECK_FALSE(RecheckOmissions(*mesh, Camera(), true, original.visible, original.count - 3));
    CHECK_FALSE(RecheckOmissions(*mesh, Camera(), true, {}, original.count));
    auto corrupted = original.visible;
    corrupted.front() = 2;
    CHECK_FALSE(RecheckOmissions(*mesh, Camera(), true, corrupted, original.count));
    const auto distant = Camera(-100000);
    CHECK(AllLeavesVisible(*mesh, distant, true));
    CHECK_FALSE(RecheckOmissions(*mesh, distant, true, original.visible, original.count));

    unsigned valid = 0, changed = 0;
    for (int i = -24; i <= 24; ++i) {
        // Centered, subpixel-jittered and wide-angle views. The shortcut
        // may draw extra triangles but must never miss a freshly visible one.
        const auto v = Project({1.f, float(i) / 8.f, 0, 0}, {0, 0, 1, 0}, {0, 1, 0, 0},
                               {}, 1920, 1080, .25f);
        REQUIRE(v);
        Cut fresh;
        Select(*mesh, *v, {true, true}, fresh);
        const auto result = RecheckOmissions(*mesh, *v, true, original.visible, original.count);
        bool safe = true;
        for (unsigned j = 0; j < mesh->leaves; ++j)
            if (fresh.visible[j] && !original.visible[j]) safe = false;
        CHECK(bool(result) == safe);
        CHECK(AllLeavesVisible(*mesh, *v, true) == (fresh.count == mesh->original));
        CHECK(AnyLeafVisible(*mesh, *v, true) == (fresh.count != 0));
        if (result) {
            ++valid;
            CHECK(result->outside + result->backface == mesh->leaves - original.selected);
        } else ++changed;
    }
    CHECK(valid > 0);
    CHECK(changed > 0);
}

TEST_CASE("Conservative cuts remove wholly invisible clusters, never an uncertain edge", "[active-cell]") {
    Scene scene;
    scene.Grid(-4, 8);
    scene.Grid(200, 12);
    // Leave enough reversed faces to form a complete meshlet even when
    // meshoptimizer packs both boundary clusters with adjacent front faces.
    scene.Grid(10, 24, true);
    auto m = Build(scene.Data(), false);
    REQUIRE(m);
    Cut c;
    auto camera = Camera();
    REQUIRE(Select(*m, camera, {true, true}, c));
    std::ostringstream diagnostics;
    for (const auto& cluster : m->clusters)
        diagnostics << " x=" << cluster.sphere.center[0] << " r=" << cluster.sphere.radius
                    << " axisY=" << cluster.axis[1] << " cutoff=" << cluster.cutoff
                    << " h=" << cluster.altitude << '\n';
    INFO(diagnostics.str());
    CHECK(c.outside > 0);
    CHECK(c.backface > 0);
    CHECK(c.count < scene.indices.size());
    std::vector<std::uint16_t> out(c.count);
    REQUIRE(Emit(*m, c, out));
    REQUIRE(out.size() >= 8u * 8u * 6u);
    CHECK(std::equal(out.begin(), out.begin() + 8 * 8 * 6, scene.indices.begin()));
    auto tiny = Camera(-100000);
    REQUIRE(Select(*m, tiny, {true, true}, c));
    CHECK(c.backface == 0);
    CHECK(c.count == scene.indices.size());
    Scene border;
    border.Grid(59.99f, 1);
    auto near = Build(border.Data(), false);
    REQUIRE(near);
    REQUIRE(Select(*near, camera, {true, true}, c));
    CHECK(c.count == 6);
    CHECK_FALSE(Select(*near, View{}, {}, c));
}

TEST_CASE("Projection rejects mismatched origins and unsupported direction conventions", "[active-cell]") {
    const Plane x{1, 0, 0, 0}, y{0, 0, 1, 0}, w{0, 1, 0, 0};
    CHECK_FALSE(Project(x, y, w, {0, 2, 0}, 100, 100, .5f));
    CHECK_FALSE(Project(x, y, {}, {}, 100, 100, .5f));
    CHECK_FALSE(Project(y, x, w, {}, 100, 100, .5f));
    CHECK_FALSE(Project(x, y, w, {}, 0, 100, .5f));
    CHECK_FALSE(Project(x, y, w, {}, 100, 100, -1.f));
    CHECK_FALSE(Project(x, y, w, {}, 100, std::numeric_limits<float>::infinity(), .5f));
    for (float invalid : {std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()}) {
        for (unsigned row = 0; row < 4; ++row) {
            for (unsigned column = 0; column < 4; ++column) {
                CAPTURE(row, column);
                std::array rows{x, y, w, Plane{0, 0, 0, 15}};
                rows[row][column] = invalid;
                CHECK_FALSE(Project(rows[0], rows[1], rows[2], {}, 100, 100, .5f, rows[3]));
            }
        }
    }
}

TEST_CASE("A projected eye must fit the model-space guard even at wide FOV", "[active-cell]") {
    const Plane y{0, 0, 1.25f, 0}, w{0, 1, 0, 0}, z{0, -1.e-5f, 0, 5};
    for (float sign : {-1.f, 1.f}) {
        // A residual of 0.875 on the first row moves the optical center
        // 3.5 units. A triangle at X = 2.2 can change sides in that gap.
        Plane x{.25f, 0, 0, -.875f * sign};
        CHECK_FALSE(Project(x, y, w, {}, 3413, 960, 1, z));
        CHECK(Project(x, y, w, {3.5f * sign, 0, 0}, 3413, 960, 1, z));
        x[3] = .125f * sign;
        CHECK(Project(x, y, w, {}, 3413, 960, 1, z));
    }
    // All three individual residuals fall below the tolerance.
    CHECK_FALSE(Project({.25f, 0, 0, -.2f}, {0, 0, 1, -.8f}, w, {}, 3413, 960, 1, z));
}

TEST_CASE("Thin transformed faces survive large coordinate cancellation", "[active-cell]") {
    const auto v = Project({.24546656f, 0, .350614011f, -27563.7734f},
                           {-1.24517119f, 0, .871750414f, -554938.312f}, {0, 1, 0, -262144},
                           {-262144, 262144, 262144}, 3413, 960, 1, {0, -1.e-5f, 0, 7.62143993f});
    REQUIRE(v);
    Scene scene;
    scene.indices = {0, 1, 2};
    SECTION("collinear input cannot use a zero sphere at the origin") {
        scene.vertices = {{{-262140.719f, 262159.031f, 262143.547f}},
                          {{-262140.719f, 262159.031f, 262143.797f}},
                          {{-262140.719f, 262159.031f, 262143.531f}}};
    }
    SECTION("division can reverse a thin back face") {
        scene.vertices = {{{-262137.234f, 262155.625f, 262142.422f}},
                          {{-262137.234f, 262155.625f, 262142.594f}},
                          {{-262137.219f, 262155.625f, 262142.406f}}};
    }
    for (unsigned mode = 0; mode < 3; ++mode) {
        auto src = scene.Data();
        src.fine = mode == 1;
        auto mesh = mode == 2 ? BuildFacing(src, *v) : Build(src, false);
        REQUIRE(mesh);
        Cut cut;
        REQUIRE(Select(*mesh, *v, {true, true}, cut));
        CHECK(cut.count == 3);
        CHECK(cut.outside == 0);
        CHECK(cut.backface == 0);
        if (mode != 2) {
            CHECK(AnyLeafVisible(*mesh, *v, true));
            CHECK(AllLeavesVisible(*mesh, *v, true));
        }
    }
}

TEST_CASE("Near and far depth intersections keep ordinary cone leaves", "[active-cell]") {
    Scene scene;
    scene.Grid(-2, 4, true);
    auto mesh = Build(scene.Data(), false);
    REQUIRE(mesh);
    const auto make = [](Plane z) {
        const auto v = Project({1, 0, 0, 0}, {0, 0, 1, 0}, {0, 1, 0, 0}, {}, 1920, 1080, 1, z);
        REQUIRE(v);
        return *v;
    };
    Cut cut;
    CHECK_FALSE(Select(*mesh, make({0, 0, 0, 5}), {true, true}, cut));
    CHECK(cut.backface == mesh->leaves);
    for (const Plane z : {Plane{0, 0, 0, 59}, Plane{0, -.1f, 0, 6.01f}}) {
        const auto v = make(z);
        CHECK(Select(*mesh, v, {true, true}, cut));
        CHECK(cut.backface == 0);
        CHECK(cut.count == mesh->original);
        CHECK(AllLeavesVisible(*mesh, v, true));
    }
}

TEST_CASE("Fine visibility partitions are reversible and reject only back faces", "[active-cell]") {
    Scene scene;
    scene.Grid(-8, 16);
    scene.Grid(-8, 16, true);
    auto source = scene.Data();
    source.fine = true;
    auto mesh = Build(source, false);
    REQUIRE(mesh);
    Cut cut;
    std::vector<std::uint16_t> result(scene.indices.size());
    REQUIRE(Select(*mesh, Camera(), {}, cut));
    REQUIRE(Emit(*mesh, cut, result));
    REQUIRE(result == scene.indices);
    REQUIRE(Select(*mesh, Camera(), {true, true}, cut));
    REQUIRE(cut.backface > 0);
    CHECK(cut.count * 2 == scene.indices.size());
    REQUIRE(Emit(*mesh, cut, result));
    CHECK(std::equal(result.begin(), result.begin() + cut.count, scene.indices.begin()));
}

TEST_CASE("Facing leaves preserve the original stream and recheck the viewing direction", "[active-cell]") {
    Scene scene;
    scene.Grid(-5, 10);
    auto front = scene.indices;
    const auto seed = Project({1, 0, 0, 0}, {0, 0, 1, 0}, {0, 1, 0, 0},
                              {}, 1920, 1080, 1, {0, 0, 0, 15});
    REQUIRE(seed);
    // Interleave repeated and opposite-winding faces across the window boundary.
    scene.indices.clear();
    std::vector<std::uint16_t> expected;
    for (std::size_t i = 0; i < front.size(); i += 3) {
        const auto a = front[i], b = front[i + 1], c = front[i + 2];
        scene.indices.insert(scene.indices.end(), {a, b, c, b, a, c, a, b, c});
        expected.insert(expected.end(), {a, b, c, a, b, c});
    }
    // Degenerate triangles are retained.
    scene.indices.insert(scene.indices.end(), {0, 0, 1});
    expected.insert(expected.end(), {0, 0, 1});
    auto mesh = BuildFacing(scene.Data(), *seed);
    REQUIRE(mesh);
    REQUIRE(mesh->facingEye == seed->eye);
    REQUIRE(mesh->facing.size() == mesh->leaves);
    REQUIRE(mesh->leaves == mesh->clusters.size());
    CHECK(mesh->indices == scene.indices);
    CHECK(mesh->Bytes() >= mesh->indices.size() * 2 + mesh->facing.size() * sizeof(FacingBound));
    std::vector<std::uint16_t> emitted(scene.indices.size());
    Cut cut;
    const Policy policy{true, true};
    REQUIRE(Select(*mesh, *seed, policy, cut));
    CHECK(cut.backface > 0);
    CHECK(cut.simplified == 0);
    REQUIRE(Emit(*mesh, cut, emitted));
    REQUIRE(cut.count == expected.size());
    CHECK(std::equal(expected.begin(), expected.end(), emitted.begin()));
    // Horizontal jitter changes the sides but cannot change the face order.
    auto jitter = Project({1, .0005f, 0, 0}, seed->y, seed->forward, {}, 1920, 1080, 1, seed->z);
    REQUIRE(jitter);
    REQUIRE(Select(*mesh, *jitter, policy, cut));
    CHECK_FALSE(cut.changed);
    CHECK(cut.count == expected.size());
    // A 180-degree turn from behind the shape makes the dropped faces visible.
    auto reverse = Project({-1, 0, 0, 0}, seed->y, {0, -1, 0, 120},
                           {0, 120, 0}, 1920, 1080, 1, seed->z);
    REQUIRE(reverse);
    REQUIRE(Select(*mesh, *reverse, policy, cut));
    CHECK(cut.changed);
    CHECK(cut.backface == 0);
    REQUIRE(cut.count == mesh->original);
    REQUIRE(Emit(*mesh, cut, emitted));
    CHECK(emitted == scene.indices);
    // Rotation alone can invalidate the side-plane classification.
    auto away = Project({0, -1, 0, 0}, seed->y, {1, 0, 0, 0}, {}, 1920, 1080, 1, seed->z);
    REQUIRE(away);
    CHECK_FALSE(Select(*mesh, *away, policy, cut));
    CHECK(cut.outside == mesh->leaves);
    CHECK_FALSE(Emit(*mesh, cut, emitted));
    REQUIRE(Select(*mesh, *seed, policy, cut));
    CHECK(cut.count == expected.size());
    CHECK_FALSE(Select(*mesh, *seed, {true, false}, cut));
    CHECK_FALSE(Select(*mesh, *seed, {false, true}, cut));
    CHECK_FALSE(Select(*mesh, *seed, {true, true, 1}, cut));
    DepthPyramid depth;
    CHECK_FALSE(Select(*mesh, *seed, {true, true, 0, &depth}, cut));
    auto bad = *seed;
    bad.z.fill(0);
    CHECK_FALSE(Select(*mesh, bad, policy, cut));
    CHECK_FALSE(BuildFacing(scene.Data(), bad));
    bad = *seed;
    bad.eye[0] = 3;
    CHECK_FALSE(Select(*mesh, bad, policy, cut));
    bad = *seed;
    bad.sides[2][1] = std::numeric_limits<float>::quiet_NaN();
    CHECK_FALSE(Select(*mesh, bad, policy, cut));
    CHECK_FALSE(BuildFacing(scene.Data(), bad));
    auto source = scene.Data();
    source.fine = true;
    CHECK_FALSE(BuildFacing(source, *seed));
    source.fine = false;
    source.contourEye = seed->eye;
    CHECK_FALSE(BuildFacing(source, *seed));
    scene.indices.back() = 0xffff;
    CHECK_FALSE(BuildFacing(scene.Data(), *seed));
    mesh->facing.pop_back();
    CHECK_FALSE(Select(*mesh, *seed, policy, cut));
}

TEST_CASE("The paired facing test keeps thin, grazing and depth-clipped triangles", "[active-cell]") {
    const auto camera = [](float z) {
        const auto v = Project({1, 0, 0, 0}, {0, 0, 1, 0}, {0, 1, 0, 0}, {}, 1920, 1080, 1, {0, 0, 0, z});
        REQUIRE(v);
        return *v;
    };
    Scene scene;
    scene.vertices = {{{-1, 60, 0}}, {{1, 60, 0}}, {{0, 60, 1}}};
    scene.indices = {0, 2, 1, 0, 1, 2};
    auto kept = [&](const View& view) {
        const auto m = BuildFacing(scene.Data(), camera(15));
        REQUIRE(m);
        Cut cut;
        REQUIRE(Select(*m, view, {true, true}, cut));
        return cut.count;
    };
    CHECK(kept(camera(15)) == 3);
    CHECK(kept(camera(59.5f)) == 6);
    auto far = Project({1, 0, 0, 0}, {0, 0, 1, 0}, {0, 1, 0, 0}, {}, 1920, 1080, 1, {0, -.25f, 0, 15});
    REQUIRE(far);
    CHECK(kept(*far) == 6);
    scene.vertices[2].p[2] = .0001f;
    CHECK(kept(camera(15)) == 6);
    scene.vertices[2].p = {0, 80, .1f};
    CHECK(kept(camera(15)) == 6);
    for (auto& a : scene.vertices) a.p[1] = 16;
    CHECK(kept(camera(15)) == 6);
}

TEST_CASE("CS mirrors the world viewport in both paired depth and current occlusion", "[active-cell]") {
    constexpr float m = .9999979734420776f;
    constexpr float a = -4.244e-5f;
    // W = y + 40. Model scale two puts the eye 80 game units from y=0.
    const auto camera = Project({1, 0, 0, 0}, {0, 0, 1, 0}, {0, 1, 0, 40},
                                {0, -40, 0}, 32, 32, .5f, {0, a, 0, 7.5f + 40 * a}, m);
    REQUIRE(camera);
    const auto depth = ReversedProjection(*camera);
    REQUIRE(depth);
    CHECK(std::abs(depth->scale - (double(m) * a + (1. - m))) < 1e-11);
    CHECK(std::abs(depth->offset - double(m) * 15.) < 2.e-6);
    CHECK(camera->DeviceDepth(0) == 1.f - m);
    CHECK(camera->DeviceDepth(1) == 1.f);
    auto plain = *camera;
    plain.maxDepth = 1;
    REQUIRE(ReversedProjection(plain));
    CHECK(ReversedProjection(plain)->scale == a);
    CHECK(plain.DeviceDepth(.25f) == .25f);
    for (const float invalid : {0.f, .5f, 1.01f, std::numeric_limits<float>::quiet_NaN()}) {
        auto bad = *camera;
        bad.maxDepth = invalid;
        CHECK_FALSE(ReversedProjection(bad));
    }
    auto tilted = *camera;
    tilted.z[0] = .002f;
    CHECK_FALSE(ReversedProjection(tilted));
    auto forward = *camera;
    forward.z[1] = 1.001f;
    CHECK_FALSE(ReversedProjection(forward));
    auto zero = *camera;
    zero.z[3] = 40.f * a;
    CHECK_FALSE(ReversedProjection(zero));

    // With a far surface the old missing bias exceeded the guard depth.
    // A passing triangle at exactly this depth must never be discarded.
    struct Pixel { float z; std::uint32_t unused; };
    const float tie = (1.f - m) + (a + 15.f / 4096) * m;
    std::vector<Pixel> pixels(32 * 32, {tie, 0});
    DepthPyramid pyramid;
    REQUIRE(pyramid.Build(std::as_bytes(std::span(pixels)), 32, 32));
    Meshlet box;
    box.low = {-4, 2008, -4};
    box.high = {4, 2008, 4};
    CHECK_FALSE(pyramid.Occluded(box, *camera));
    for (auto& p : pixels) p.z += 1e-5f;
    REQUIRE(pyramid.Build(std::as_bytes(std::span(pixels)), 32, 32));
    CHECK(pyramid.Occluded(box, *camera));
}

TEST_CASE("Depth rejection accounts for cancellation in projected position and W", "[active-cell]") {
    constexpr unsigned width = 3413, height = 96;
    constexpr float m = .999998f;
    struct Pixel { float z; unsigned stencil; };
    std::vector<Pixel> pixels(width * height);
    DepthPyramid pyramid;
    auto load = [&](float depth, unsigned columns) {
        for (unsigned y = 0; y < height; ++y)
            for (unsigned x = 0; x < width; ++x)
                pixels[y * width + x] = {x < columns ? depth : 0.f, 113};
        REQUIRE(pyramid.Build(std::as_bytes(std::span(pixels)), width, height));
    };

    // W is 95.75 on the near edge. Dividing the two coefficients by
    // five before the dot product rounded W to 19.1875, instead of 19.15.
    // An unrelated visible triangle keeps a partial cut submittable.
    const auto v = Project({.00004f, .00003f, 0, 0}, {0, 0, 5, 0}, {-3, 4, 0, 0},
                           {}, width, height, .01f, {0, 0, 0, 50}, m);
    REQUIRE(v);
    Scene pair;
    pair.vertices = {{{1000000, 750023.9375f, -4}}, {{1000000, 750023.9375f, 4}}, {{1000000, 750024.9375f, 0}},
                     {{-500000, -374981.25f, -3}}, {{-500002, -374981.25f, 0}}, {{-500000, -374981.25f, 3}}};
    pair.indices = {0, 1, 2, 3, 4, 5};
    auto source = pair.Data();
    source.fine = true;
    auto mesh = Build(source, false);
    REQUIRE(mesh);
    REQUIRE(mesh->leaves == 2);
    Cut cut;
    const Policy policy{true, false, 0, &pyramid};
    load(.5214f, width);
    REQUIRE(Select(*mesh, *v, policy, cut));
    CHECK(cut.count == 6);
    CHECK(cut.occluded == 0);
    load(.61f, width);
    REQUIRE(Select(*mesh, *v, policy, cut));
    CHECK(cut.count == 3);
    CHECK(cut.occluded == 1);

    // The unnormalized X row projects the right edge to pixel 1322.
    // The old projected rectangle and four-pixel guard stopped at 1311.
    const auto side = Project({3, 0, 4, 0}, {-4e-6f, 0, 3e-6f, 0}, {0, 5, 0, 0},
                              {}, width, height, .01f, {0, 0, 0, 5}, m);
    REQUIRE(side);
    Meshlet edge;
    edge.low = {999999.9375f, 3.875f, -750001.125f};
    edge.high = {1000000, 4, -750001.125f};
    load(.51f, 1312);
    CHECK_FALSE(pyramid.Occluded(edge, *side));
    load(.51f, width);
    CHECK(pyramid.Occluded(edge, *side));
    std::swap(edge.low, edge.high);
    CHECK_FALSE(pyramid.Occluded(edge, *side));
}

#if defined(_M_X64) || defined(__SSE2__)
TEST_CASE("Depth validation rejects malformed D32 before the calling FP mode can change it", "[active-cell]") {
    // Five columns cover all four SIMD lanes and the scalar tail. The high
    // word of every pixel is deliberately a signaling NaN.
    constexpr unsigned width = 5;
    std::array<std::uint32_t, width * 2> row{};
    row.fill(0x7f800001u);
    for (unsigned x = 0; x < width; ++x) row[2 * x] = 0x3f000000u;
    DepthPyramid depth;
    const auto read = [&] { return depth.Build(std::as_bytes(std::span(row)), width, 1); };
    struct RestoreMode {
        unsigned before{_mm_getcsr()};
        ~RestoreMode() { _mm_setcsr(before); }
    };
    for (unsigned mode : {0u, 0x40u, 0x8000u, 0x8040u}) {
        for (unsigned x = 0; x < width; ++x) {
            for (auto bits : {0x00000000u, 0x80000000u, 1u, 0x007fffffu, 0x00800000u, 0x3f800000u,
                              0x80000001u, 0x807fffffu, 0x3f800001u, 0x7f800000u,
                              0x7fc00001u, 0x7f800001u, 0xff800001u}) {
                row[2 * x] = bits;
                bool accepted{};
                unsigned status{};
                {
                    RestoreMode original;
                    // Mask exceptions. Vary DAZ and FTZ independently and keep
                    // both mode changes and sticky flags local to this read.
                    _mm_setcsr(((original.before | 0x1f80u) & ~0x807fu) | mode);
                    accepted = read();
                    status = _mm_getcsr();
                }
                CAPTURE(mode, x, bits);
                CHECK(accepted == (bits == 0x80000000u || bits <= 0x3f800000u));
                CHECK((status & 0x3fu) == 0);
            }
            row[2 * x] = 0x3f000000u;
        }
    }
}
#endif

TEST_CASE("Pitched D32S8 rows reject malformed inputs and never hide a hole", "[active-cell]") {
    constexpr unsigned width = 33, height = 17;
    constexpr std::size_t row = width * 8, pitch = row + 13;
    auto view = Project({1, 0, 0, 0}, {0, 0, 1, 0}, {0, 1, 0, 0}, {}, width, height, .01f, {0, 0, 0, 10});
    REQUIRE(view);
    Meshlet box;
    box.low = {-4, 20, -4};
    box.high = {4, 40, 4};
    // The row alignment varies. Stencil, unused bits and padding would be
    // invalid depths if the reader used any of them as a depth sample.
    std::vector<std::byte> data((height - 1) * pitch + row + 1, std::byte{0xff});
    auto source = std::span(data).subspan(1);
    auto put = [&](unsigned x, unsigned y, float z) { std::memcpy(source.data() + y * pitch + x * 8, &z, 4); };
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width; ++x) put(x, y, .75f);
    DepthPyramid pyramid;
    auto reset = [&] {
        REQUIRE(pyramid.BuildPitched(source, width, height, pitch));
        REQUIRE(pyramid.Occluded(box, *view));
    };
    for (unsigned x : {12u, 13u, 14u, 15u, 16u, 17u, 18u, 19u}) {
        CAPTURE(x);
        for (unsigned y = 6; y < 10; ++y) {
            reset();
            put(x, y, 0.f);
            REQUIRE(pyramid.BuildPitched(source, width, height, pitch));
            CHECK_FALSE(pyramid.Occluded(box, *view));
            put(x, y, .75f);
        }
    }
    for (unsigned x : {0u, 1u, 2u, 3u, 32u}) {
        CAPTURE(x);
        for (float invalid : {-1.f, 1.01f, std::numeric_limits<float>::infinity(),
                              std::numeric_limits<float>::quiet_NaN()}) {
            reset();
            put(x, height - 1, invalid);
            CHECK_FALSE(pyramid.BuildPitched(source, width, height, pitch));
            CHECK_FALSE(pyramid.Occluded(box, *view));
            put(x, height - 1, .75f);
        }
    }
    for (auto invalid : {std::size_t(0), row - 1, pitch - 1, pitch + 1, std::numeric_limits<std::size_t>::max()}) {
        reset();
        CHECK_FALSE(pyramid.BuildPitched(source, width, height, invalid));
        CHECK_FALSE(pyramid.Occluded(box, *view));
    }
    reset();
    CHECK_FALSE(pyramid.BuildPitched(source.first(source.size() - 1), width, height, pitch));
    CHECK_FALSE(pyramid.Occluded(box, *view));
    reset();
    CHECK_FALSE(pyramid.Build(source, width, height));
    CHECK_FALSE(pyramid.Occluded(box, *view));
    REQUIRE(pyramid.BuildPitched(source.first(row), width, 1, pitch));
    REQUIRE(pyramid.Build(source.first(row), width, 1));
}

TEST_CASE("Reversed current-depth hierarchy is conservative on holes, ties and invalid views", "[active-cell]") {
    constexpr unsigned width = 513, height = 257;
    auto camera = Project({1, 0, 0, 0}, {0, 0, 1, 0}, {0, 1, 0, 0}, {}, width, height, .01f, {0, 0, 0, 10});
    REQUIRE(camera);
    struct Pixel { float depth; std::uint32_t stencil; };
    std::vector<Pixel> raw(width * height, {.75f, 0xffffffffu});
    DepthPyramid depth;
    auto build = [&] { return depth.Build(std::as_bytes(std::span(raw)), width, height); };
    Meshlet box;
    box.low = {-10, 20, -8};
    box.high = {10, 40, 8};
    CHECK_FALSE(depth.Occluded(box, *camera));
    REQUIRE(build());
    REQUIRE(depth.Occluded(box, *camera));
    auto invalid = *camera;
    invalid.width += 1;
    CHECK_FALSE(depth.Occluded(box, invalid));
    invalid = *camera;
    invalid.z = {0, 1, 0, -10};
    CHECK_FALSE(depth.Occluded(box, invalid));
    for (auto value : {0.f, .5f, .4999f}) {
        raw[width * (height / 2) + width / 2].depth = value;
        REQUIRE(build());
        CHECK_FALSE(depth.Occluded(box, *camera));
    }
    raw[width * (height / 2) + width / 2].depth = .75f;
    raw.back().depth = 0;
    REQUIRE(build());
    REQUIRE(depth.Occluded(box, *camera));
    box.low = {19, 20, -21};
    box.high = {21, 21, -19};
    CHECK_FALSE(depth.Occluded(box, *camera));
    raw.back().depth = .75f;
    REQUIRE(build());
    CHECK(depth.Occluded(box, *camera));
    box.low[1] = 0;
    CHECK_FALSE(depth.Occluded(box, *camera));
    box.low[1] = 5;
    CHECK_FALSE(depth.Occluded(box, *camera));

    Scene scene;
    scene.Grid(-6, 12);
    auto mesh = Build(scene.Data(), false);
    REQUIRE(mesh);
    Cut cut;
    CHECK_FALSE(Select(*mesh, *camera, {true, true, 0, &depth}, cut));
    CHECK(cut.occluded == mesh->leaves);
    raw[0].depth = std::numeric_limits<float>::quiet_NaN();
    CHECK_FALSE(build());
    REQUIRE(Select(*mesh, *camera, {true, true, 0, &depth}, cut));
    CHECK(cut.occluded == 0);
    CHECK(cut.count == scene.indices.size());
    CHECK_FALSE(depth.Build({}, width, height));
    CHECK_FALSE(depth.Build({}, UINT32_MAX, UINT32_MAX));
}

TEST_CASE("The stationary contour experiment locks an open border and keeps the interior adaptive", "[active-cell]") {
    Scene scene;
    scene.Grid(-16, 32);
    const auto view = Camera(-10000);
    auto s = scene.Data();
    s.contourEye = view.eye;
    CHECK_FALSE(Build(s, false));
    s.fine = true;
    CHECK_FALSE(Build(s, true));
    s.fine = false;
    const auto m = Build(s, true);
    REQUIRE(m);
    CHECK(m->contourEye == s.contourEye);
    CHECK(m->lockedVertices == 33 * 33 - 29 * 29);
    Cut cut;
    REQUIRE(Select(*m, view, {}, cut));
    std::vector<std::uint16_t> output(cut.count);
    REQUIRE(Emit(*m, cut, output));
    CHECK(output == scene.indices);
    REQUIRE(Select(*m, view, {false, false, 5}, cut));
    REQUIRE(cut.simplified > 0);
    REQUIRE(cut.count < scene.indices.size());
    output.resize(cut.count);
    REQUIRE(Emit(*m, cut, output));
    std::vector<bool> used(scene.vertices.size());
    for (const auto id : output) {
        REQUIRE(id < used.size());
        used[id] = true;
    }
    for (unsigned j = 0; j < 33; ++j)
        for (unsigned i = 0; i < 33; ++i)
            if (i < 2 || j < 2 || i > 30 || j > 30) CHECK(used[j * 33 + i]);

    CHECK_FALSE(Select(*m, Camera(-9999), {false, false, 5}, cut));
    CHECK(cut.count == 0);
    CHECK_FALSE(Emit(*m, cut, output));
    (*s.contourEye)[2] = std::numeric_limits<float>::quiet_NaN();
    CHECK_FALSE(Build(s, true));
}

TEST_CASE("The view-dependent hierarchy protects grazing, non-manifold and mixed-facing edges", "[active-cell]") {
    Scene scene;
    scene.Grid(-8, 16);
    const auto build = [&](Point eye) {
        auto s = scene.Data();
        s.contourEye = eye;
        return Build(s, true);
    };
    const auto reference = build({});
    REQUIRE(reference);
    CHECK(reference->lockedVertices == 17 * 17 - 13 * 13);
    const auto grazing = build({0, 60, 0});
    REQUIRE(grazing);
    CHECK(grazing->lockedVertices == scene.vertices.size());
    const unsigned center = (8 * 16 + 8) * 6;
    SECTION("two faces wind the same way across a shared edge") {
        std::swap(scene.indices[center], scene.indices[center + 1]);
    }
    SECTION("three faces share an edge") {
        for (unsigned i = 0; i < 3; ++i) {
            const auto index = scene.indices[center + i];
            scene.indices.push_back(index);
        }
    }
    SECTION("a vertex moves through the viewing plane without a change in connectivity") {
        scene.vertices[8 * 17 + 8].p[1] = -60;
    }
    const auto modified = build({});
    REQUIRE(modified);
    CHECK(modified->lockedVertices > reference->lockedVertices);
}

TEST_CASE("A moving index page must include every leaf in the new cut", "[active-cell]") {
    const auto view = Project({1, 0, 0, 0}, {0, 0, 1, 0}, {0, 1, 0, 0},
                              {}, 1920, 1080, .25f, {0, 0, 0, 15}, .999998f);
    REQUIRE(view);
    Mesh mesh;
    mesh.groups.resize(1);
    Cut fresh;
    auto select = [&](unsigned leaves, unsigned visible) {
        mesh.leaves = leaves;
        mesh.original = 3 * leaves;
        mesh.indices.resize(mesh.original);
        mesh.clusters.resize(leaves);
        for (unsigned i = 0; i < leaves; ++i) {
            auto& c = mesh.clusters[i];
            c.count = 3;
            c.low = c.high = c.sphere.center = {i >= 31 && i - 31 < visible ? 0.f : 200.f, 60, 0};
        }
        REQUIRE(Select(mesh, *view, {true}, fresh));
        REQUIRE(fresh.selected == visible);
        REQUIRE(fresh.outside == leaves - visible);
        auto page = fresh.visible;
        for (auto i : {0u, 15u, 16u, page.back() ? 30u : leaves - 1}) {
            REQUIRE(page[i] == 0);
            page[i] = 1;
        }
        return page;
    };
    auto check = [&](const auto& page) {
        return ReuseLargerCut(mesh, *view, false, fresh, page, fresh.count + 12);
    };

    // Exact thresholds and their first failures. Four extra triangles
    // can cost at most 1% of the source, 5% of the current submission
    // and one eighth of the current saving.
    CHECK(check(select(400, 200)));
    CHECK_FALSE(check(select(399, 200)));
    CHECK(check(select(401, 80)));
    CHECK_FALSE(check(select(401, 79)));
    CHECK(check(select(401, 369)));
    CHECK_FALSE(check(select(401, 370)));

    auto page = select(401, 200);
    const auto result = check(page);
    const auto reference = RecheckOmissions(mesh, *view, false, page, fresh.count + 12);
    REQUIRE(result);
    REQUIRE(reference);
    CHECK(result->outside == reference->outside);
    CHECK(result->outside == fresh.outside - 4);
    CHECK(result->backface == 0);
    CHECK_FALSE(ReuseLargerCut(mesh, *view, false, fresh, page, fresh.count + 9));
    CHECK_FALSE(ReuseLargerCut(mesh, {}, false, fresh, page, fresh.count + 12));
    for (const auto i : {0u, 29u, 64u, 400u}) {
        auto corrupt = page;
        corrupt[i] = 2;
        CHECK_FALSE(check(corrupt));
    }
    // A page with the right count can trade a required triangle for
    // another hidden one. Check both sides of a vector boundary.
    for (const auto i : {31u, 32u, 230u}) {
        auto missing = page;
        missing[2] = 1;
        missing[i] = 0;
        CHECK_FALSE(check(missing));
        CHECK_FALSE(RecheckOmissions(mesh, *view, false, missing, fresh.count + 12));
    }
    fresh.occluded = 1;
    CHECK_FALSE(check(page));
    fresh.occluded = 0;
    fresh.simplified = 1;
    CHECK_FALSE(check(page));
}

TEST_CASE("Exact leaf selection agrees with the general policy after switching cuts", "[active-cell]") {
    Scene scene;
    scene.Grid(-16, 32);
    scene.Grid(200, 12);
    scene.Grid(18, 24, true);
    const auto mesh = Build(scene.Data(), true);
    REQUIRE(mesh);
    REQUIRE(mesh->clusters.size() > mesh->leaves);

    Cut exact, reference;
    REQUIRE(Select(*mesh, Camera(-10000), {false, false, 5}, exact));
    REQUIRE(exact.simplified > 0);
    reference = exact;
    // An empty depth pyramid cannot reject a cluster. It exercises the
    // general hierarchy and policy checks with the same expected result.
    DepthPyramid empty;
    for (float y : {0.f, 0.f, -10000.f, 0.f}) {
        const auto view = Camera(y);
        REQUIRE(Select(*mesh, view, {true, true}, exact));
        REQUIRE(Select(*mesh, view, {true, true, 0, &empty}, reference));
        CHECK(exact.visible == reference.visible);
        CHECK(exact.refine == reference.refine);
        CHECK(exact.changed == reference.changed);
        CHECK(exact.count == reference.count);
        CHECK(exact.selected == reference.selected);
        CHECK(exact.outside == reference.outside);
        CHECK(exact.backface == reference.backface);
        CHECK(exact.simplified == 0);
        CHECK(exact.occluded == 0);
        CHECK(exact.selected + exact.outside + exact.backface == mesh->leaves);
    }
}

TEST_CASE("A zero error budget keeps all DAG leaves, including zero-error simplifications", "[active-cell]") {
    Scene scene;
    scene.Grid(-16, 32);
    auto s = scene.Data();
    auto m = Build(s, true);
    REQUIRE(m);
    REQUIRE(m->groups.size() > 1);
    Cut c;
    REQUIRE(Select(*m, Camera(), {}, c));
    CHECK(c.count == scene.indices.size());
    CHECK_FALSE(c.simplified);
    std::vector<std::uint16_t> out(c.count);
    REQUIRE(Emit(*m, c, out));
    CHECK(out == scene.indices);
    REQUIRE(Select(*m, Camera(-10000), {false, false, 5}, c));
    CHECK(c.simplified > 0);
    CHECK(c.count < scene.indices.size());
    out.resize(c.count);
    REQUIRE(Emit(*m, c, out));
    CHECK(*std::max_element(out.begin(), out.end()) < scene.vertices.size());
    s.normalOffset = s.stride;
    CHECK_FALSE(Build(s, true));
    s = scene.Data();
    scene.vertices[0].v = 0x7c00;
    CHECK_FALSE(Build(s, true));
}
