#include "viewer/D3D11NaniteRenderer.h"
#include "viewer/StandaloneD3D11.h"
#include "viewer/TerrainBenchmarkViews.h"
#include "viewer/TerrainProof.h"
#include "viewer/TerrainSelection.h"
#include "viewer/TerrainStreaming.h"
#include "pipeline/VirtualTerrainMaterials.h"
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <cmath>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <random>

namespace {
using namespace snan;
using namespace snan::viewer;
namespace fs = std::filesystem;
struct TerrainFiles {
    fs::path folder;
    TerrainFiles() {
        do { folder = fs::temp_directory_path() / ("snan-svt-" + std::to_string(std::random_device{}())); }
        while (!fs::create_directory(folder));
    }
    ~TerrainFiles() {
        std::error_code ec;
        fs::remove(folder / "capture.snview", ec);
        fs::remove(folder / "world.svt", ec);
        fs::remove(folder / "world.svm", ec);
        fs::remove(folder / "terrain-diffuse.satl", ec);
        fs::remove(folder / "terrain-normal.satl", ec);
        fs::remove(folder, ec);
    }
};
}

TEST_CASE("A terrain view list keeps the loaded grid independent of the eye and validates all file stems",
          "[stage1][synthetic][virtual-terrain]") {
    const auto parse = [](std::string text) {
        std::istringstream input(text);
        return benchmark::ReadTerrainViews(input);
    };
    const std::string fields = " 28673 -16400 4200 67302 -30000 8000 6 -5\n";
    const auto views = parse("# camera route\r\n\nbefore" + fields + "after_2 0 1 2 -3 4 -5 -128 127");
    REQUIRE(views.size() == 2);
    CHECK(views.front().eye.x == 28673);
    CHECK(views.front().grid == std::pair{6, -5});
    CHECK(views.back().name == "after_2");
    CHECK(views.back().grid == std::pair{-128, 127});
    const auto reference = parse("loaded" + fields + "all 28673 -16400 4200 67302 -30000 8000   \n");
    REQUIRE(reference.size() == 2);
    REQUIRE(reference.front().grid.has_value());
    CHECK_FALSE(reference.back().grid.has_value());
    for (const std::string name : {"../tundra", "folder/a", "a\\b", "aux", "con", "lpt2", "com9", "UPPER", ".b"}) {
        INFO(name);
        CHECK_THROWS_AS(parse(name + fields), std::runtime_error);
    }
    CHECK_THROWS_AS(parse("# no views"), std::runtime_error);
    CHECK_THROWS_AS(parse("dup" + fields + "dup" + fields), std::runtime_error);
    CHECK_THROWS_AS(parse("a" + fields + "bad 0 0 0 1 2 3 -129 0"), std::runtime_error);
    CHECK_THROWS_AS(parse("bad 0 0 0 1 2 3 0 128"), std::runtime_error);
    CHECK_THROWS_AS(parse("bad 0 0 0 0 0 1 0 0"), std::runtime_error);
    CHECK_THROWS_AS(parse("bad 1e30 0 0 1 2 3 1 1"), std::runtime_error);
    CHECK_THROWS_AS(parse("bad 0 0 0 1 2 3 1"), std::runtime_error);
    CHECK_THROWS_AS(parse("bad 0 0 0 1 2 3 1 1 extra"), std::runtime_error);
}

TEST_CASE("Terrain replay preserves the recorded projection and requires a solid loaded grid",
          "[stage1][synthetic][virtual-terrain]") {
    TerrainFiles temp;
    const auto list = temp.folder / "poses.txt";
    ReplayFrame frame;
    frame.world = 0x3c;
    frame.grassDistance = 4096;
    frame.depthFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    auto& p = frame.params;
    p.rtWidth = 16;
    p.rtHeight = 8;
    p.viewport = {0, 0, 16, 8, 0, 1};
    p.cameraWorldPos = {30000, 4000, -300};
    p.posAdjust = {29999, 3997, -300};
    p.projY = 2.1f;
    p.zNear = 15;
    p.zFar = 1000000;
    p.distantRenderScale = 1;
    p.errorThresholdPx = 2;
    p.viewProj = {1.05f,0,0,0, 0.001f,0,1.001f,1, 0,2.1f,0,0, 0,0,-15,0};
    frame.depth.resize(16 * 8);
    frame.cellMask.assign(kCellMaskWords + 1, UINT32_MAX);
    frame.cellMask.back() = 0; // unrelated enable-parent bits
    const auto toggle = [&](int x, int y) {
        const auto bit = CellGridIndex(x, y);
        frame.cellMask.at(bit / 32) ^= 1u << (bit % 32);
    };
    for (int y = -19; y <= -15; ++y) for (int x = -11; x <= -7; ++x) toggle(x, y);
    SaveReplay(temp.folder / "capture.snview", frame);
    const auto parse = [&](std::string row, unsigned w = 16u) {
        std::istringstream stream(row);
        return benchmark::ReadTerrainViews(stream, &list, w, 8);
    };
    const auto views = parse("shore replay capture.snview");
    REQUIRE(views.size() == 1);
    const auto& pose = views.front();
    REQUIRE(pose.capture);
    REQUIRE(pose.capture->recorded);
    CHECK(pose.capture->recorded->viewProj._21 == 0.001f);
    CHECK(pose.capture->recorded->posAdjust.y == 3997);
    CHECK(pose.capture->position.y == 4000);
    CHECK(pose.capture->zNear == 15);
    CHECK(pose.grid == std::pair{-9, -17});
    CHECK_THROWS_AS(parse("a replay capture.snview", 17), std::runtime_error);
    CHECK_THROWS_AS(parse("a replay ../capture.snview"), std::runtime_error);
    CHECK_THROWS_AS(parse("a replay /capture.snview"), std::runtime_error);
    CHECK_THROWS_AS(parse("a replay capture.snview 0 0"), std::runtime_error);
    CHECK_THROWS_AS(parse("a replay capture.snview\nb 0 1 2 3 4 5"), std::runtime_error);
    std::istringstream noWarp("a replay capture.snview");
    CHECK_THROWS_AS(benchmark::ReadTerrainViews(noWarp), std::runtime_error);
    CHECK_THROWS_AS(benchmark::ReplayGrid({}), std::runtime_error);
    CHECK_THROWS_AS(parse("a replay capture.snview crossing -8 -17 -9 -17"), std::runtime_error);
    toggle(-11, -16); // LAND attached, objects still pending in a new western CELL
    SaveReplay(temp.folder / "partial.snview", frame);
    const auto moved = parse("west replay partial.snview crossing -8 -17 -9 -17");
    REQUIRE(moved.size() == 1);
    CHECK(moved.front().grid == std::pair{-9, -17});
    CHECK_THROWS_AS(parse("a replay partial.snview"), std::runtime_error);
    CHECK_THROWS_AS(parse("a replay partial.snview crossing -10 -17 -9 -17"), std::runtime_error);
    CHECK_THROWS_AS(parse("a replay partial.snview crossing -7 -17 -9 -17"), std::runtime_error);
    CHECK_THROWS_AS(parse("a replay partial.snview crossing -8 -17 -9"), std::runtime_error);
    CHECK_THROWS_AS(parse("a replay partial.snview crossing -8 -17 -9 -17 0"), std::runtime_error);
    toggle(-11, -16);
    toggle(-9, -17);
    CHECK_THROWS_AS(benchmark::ReplayGrid(frame.cellMask), std::runtime_error);
    toggle(-6, -17); // still 25 cells, no longer square
    CHECK_THROWS_AS(benchmark::ReplayGrid(frame.cellMask), std::runtime_error);
    frame.world = 0x40;
    CHECK_THROWS_AS(benchmark::ReplayCamera(frame, 16, 8), std::runtime_error);
    frame.world = 0x3c;
    p.distantRenderScale = 0.75f;
    CHECK_THROWS_AS(benchmark::ReplayCamera(frame, 16, 8), std::runtime_error);
    p.distantRenderScale = 1;
    p.viewProj._34 = std::numeric_limits<float>::quiet_NaN();
    CHECK_THROWS_AS(benchmark::ReplayCamera(frame, 16, 8), std::runtime_error);
    p.viewProj = {};
    CHECK_THROWS_AS(benchmark::ReplayCamera(frame, 16, 8), std::runtime_error);
}

TEST_CASE("Terrain history turns keep the recorded eye and asymmetric projection",
          "[stage1][synthetic][virtual-terrain]") {
    using namespace DirectX;
    Camera camera;
    camera.position = {120003, -3996, 401};
    camera.forward = {1, 0, 0};
    camera.up = {0, 1, 1};
    const auto yaw = benchmark::TurnCamera(camera, 90);
    CHECK_FALSE(yaw.recorded);
    CHECK(std::abs(yaw.forward.x) < 1e-5f);
    CHECK(std::abs(yaw.forward.y - 1) < 1e-5f);
    CHECK(std::abs(yaw.up.x + 1) < 1e-5f);
    CHECK(yaw.up.z == 1);

    XMFLOAT4X4 matrix;
    XMStoreFloat4x4(&matrix, XMMatrixIdentity());
    matrix._11 = 1.5f;
    matrix._21 = .003f;
    matrix._34 = .5f;
    camera.recorded = Camera::RelativeProjection{matrix, {120000, -4000, 400}, 1.25f};
    const auto spun = benchmark::TurnCamera(camera, 90);
    REQUIRE(spun.recorded);
    CHECK(spun.position.x == camera.position.x);
    CHECK(spun.recorded->posAdjust.y == -4000);
    CHECK(spun.recorded->projY == 1.25f);
    // In relative coordinates the eye is (3, 4, 1). A point ten units
    // along +Y now projects like the original point ten units along +X.
    for (float d : {0.f, 10.f}) {
        const auto a = XMVector4Transform(XMVectorSet(3 + d, 4, 1, 1), XMLoadFloat4x4(&matrix));
        const auto b = XMVector4Transform(XMVectorSet(3, 4 + d, 1, 1), XMLoadFloat4x4(&spun.recorded->viewProj));
        CHECK(XMVector4NearEqual(a, b, XMVectorReplicate(1e-5f)));
    }
}

TEST_CASE("Partial terrain replay only accepts pending objects on one incoming strip",
          "[stage1][synthetic][virtual-terrain]") {
    using benchmark::ReplayCrossing;
    using benchmark::TerrainMove;
    std::vector<std::uint32_t> mask(kCellMaskWords, UINT32_MAX);
    const auto toggle = [&](int x, int y) {
        const auto bit = CellGridIndex(x, y);
        mask.at(bit / 32) ^= 1u << (bit % 32);
    };
    for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) {
        if (!dx && !dy) continue;
        const TerrainMove move{{-dx, -dy}, {0, 0}};
        for (int y = -2; y <= 2; ++y) for (int x = -2; x <= 2; ++x)
            if (std::abs(x + dx) <= 2 && std::abs(y + dy) <= 2) toggle(x, y);
        CHECK(ReplayCrossing(mask, move) == move.current);
        toggle(0, 0);
        CHECK_THROWS_AS(ReplayCrossing(mask, move), std::runtime_error);
        toggle(0, 0);
        toggle(-3 * dx, -3 * dy);
        CHECK_THROWS_AS(ReplayCrossing(mask, move), std::runtime_error);
        toggle(-3 * dx, -3 * dy);
        CHECK_THROWS_AS(ReplayCrossing({}, move), std::runtime_error);
        std::fill(mask.begin(), mask.end(), UINT32_MAX);
    }
    const TerrainMove outside{{std::numeric_limits<int>::min(), 0}, {0, 0}};
    CHECK_THROWS_AS(ReplayCrossing(mask, outside), std::runtime_error);
}

TEST_CASE("Resident terrain retains every original border height and no interior samples",
          "[stage1][synthetic][virtual-terrain]") {
    world::TerrainPage source{-128, 127, {}};
    for (unsigned i = 0; i < source.samples.size(); ++i)
        source.samples[i].height = std::uint16_t(1 + i);
    source.samples.back().height = 65535;
    const world::TerrainPerimeter border(source);
    CHECK(sizeof(border) == 2 * sizeof(std::int32_t) + 128 * sizeof(std::uint16_t));
    CHECK(border.x == source.x);
    CHECK(border.y == source.y);
    for (unsigned y = 0; y <= 32; ++y) for (unsigned x = 0; x <= 32; ++x) {
        const bool edge = x == 0 || x == 32 || y == 0 || y == 32;
        CHECK(border.Height(x, y) == (edge ? source.samples[y * 33 + x].height : 0));
    }
    CHECK(border.Height(33, 0) == 0);
    CHECK(border.Height(32, UINT32_MAX) == 0);
    source.samples[0].height = 0;
    CHECK(border.Height(0, 0) == 1);
    CHECK(world::TerrainPerimeter(source).Height(0, 0) == 0);
}

TEST_CASE("Native 5x5 terrain checks the exact outside edge, including duplicated quadrant endpoints",
          "[stage1][synthetic][virtual-terrain]") {
    std::vector<world::TerrainPerimeter> pages;
    std::vector<std::uint32_t> indices(65536, UINT32_MAX);
    const auto index = [](int x, int y) { return (y + 128) * 256 + x + 128; };
    const auto height = [](int x, int y, int i, int j) { return (x * 32 + i) * 2 + (y * 32 + j) * 4; };
    for (int y = -6; y <= 3; ++y) for (int x = -6; x <= 4; ++x) {
        indices[index(x,y)] = std::uint32_t(pages.size());
        world::TerrainPage page{x,y,{}};
        for (int j = 0; j <= 32; ++j) for (int i = 0; i <= 32; ++i)
            page.samples[j*33+i].height = std::uint16_t(32768 + height(x,y,i,j) / 2);
        pages.emplace_back(page);
    }
    float error = 0;
    for (int cx : {-3,-2,1}) {
        const auto gather = [&](float change) {
            world::TerrainBoundary grid({cx,-1});
            float samples[4][289]{};
            CHECK_FALSE(grid.AddCell({cx+3,-1}, samples, 0.f));
            CHECK_FALSE(grid.AddCell({cx-2,-3}, samples, std::numeric_limits<float>::infinity()));
            for (int y = -3; y <= 1; ++y) for (int x = cx-2; x <= cx+2; ++x) {
                const float midpoint = float(height(x,y,16,16));
                for (int q = 0; q < 4; ++q) for (int j = 0; j < 17; ++j) for (int i = 0; i < 17; ++i)
                    samples[q][j*17+i] = float(height(x,y,(q&1)*16+i,(q>>1)*16+j)) - midpoint;
                if (x == cx && y == -3) samples[1][0] += change;
                REQUIRE_FALSE(grid.Complete());
                REQUIRE(grid.AddCell({x,y}, samples, midpoint));
            }
            CHECK_FALSE(grid.AddCell({cx,-1}, samples, 0.f));
            REQUIRE(grid.Complete());
            return grid;
        };
        const auto good = gather(0.f);
        REQUIRE(good.Matches(pages, indices, error));
        CHECK(error == 0.f);
        CHECK_FALSE(gather(2.f).Matches(pages, indices, error));
        CHECK(error == 2.f);
        CHECK_FALSE(gather(std::numeric_limits<float>::quiet_NaN()).Matches(pages, indices, error));
        auto missing = indices;
        missing[index(cx+3,-1)] = UINT32_MAX;
        CHECK_FALSE(good.Matches(pages, missing, error));
        missing[index(cx+3,-1)] = indices[index(cx+2,-1)];
        CHECK_FALSE(good.Matches(pages, missing, error));
        CHECK_FALSE(world::TerrainBoundary({cx,-1}).Matches(pages, indices, error));
    }
}

TEST_CASE("A native edge mismatch needs exact CELL provenance and never leaks across a corner",
          "[stage1][synthetic][virtual-terrain]") {
    using namespace snan::world;
    const auto index = [](int x, int y) { return (y + 128) * 256 + x + 128; };
    std::vector<TerrainPerimeter> pages;
    std::vector<uint32_t> ids(65536, UINT32_MAX);
    for (int x = -5; x <= 1; ++x) for (int y = -6; y <= 0; ++y) {
        ids[index(x,y)] = uint32_t(pages.size());
        TerrainPage page{x,y,{}};
        for (auto& s : page.samples) s.height = 32768;
        pages.emplace_back(page);
    }
    // Deliberately different copies at the same four-way corner. The
    // south edge also has a duplicated midpoint with a height inversion.
    const auto gather = [](float corner, float duplicate) {
        TerrainBoundary grid({-2,-3});
        for (int x = -4; x <= 0; ++x) for (int y = -5; y <= -1; ++y) {
            float z[4][289]{};
            if (x == -2 && y == -1) z[2][16 * 17] = corner;
            if (x == -2 && y == -5) {
                z[0][15] = -8;
                z[0][16] = 24;
                z[1][0] = duplicate;
            }
            REQUIRE(grid.AddCell({x,y}, z, 0));
        }
        return grid;
    };
    const std::array<NativeTerrainHeight,3> raw{{
        {ids[index(-2,-5)], 15, 32764},
        {ids[index(-2,-5)], 16, 32780},
        {ids[index(-2,-1)], 32 * 33, 32760}
    }};
    TerrainStitches joins;
    float error = 0;
    const auto grid = gather(-16,24);
    CHECK_FALSE(grid.Matches(pages, ids, error));
    CHECK_FALSE(grid.Matches(pages, ids, error, raw));
    CHECK_FALSE(grid.Matches(pages, ids, error, {}, &joins));
    REQUIRE(grid.Matches(pages, ids, error, raw, &joins));
    CHECK(error == 24);
    CHECK(joins.center == grid.Center());
    REQUIRE(joins.count == 4);
    const auto replay = benchmark::ReplayBoundary(pages, raw, grid.Center());
    TerrainStitches projected;
    float projectionError = 0;
    REQUIRE(replay.Matches(pages, ids, projectionError, raw, &projected));
    CHECK(projectionError == error);
    REQUIRE(projected.count == joins.count);
    CHECK(std::equal(joins.segments.begin(), joins.segments.begin() + joins.count, projected.segments.begin()));
    CHECK_THROWS_AS(benchmark::ReplayBoundary(pages, raw, {5, 9}), std::runtime_error);
    const auto start = [](int x, int y) { return uint32_t(4096 + x) | (uint32_t(4096 + y) << 16); };
    CHECK(joins.segments[1] == TerrainStitch{start(-64+15,-160), 2, 32764u | (32780u << 16), 0x80008000u});
    CHECK(joins.segments[3] == TerrainStitch{start(-64,0), 3, 32760u | (32768u << 16), 0x80008000u});
    CHECK_FALSE(gather(-15.99f,24).Matches(pages, ids, error, raw, &joins));
    CHECK(joins.count == 0);
    CHECK_FALSE(gather(-16,0).Matches(pages, ids, error, raw, &joins));
    CHECK_FALSE(grid.Matches(pages, ids, error, std::span{raw}.first(2), &joins));
    auto wrong = raw;
    ++wrong[2].page;
    CHECK_FALSE(grid.Matches(pages, ids, error, wrong, &joins));
    CHECK(joins.count == 0);
    CHECK(gather(0,24).Matches(pages, ids, error, raw, &joins));
    CHECK(joins.count == 3);
    ids[index(-2,-5)] = UINT32_MAX;
    CHECK_FALSE(grid.Matches(pages, ids, error, raw, &joins));
    CHECK(joins.count == 0);
}

namespace {
void CheckJoinedMaterials(D3D11NaniteRenderer& renderer, VirtualTerrainPass& terrain,
                          const Camera& camera, float threshold, const std::vector<float>& expected);

void SaveJoinedTerrain(const TerrainFiles& files, const world::LandSurface& land, std::size_t expectedEdges) {
    using namespace snan::pipeline;
    auto geometry = world::BuildVirtualTerrain(land, 60, 341);
    const auto atlas = [](AtlasKind kind) {
        SnanTextureAtlas a;
        a.kind = kind;
        a.sliceSize = 8;
        a.paths.emplace_back();
        a.pixels.resize(a.TexelBytes(), 255);
        return a;
    };
    TerrainMaterialStats baked;
    auto paint = BuildTerrainMaterials(land, geometry, atlas(AtlasKind::Diffuse), atlas(AtlasKind::Normal), baked);
    REQUIRE(paint.nativeEdges.size() == expectedEdges);
    world::SaveVirtualTerrain(files.folder / "world.svt", geometry);
    SaveTerrainMaterials(files.folder, geometry, paint);
    REQUIRE(LoadTerrainMaterials(files.folder, geometry).nativeEdges == paint.nativeEdges);
}
} // namespace

TEST_CASE("Crossing profiles keep the unsplit native and exterior raster edges",
          "[stage1][gpu][virtual-terrain]") {
    TerrainFiles files;
    world::LandSurface land;
    land.materials.emplace();
    world::TerrainBoundary boundary({5,0});
    // A south-facing join. The flat native edge crosses the shared
    // segment 16 / 88 of the way from its first vertex to its second.
    constexpr int native = -4208;
    constexpr auto code = [](int z) { return std::uint16_t(32768 + z / 2); };
    for (int x = 2; x <= 8; ++x) for (int y = -3; y <= 3; ++y) {
        auto& tile = land.tiles[{x,y}];
        for (int j = 0; j <= 32; ++j) for (int i = 0; i <= 32; ++i) {
            auto& sample = tile.samples[j * 33 + i];
            int z = y * 32 + j < -64 ? -6000 : native;
            if (x == 4 && y * 32 + j == -64) {
                if (i == 5) z = -4192;
                if (i == 6) z = -4280;
            }
            sample.height = code(z);
            sample.normal = {0,0,127};
        }
        if (std::abs(x - 5) > 2 || std::abs(y) > 2) continue;
        float z[4][289];
        for (auto& quadrant : z) std::ranges::fill(quadrant, float(native));
        REQUIRE(boundary.AddCell({x,y}, z, 0));
    }
    auto& edges = land.materials->nativeEdges[{4,-2}];
    edges[5] = edges[6] = code(native);
    SaveJoinedTerrain(files, land, 2);
    D3D11NaniteRenderer renderer;
    RendererConfig config;
    config.width = config.height = 512;
    config.chunkCapacity = config.candidateCapacity = config.survivorCapacity = 1024;
    config.visibleTriangleCapacity = 4096;
    std::string error;
    REQUIRE(standaloneWarpOnly);
    REQUIRE(renderer.Initialize(config, &error));
    auto pass = VirtualTerrainPass::Load(renderer.Device(), StandaloneShaders(SNAN_SHADER_DIR),
                                         files.folder / "world.svt", 60, 341);
    TerrainView view;
    view.grid = boundary.Center();
    pass->SetView(view);
    float maxError = 0;
    REQUIRE(pass->PrepareBoundary(boundary, maxError));
    REQUIRE(maxError == 72);
    auto* terrain = pass.get();
    renderer.SetVirtualTerrain(std::move(pass));

    Camera camera;
    camera.position = {17088.4375f, -8024, -4236.1875f};
    camera.forward = {0,-1,0};
    camera.zNear = 5;
    camera.zFar = 500000;
    const float scale = camera.zFar / (camera.zFar - camera.zNear);
    RenderSettings settings;
    settings.enableHiZ = settings.enableGrass = false;
    std::vector<float> depth;
    const auto draw = [&](const DirectX::XMFLOAT4X4& vp, float focal) {
        camera.recorded = Camera::RelativeProjection{vp, camera.position, focal};
        renderer.RenderFrame(camera, settings);
        REQUIRE(renderer.ReadbackDepth(depth));
        REQUIRE(renderer.ReadbackTerrainStats().stitches == 3);
    };
    const DirectX::XMFLOAT4X4 front{-2,0,0,0, 0,0,-scale,-1, 0,2,0,0, 0,0,-camera.zNear * scale,0};
    const DirectX::XMFLOAT4X4 rolled{-2,-1.5f,0,0, 0,0,-scale,-1, -1.5f,2,0,0, 0,0,-camera.zNear * scale,0};
    const float expected = camera.zNear * (camera.zFar / 168.f - 1) / (camera.zFar - camera.zNear);
    const auto check = [&](int x, int y, bool join) {
        CAPTURE(x, y, join);
        const float sample = depth[y * config.width + x];
        if (join) CHECK(std::abs(sample - expected) < 1.e-6f);
        else CHECK(sample == 0);
    };

    // Pixel centers repeat every 16 columns and 11 rows along the
    // projected slope. They lie 0.00149 px above the exterior edge.
    // The first two see sky. The remaining twelve must hit the join.
    draw(front, 2);
    for (int i = 0; i < 14; ++i) check(408 - 16 * i, 151 + 11 * i, i >= 2);
    CheckJoinedMaterials(renderer, *terrain, camera, settings.errorThresholdPx, depth);

    // Move the native edge entirely above the viewport. Clipping
    // the unsplit exterior line at the top gives X = 89496 / 256.
    // Splitting first moves it left by one subpixel.
    camera.position.z -= 63;
    draw(front, 2);
    for (int i = 0; i < 9; ++i) check(216 + 16 * i, 91 - 11 * i, true);

    // Roll the view so the first native endpoint is past the right
    // edge. Rounding it before clipping drops four samples from the
    // first view and extends the join into the sky in the second.
    camera.position = {17137, -8024, -4179.78125f};
    draw(rolled, 2.5f);
    for (int i = 0; i < 4; ++i) check(434 + 4 * i, 256 - 3 * i, true);
    camera.position.x += 4;
    draw(rolled, 2.5f);
    for (int i = 0; i < 4; ++i) check(490 + 4 * i, 214 - 3 * i, false);

    // With a detached camera close to the join, the first endpoint can
    // be behind the eye. Check the ray depth on y = -8192 immediately
    // inside the exterior edge, including both sides of the screen.
    camera.position = {17044.25f, -8184, native};
    camera.forward = {.6f, -.8f, 0};
    draw({-2,0,.75f * scale,.75f, -1.5f,0,-scale,-1, 0,2.5f,0,0, 0,0,-camera.zNear * scale,0}, 2.5f);
    for (int i = 0; i < 20; ++i) {
        const int x = 59 + 17 * i, y = 499 - 12 * i;
        CAPTURE(x, y);
        const float ndc = (float(x) + .5f) / 256 - 1;
        const float w = 25.f / (2.f + .75f * ndc);
        const float z = camera.zNear * (camera.zFar / w - 1) / (camera.zFar - camera.zNear);
        CHECK(std::abs(depth[y * config.width + x] - z) < .0001f);
    }

    // Look straight into each lobe from close enough that neither
    // profile is visible. The join must still cover the whole viewport.
    camera.forward = {0,-1,0};
    for (const auto& eye : {DirectX::XMFLOAT3{17028,-8186,-4202}, DirectX::XMFLOAT3{17120,-8184,-4232}}) {
        camera.position = eye;
        draw(front, 2);
        const float distance = eye.y + 8192;
        const float z = camera.zNear * (camera.zFar / distance - 1) / (camera.zFar - camera.zNear);
        CAPTURE(eye.x, distance);
        CHECK(std::ranges::all_of(depth, [=](float v) { return std::abs(v - z) < .0001f; }));
    }
}

TEST_CASE("Native height joins cover all 640 segments with no extension past a sign change",
          "[stage1][gpu][virtual-terrain]") {
    TerrainFiles files;
    world::LandSurface land;
    land.materials.emplace();
    world::TerrainBoundary boundary({0,0}), flat({0,0});
    for (int x = -3; x <= 3; ++x) for (int y = -3; y <= 3; ++y) {
        auto& tile = land.tiles[{x,y}];
        for (auto& sample : tile.samples) {
            sample.height = 32768;
            sample.normal = {0,0,127};
        }
        if (std::abs(x) > 2 || std::abs(y) > 2) continue;
        float z[4][289]{};
        REQUIRE(flat.AddCell({x,y}, z, 0));
        for (int q = 0; q < 4; ++q) for (int i = 0; i < 289; ++i) {
            const int u = i % 17 + (q & 1) * 16, v = i / 17 + (q >> 1) * 16;
            if (u && u != 32 && v && v != 32) continue;
            const int h = x == 0 && y == 2 && u == 16 && v == 32 ? -128 : 128;
            land.materials->nativeEdges[{x,y}][uint16_t(v * 33 + u)] = uint16_t(32768 + h / 2);
            z[q][i] = float(h);
        }
        REQUIRE(boundary.AddCell({x,y}, z, 0));
    }
    SaveJoinedTerrain(files, land, 25 * 128);
    D3D11NaniteRenderer renderer;
    RendererConfig config;
    config.width = 257;
    config.height = 145;
    config.chunkCapacity = config.candidateCapacity = config.survivorCapacity = 1024;
    config.visibleTriangleCapacity = 4096;
    std::string error;
    REQUIRE(renderer.Initialize(config, &error));
    auto pass = VirtualTerrainPass::Load(renderer.Device(), StandaloneShaders(SNAN_SHADER_DIR),
                                         files.folder / "world.svt", 60, 341);
    auto* terrain = pass.get();
    renderer.SetVirtualTerrain(std::move(pass));
    TerrainView view;
    view.grid = boundary.Center();
    terrain->SetView(view);
    float maxError = 0;
    REQUIRE(terrain->PrepareBoundary(boundary, maxError));
    REQUIRE(maxError == 128);
    RenderSettings settings;
    settings.enableHiZ = settings.enableGrass = false;
    Camera camera;
    std::vector<float> depth;
    const auto render = [&] {
        renderer.RenderFrame(camera, settings);
        REQUIRE(renderer.ReadbackDepth(depth));
        const auto stats = renderer.ReadbackTerrainStats();
        CHECK(stats.triangles() == (stats.first + stats.rescued) * 128 + 2 * stats.stitches);
        return stats.stitches;
    };
    for (const auto [dx, dy] : {world::LandCoord{-1,0}, {1,0}, {0,-1}, {0,1}}) {
        CAPTURE(dx, dy);
        camera.position = {float(dx * (dx < 0 ? 7680 : 11776)), float(dy * (dy < 0 ? 7680 : 11776)), 64};
        camera.forward = {float(dx),float(dy),0};
        REQUIRE(render() == 640);
        // The ray is horizontal above the flat plane, across a CELL corner.
        const auto mid = std::span{depth}.subspan(config.width * (config.height / 2), config.width);
        CHECK(std::ranges::all_of(mid, [](float d) { return d > 0; }));
    }
    REQUIRE(renderer.ReloadShaders(&error));
    for (const float h : {64.f, -64.f}) {
        camera.position = {1984,11776,h}; // half way between +128 and -128
        REQUIRE(render() == 640);
        CHECK(depth[depth.size()/2] == 0);
        camera.position.x = h > 0 ? 1920.f : 2048.f;
        REQUIRE(render() == 640);
        CHECK(depth[depth.size()/2] > 0);
    }
    camera.position = {0,11776,64};
    // Follow the very same cut while toggling just the vertical joins.
    // The test's depth reads drain the queue before the nonblocking probe.
    CHECK_FALSE(renderer.MeasureTerrain(81, 0, 2));
    REQUIRE(terrain->PrepareBoundary(flat, maxError));
    CHECK(render() == 0);
    CHECK(depth[depth.size()/2] == 0);
    REQUIRE(renderer.ReadbackLastFrameTimings().valid);
    const auto flatTriangles = renderer.ReadbackTerrainStats().triangles();
    CHECK_FALSE(renderer.MeasureTerrain(81, 0, 2));
    REQUIRE(terrain->PrepareBoundary(boundary, maxError));
    CHECK(render() == 640);
    CHECK(depth[depth.size()/2] > 0);
    REQUIRE(renderer.ReadbackLastFrameTimings().valid);
    const auto joined = renderer.MeasureTerrain(81, 0, 2);
    REQUIRE(joined);
    CHECK(joined->readbacks == 2);
    CHECK(joined->stitches == 640);
    CHECK(joined->triangles == flatTriangles * 2 + 1280);
    CHECK(joined->peakTriangles == flatTriangles + 1280);
    CHECK_FALSE(renderer.MeasureTerrain(0, 0, 0));
    REQUIRE_FALSE(terrain->PrepareBoundary(world::TerrainBoundary({0,0}), maxError));
    CHECK(render() == 0);
    CHECK(depth[depth.size()/2] == 0);
}

namespace {
using SplitRatings = std::array<unsigned, 5>;
// Read the uploaded node independently of the GPU selection shader.
SplitRatings ChildRatings(world::TerrainCluster n) {
    return {n.flags >> 28, n.origin & 7, (n.origin >> 13) & 7, (n.origin >> 16) & 7, n.origin >> 29};
}
SplitRatings ParentRatings(world::TerrainCluster n) {
    SplitRatings result{};
    for (unsigned i = 0; i < result.size(); ++i) result[i] = (n.flags >> (13 + 3 * i)) & 7;
    return result;
}
}

TEST_CASE("Terrain split masks compare discarded heights against the parent diagonal",
          "[stage1][virtual-terrain]") {
    world::LandSurface land;
    auto& page = land.tiles[{0,0}];
    for (auto& s : page.samples) s.height = 32768;
    std::vector<unsigned> cells(256 * 256, UINT_MAX);
    cells[128 * 256 + 128] = 0;
    std::vector<std::uint8_t> detailed;
    const auto draw = [&] {
        const auto data = world::BuildVirtualTerrain(land, 60, 7);
        auto layout = terrain::DrawClusters(data, cells);
        detailed = layout.detailedPages;
        REQUIRE(layout.nodes.size() == 4);
        REQUIRE(detailed.size() == 1);
        CHECK(data.clusters[0].flags == 1); // no GPU bits in SVT2
        return layout.nodes;
    };
    page.samples[1 * 33 + 1].height += 39; // diagonal midpoint, 78 units
    CHECK(ChildRatings(draw()[0]) == SplitRatings{});
    CHECK(detailed.front() == 0);
    ++page.samples[1 * 33 + 1].height;
    auto nodes = draw();
    CHECK(detailed.front() == 1);
    // Missing neighbours cannot merge. The east and north neighbours
    // can, so the rough patch uses their shorter distance on both sides.
    CHECK(ChildRatings(nodes[0]) == SplitRatings{1,1,0,1,0});
    CHECK(nodes[1].flags == 1);
    page.samples[2 * 33 + 17].height -= 40; // horizontal edge, negative error
    nodes = draw();
    CHECK(ChildRatings(nodes[0]) == SplitRatings{1,1,1,1,0});
    CHECK(ChildRatings(nodes[1]) == SplitRatings{1,1,1,1,0});
    CHECK(nodes[2].flags == 1);
    CHECK(nodes[3].flags == 1);
}

TEST_CASE("Terrain rates every discarded edge and diagonal on a single page at the world limit",
          "[stage1][virtual-terrain]") {
    world::VirtualTerrain data;
    auto& page = data.pages.emplace_back();
    page.x = 127;
    page.y = -128;
    for (auto& s : page.samples) s.height = 32768;
    std::vector<unsigned> cells(256 * 256, UINT_MAX);
    cells[255] = 0;

    // A level-1 node reads one quadrant. Level 2 reads the same page
    // with double spacing. The high row and column still belong to it.
    for (unsigned part = 0; part < 5; ++part) {
        const unsigned level = part == 4 ? 2 : 1;
        const unsigned step = 1u << (level - 1);
        const unsigned left = (part & 1) * 16, bottom = (part & 2) * 8;
        world::TerrainCluster node{(255 * 32 + left) | (bottom << 16), level, 0};
        for (unsigned y = 0; y <= 16; ++y) for (unsigned x = 0; x <= 16; ++x) {
            if (!((x | y) & 1)) continue;
            auto& code = page.samples[(bottom + y * step) * 33 + left + x * step].height;
            CAPTURE(part, x, y);
            const auto& limits = level == 1 ? terrain::FineThresholds : terrain::CoarseThresholds;
            for (unsigned i = 0; i < limits.size(); ++i) {
                CAPTURE(i);
                const auto at = unsigned(limits[i]) * step / 2;
                code = std::uint16_t(32768 - (at - 1));
                CHECK(terrain::PrepareNode(data, cells, node, nullptr) == i);
                code = std::uint16_t(32768 + at);
                CHECK(terrain::PrepareNode(data, cells, node, nullptr) == i + 1);
            }
            CHECK(node.heights == 0x80008000u);
            code = 32768;
        }
    }
    cells[255] = UINT_MAX;
    world::TerrainCluster missing{255 * 32, 2, 0};
    CHECK_THROWS_AS(terrain::PrepareNode(data, cells, missing, nullptr), std::runtime_error);
}

TEST_CASE("Terrain compares a second level of discarded vertices against the same coarse triangles",
          "[stage1][virtual-terrain]") {
    world::VirtualTerrain data;
    std::vector<unsigned> cells(256 * 256, UINT_MAX);
    // Cover two cells on each axis, right up to the world limit.
    for (unsigned q = 0; q < 4; ++q) {
        auto& page = data.pages.emplace_back();
        page.x = 126 + int(q & 1);
        page.y = 126 + int(q >> 1);
        cells[(254 + (q >> 1)) * 256 + 254 + (q & 1)] = q;
        for (auto& s : page.samples) s.height = 32768;
    }
    constexpr unsigned origin = (254 * 32) | ((254 * 32) << 16);
    for (unsigned level : {2u, 3u}) {
        world::TerrainCluster node{origin, level, 0};
        const unsigned step = 1u << (level - 2);
        for (unsigned y = 0; y <= 32; ++y) for (unsigned x = 0; x <= 32; ++x) {
            if (!((x | y) & 1)) continue;
            const unsigned u = x * step, v = y * step;
            const unsigned px = u / 32 - unsigned(x == 32), py = v / 32 - unsigned(y == 32);
            auto& code = data.pages[px + 2 * py].samples[(v - 32 * py) * 33 + u - 32 * px].height;
            CAPTURE(level, x, y);
            for (unsigned i = 0; i < terrain::CoarseThresholds.size(); ++i) {
                CAPTURE(i);
                const unsigned at = unsigned(terrain::CoarseThresholds[i]) * step;
                code = std::uint16_t(32768 + at - 1);
                CHECK(terrain::PrepareNode(data, cells, node, nullptr) == i);
                code = std::uint16_t(32768 - at);
                CHECK(terrain::PrepareNode(data, cells, node, nullptr) == i + 1);
            }
            CHECK(node.heights == 0x80008000u);
            code = 32768;
        }
    }
    // A vertex at (1,1) lies one quarter along the SW-NE diagonal.
    // Rounding the interpolated height or using the opposite diagonal
    // would give the wrong grade for at least one sign of the residual.
    world::TerrainCluster quarter{origin, 2, 0};
    auto& patch = data.pages.front().samples;
    for (int sign : {-1, 1}) {
        patch[4 * 33 + 4].height = std::uint16_t(32768 + sign);
        patch[34].height = std::uint16_t(32768 + sign * 80);
        CHECK(terrain::PrepareNode(data, cells, quarter, nullptr) == 0);
        patch[34].height = std::uint16_t(32768 - sign * 80);
        CHECK(terrain::PrepareNode(data, cells, quarter, nullptr) == 1);
    }
    cells.back() = UINT_MAX;
    world::TerrainCluster missing{origin, 3, 0};
    CHECK_THROWS_AS(terrain::PrepareNode(data, cells, missing, nullptr), std::runtime_error);
}

TEST_CASE("Terrain encodes the earlier merge on every pair of adjacent ratings",
          "[stage1][virtual-terrain]") {
    world::LandSurface land;
    auto& page = land.tiles[{127,127}];
    for (auto& s : page.samples) s.height = 32768;
    std::vector<unsigned> cells(256 * 256, UINT_MAX);
    cells.back() = 0;
    constexpr std::array<unsigned,6> offsets{0, 40, 72, 116, 232, 352};
    for (unsigned a = 0; a < offsets.size(); ++a) for (unsigned b = 0; b < offsets.size(); ++b) {
        CAPTURE(a, b);
        const unsigned ratings[]{a,b,b,a};
        for (unsigned q = 0; q < 4; ++q)
            page.samples[34 + (q & 1) * 16 + (q >> 1) * 16 * 33].height = std::uint16_t(32768 + offsets[ratings[q]]);
        const auto field = world::BuildVirtualTerrain(land, 60, 7);
        const auto layout = terrain::DrawClusters(field, cells);
        REQUIRE(layout.nodes.size() == 4);
        CHECK(layout.detailedPages.at(0) == std::max(a,b));
        for (unsigned q = 0; q < 4; ++q) {
            const auto actual = ChildRatings(layout.nodes[q]);
            CHECK((layout.nodes[q].origin & terrain::OriginMask) == field.clusters[q].origin);
            CHECK((layout.nodes[q].flags & 8191u) == field.clusters[q].flags);
            CHECK(ParentRatings(layout.nodes[q]) == SplitRatings{});
            for (unsigned side = 0; side < 5; ++side) {
                CAPTURE(q, side);
                const bool shared = side == 2 - (q & 1) || side == 4 - (q >> 1);
                CHECK(actual[side] == (shared ? std::min(a,b) : ratings[q]));
            }
        }
    }
}

TEST_CASE("A sixth terrain band protects its neighbours over four parent levels",
          "[stage1][virtual-terrain]") {
    world::LandSurface land;
    std::vector<unsigned> cells(256 * 256, UINT_MAX);
    for (int y = -16; y < 16; ++y) for (int x = -16; x < 16; ++x)
        for (auto& s : land.tiles[{x,y}].samples) s.height = 32768;
    land.tiles.at({0,0}).samples[34].height += 352;
    const auto data = world::BuildVirtualTerrain(land, 60, 7);
    for (unsigned i = 0; i < data.pages.size(); ++i) {
        const auto& p = data.pages[i];
        cells[(p.y + 128) * 256 + p.x + 128] = i;
    }
    const auto layout = terrain::DrawClusters(data, cells);
    CHECK(layout.detailedPages[cells[128 * 256 + 128]] == 5);
    std::array<unsigned,6> guarded{};
    for (const auto& node : layout.nodes) {
        const unsigned level = node.flags & 15;
        const unsigned rating = node.flags >> terrain::RatingShift;
        if (rating) {
            REQUIRE(level < guarded.size());
            CHECK(level + rating == 6);
            ++guarded[level];
        }
    }
    CHECK(guarded[1] == 1);
    CHECK(guarded[2] == 3);
    // Each of the three level-2 nodes can guard two sides. The two
    // neighbours share the south-west parent at level 3.
    CHECK(guarded[3] == 4);
    CHECK(guarded[4] == 4);
    CHECK(guarded[5] == 4);
}

TEST_CASE("Steep terrain protects the coarser patches that touch its two outer edges",
          "[stage1][virtual-terrain]") {
    world::LandSurface land;
    for (int y = -3; y <= 3; ++y) for (int x = -3; x <= 3; ++x)
        for (auto& s : land.tiles[{x,y}].samples) s.height = 32768;
    std::vector<unsigned> cells(256 * 256, UINT_MAX);
    const auto draw = [&] {
        const auto data = world::BuildVirtualTerrain(land, 60, 7);
        for (unsigned i = 0; i < data.pages.size(); ++i) {
            const auto& p = data.pages[i];
            cells[(p.y + 128) * 256 + p.x + 128] = i;
        }
        return terrain::DrawClusters(data, cells);
    };
    auto& samples = land.tiles.at({0,0}).samples;
    samples[34].height += 71; // 142 units at an interior diagonal midpoint.
    const auto before = draw();
    const unsigned id = cells[128 * 256 + 128];
    CHECK(before.detailedPages.at(id) == 1);
    ++samples[34].height;
    const auto one = draw();
    CHECK(one.detailedPages.at(id) == 2);
    const auto& leaf = one.nodes.at(4 * id);
    CHECK(ChildRatings(leaf) == SplitRatings{2,0,0,0,0});
    unsigned guards = 0;
    for (const auto& patch : one.nodes) {
        if ((patch.flags & 15u) != 2) continue;
        const int x = int((patch.origin & 65535u) / 32) - 128;
        const int y = int((patch.origin >> 16) / 32) - 128;
        const bool expected = (!x && !y) || (x == -1 && !y) || (!x && y == -1);
        CHECK((patch.flags >> terrain::RatingShift) == unsigned(expected));
        guards += expected;
    }
    CHECK(guards == 3);
    CHECK(ParentRatings(leaf) == SplitRatings{1,1,0,1,0});

    // The two steep children agree on their shared edge, leaving their
    // other edges at the earlier merge. A coarser spike reaches all four.
    samples[33 + 17].height -= 72;
    const auto pair = draw();
    CHECK(ChildRatings(pair.nodes[4 * id]) == SplitRatings{2,0,2,0,0});
    CHECK(ChildRatings(pair.nodes[4 * id + 1]) == SplitRatings{2,2,0,0,0});
    samples[2 * 33 + 2].height += 144;
    const auto coarse = draw();
    for (unsigned q = 0; q < 4; ++q) CHECK(ParentRatings(coarse.nodes[4 * id + q])[0] == 2);
}

TEST_CASE("Fine pages cover each selection boundary without exceeding the allocated range",
          "[stage1][virtual-terrain]") {
    // Probe both sides of every possible change in the integer cutoff,
    // including distances just above the end of the unpadded morph.
    for (int d2 = 4; d2 <= terrain::MaxDistanceSq.back(); ++d2) {
        const float d = 4096.f * std::sqrt(float(d2));
        const float edge = d / 1.00001f;
        for (float split : {std::nextafter(edge, 0.f), edge, std::nextafter(edge, d), d}) {
            if (d / split < 1.00001f) REQUIRE(terrain::PageDistanceSq(split) >= d2);
        }
    }
    CHECK(terrain::MaxDistanceSq == std::array{87, 225, 484, 1024, 2704, 7056});
    CHECK(terrain::PageDistanceSq(8192.f) == 4);
}

TEST_CASE("A steep terrain window cannot displace the native grid or overflow the page pool",
          "[stage1][virtual-terrain]") {
    for (float base : {8192.f, 10000.f, 18000.f, 24000.f, 35600.f, terrain::MaxSplit}) {
        const auto radii = terrain::SplitDistances(base);
        CHECK(radii[0] == base);
        for (unsigned i = 0; i < terrain::RangeCells.size(); ++i) {
            CAPTURE(base, i);
            CHECK(radii[i + 1] >= radii[i]);
            CHECK(radii[i + 1] <= float(terrain::RangeCells[i]) * 4096.f);
            // The coarser edge must be stationary even at the far end
            // of a full child diagonal, including the split guard.
            CHECK(radii[i + 1] * 1.00001f + std::sqrt(2.f) * 2048.f < 1.75f * radii[i]);
        }
    }
    world::LandSurface land;
    for (int y = -23; y <= 23; ++y) for (int x = -23; x <= 23; ++x) {
        auto& samples = land.tiles[{x,y}].samples;
        for (auto& sample : samples) sample.height = 32768;
        samples[34].height += 96;
    }
    const auto data = world::BuildVirtualTerrain(land, 60, 7);
    std::vector<unsigned> cells(256 * 256, UINT_MAX);
    for (unsigned i = 0; i < data.pages.size(); ++i) {
        const auto& p = data.pages[i];
        cells[(p.y + 128) * 256 + p.x + 128] = i;
    }
    std::vector<std::uint8_t> ratings(data.pages.size(), 1);
    CHECK_THROWS_AS(terrain::FitsPagePool(data.pages, std::span(ratings).subspan(1)), std::invalid_argument);
    ratings[cells[128 * 256 + 128]] = 2; // Inside the full 15-cell disk.
    CHECK(terrain::FitsPagePool(data.pages, ratings));
    std::ranges::fill(ratings, 2); // The entire 22-cell disk no longer fits.
    CHECK_FALSE(terrain::FitsPagePool(data.pages, ratings));
    const auto layout = terrain::DrawClusters(data, cells);
    CHECK(std::ranges::all_of(layout.detailedPages, [](auto r) { return r == 1; }));
    for (const auto& n : layout.nodes) {
        REQUIRE(std::ranges::max(ChildRatings(n)) <= 1);
        REQUIRE(std::ranges::max(ParentRatings(n)) <= 1);
    }
}

TEST_CASE("Dense cliffs keep the intermediate terrain range when it fits",
          "[stage1][virtual-terrain]") {
    // A 22-cell disk covers at most 47 by 29 pages here. A 32-cell
    // disk around the center includes more than the eye budget.
    world::LandSurface land;
    for (int y = -14; y <= 14; ++y) for (int x = -32; x <= 32; ++x) {
        auto& samples = land.tiles[{x,y}].samples;
        for (auto& sample : samples) sample.height = 32768;
        samples[34].height += 1024;
    }
    const auto data = world::BuildVirtualTerrain(land, 60, 7);
    std::vector<unsigned> cells(256 * 256, UINT_MAX);
    for (unsigned i = 0; i < data.pages.size(); ++i) {
        const auto& p = data.pages[i];
        cells[(p.y + 128) * 256 + p.x + 128] = i;
    }
    std::vector<std::uint8_t> ratings(data.pages.size(), 3);
    CHECK_FALSE(terrain::FitsPagePool(data.pages, ratings));
    std::ranges::fill(ratings, 2);
    REQUIRE(terrain::FitsPagePool(data.pages, ratings));
    const auto layout = terrain::DrawClusters(data, cells);
    CHECK(layout.detailedPages == ratings);
    for (unsigned i = 0; i < data.pages.size(); ++i) {
        const auto f = layout.nodes[4 * i].flags;
        REQUIRE((f >> terrain::RatingShift) == 2);
    }
}

TEST_CASE("Resident terrain shares exact borders only when the lattice saves space",
          "[stage1][virtual-terrain]") {
    // Use unique sample data on a rectangular array, including negative
    // coordinates. Shared edges must agree even at a missing neighbour.
    const auto verify = [](std::vector<world::LandCoord> cells, bool shared, unsigned count) {
        std::vector<world::TerrainPage> pages(cells.size());
        for (unsigned i = 0; i < pages.size(); ++i) {
            auto& page = pages[i];
            page.x = cells[i].first;
            page.y = cells[i].second;
            for (unsigned y = 0; y < 17; ++y) for (unsigned x = 0; x < 17; ++x) {
                const unsigned u = unsigned(page.x + 128) * 16 + x;
                const unsigned v = unsigned(page.y + 128) * 16 + y;
                auto& sample = page.samples[(y * 33 + x) * 2];
                sample.height = std::uint16_t(1 + (v * 4097 + u) % 65535);
                sample.normal = {std::int8_t(int(u % 255) - 127), std::int8_t(int(v % 255) - 127), 125};
                sample.color = {std::uint8_t(u), std::uint8_t(v), std::uint8_t((u + v) >> 8)};
            }
        }
        const auto packed = terrain::PackCoarsePages(pages);
        REQUIRE(packed.layout.shared == shared);
        REQUIRE(packed.samples.size() == count);
        CHECK(count <= pages.size() * 289);
        unsigned minX = 256, minY = 256;
        for (const auto& [x, y] : cells) {
            minX = std::min(minX, unsigned(x + 128));
            minY = std::min(minY, unsigned(y + 128));
        }
        if (shared) {
            REQUIRE(packed.layout.firstCell == minY * 256 + minX);
            CHECK(count % packed.layout.pitch == 0);
        }
        unsigned wrong = 0;
        for (unsigned i = 0; i < pages.size(); ++i) {
            const auto& page = pages[i];
            for (unsigned y = 0; y <= 32; ++y) for (unsigned x = 0; x <= 32; ++x) {
                // Odd samples read the preceding even vertex for their morph.
                const unsigned u = (unsigned(page.x + 128) * 32 + x) >> 1;
                const unsigned v = (unsigned(page.y + 128) * 32 + y) >> 1;
                const unsigned p = shared ? (v - minY * 16) * packed.layout.pitch + u - minX * 16
                                          : i * 289 + (y >> 1) * 17 + (x >> 1);
                if (p >= count || packed.samples[p] != page.samples[(y & ~1u) * 33 + (x & ~1u)]) ++wrong;
            }
        }
        CHECK(wrong == 0);
    };
    verify({}, false, 0);
    verify({{0,0}}, false, 289);
    verify({{127,127},{-128,-128}}, false, 2 * 289);
    verify({{-128,126},{-128,127}}, true, 17 * 33);
    // The biased X can exceed the sample pitch. Reconstructing the
    // origin from a flattened texel offset aliases cells here.
    verify({{127,127},{127,126}}, true, 17 * 33);
    verify({{126,127},{127,126},{126,126}}, false, 3 * 289);
    verify({{126,127},{127,127}}, true, 33 * 17);
    verify({{0,0},{-1,0},{0,-1},{-1,-1}}, true, 33 * 33);
    std::vector<world::LandCoord> ring;
    for (int x = -4; x < 1; ++x) for (int y = 5; y < 10; ++y)
        if (x != -2 || y != 7) ring.emplace_back(x, y);
    verify(ring, true, 81 * 81);
}

TEST_CASE("Resident terrain packs both height banks losslessly or uses full samples",
          "[stage1][virtual-terrain]") {
    constexpr unsigned bank = 1u << 18;
    std::vector<world::LandSample> samples(4 * bank + 3);
    // Both banks see all possible indices, then repeat with different
    // heights. The final 32-bit word shares its slot with padding.
    for (unsigned i = 0; i < samples.size(); ++i) {
        auto& s = samples[i];
        const unsigned id = i % bank;
        s.height = std::uint16_t((((i + i / (2 * bank)) & 8191u) << 3) | ((i / bank & 1u) << 2));
        s.normal = {-128, std::int8_t(int(id % 256) - 128), 127};
        s.color = {std::uint8_t(id), std::uint8_t(id >> 8), std::uint8_t(id >> 16)};
    }
    const auto packed = terrain::PackCoarsePalette(samples);
    const unsigned base = (unsigned(samples.size()) + 1) / 2;
    REQUIRE(packed.size() == base + 2 * bank);
    CHECK((packed[base - 1] >> 32) == 0);
    unsigned wrong = 0;
    for (unsigned i = 0; i < samples.size(); ++i) {
        const auto code = std::uint32_t(packed[i / 2] >> ((i & 1) * 32));
        const auto height = (code >> 16) & 0xfffcu;
        const auto channels = packed[base + (code & 0x7ffffu)];
        if (height != samples[i].height || std::bit_cast<world::LandSample>(channels | height) != samples[i]) ++wrong;
    }
    CHECK(wrong == 0);
    CHECK(terrain::PackCoarsePalette(std::span(samples).first(4 * bank + 1)).empty());
    samples.back().height = 2;
    CHECK(terrain::PackCoarsePalette(samples).empty());
    samples.back().color[2] = 255;
    for (const auto height : {8u, 12u}) {
        samples.back().height = std::uint16_t(height);
        CHECK(terrain::PackCoarsePalette(samples).empty());
    }
}

TEST_CASE("Shared terrain normal maps leave all 18 bits for lossless Z and tint",
          "[stage1][virtual-terrain]") {
    constexpr unsigned entries = 1u << 18;
    std::vector<world::LandSample> samples(entries + 3);
    for (unsigned i = 0; i < samples.size(); ++i) {
        auto& s = samples[i];
        s.height = std::uint16_t(i << 2);
        const unsigned key = i % entries;
        s.normal = {std::int8_t(int(i / entries) - 128), 127, std::int8_t(int(key & 255u) - 128)};
        s.color = {std::uint8_t(key >> 8), std::uint8_t(key >> 16), 255};
    }
    const auto packed = terrain::PackCoarseColors(samples);
    const unsigned base = unsigned(samples.size()) + 1;
    REQUIRE(packed.size() == base + entries);
    CHECK(packed[base - 1] == 0);
    unsigned wrong = 0;
    for (unsigned i = 0; i < samples.size(); ++i) {
        const auto word = packed[i];
        const auto s = std::bit_cast<std::array<std::uint32_t, 2>>(samples[i]);
        if (((word >> 16) & 0xfffcu) != samples[i].height ||
            packed[base + (word & 0x3ffffu)] != s[1]) ++wrong;
    }
    CHECK(wrong == 0);
    // An exact-fit table must cost less than raw samples, including padding.
    CHECK(terrain::PackCoarseColors(std::span(samples).first(entries + 1)).empty());
    CHECK(terrain::PackCoarseColors({}).empty());
    samples.back().height |= 2;
    CHECK(terrain::PackCoarseColors(samples).empty());
    samples.back().height = 4;
    samples.back().color[2] = 0;
    CHECK(terrain::PackCoarseColors(samples).empty());
}

TEST_CASE("Streamed terrain pages preserve heights, signed normals and tint at every odd sample",
          "[stage1][virtual-terrain]") {
    world::TerrainPage page{};
    terrain::FinePage fine;
    // Reuse the same upload storage, including its last row and column.
    for (unsigned seed : {1u, 29001u}) {
        for (unsigned i = 0; i < page.samples.size(); ++i) {
            auto& s = page.samples[i];
            s.height = std::uint16_t(seed + i);
            s.normal = {std::int8_t(int(i % 255) - 127), -127, 126};
            s.color = {std::uint8_t(i), std::uint8_t(i / 256), std::uint8_t(seed)};
        }
        terrain::PackFinePage(page, fine);
        unsigned mismatches = 0;
        std::array<bool, 800> visited{};
        for (unsigned y = 0; y <= 32; ++y) for (unsigned x = 0; x <= 32; ++x) {
            if (((x | y) & 1) == 0) continue;
            const unsigned index = (y >> 1) * 49 + ((y & 1) ? 16 + x : (x >> 1));
            if (index >= fine.size() || visited[index] || fine[index] != page.samples[y * 33 + x]) {
                ++mismatches;
                continue;
            }
            visited[index] = true;
        }
        CHECK(mismatches == 0);
        CHECK(std::ranges::all_of(visited, [](bool v) { return v; }));
    }
}

TEST_CASE("Row storage preserves the original terrain page and every packed sample",
          "[stage1][synthetic][virtual-terrain]") {
    using namespace snan::viewer::terrain;
    const std::array cells{2u, ~0u, 0u, 3u, 1u};
    std::vector<unsigned> source;
    const auto order = RowPages(cells, 4, source);
    REQUIRE(order == std::vector<unsigned>{2, 0, 3, 1});
    REQUIRE(source == std::vector<unsigned>{1, 3, 0, 2});

    std::vector<world::TerrainPage> pages(4);
    for (unsigned i = 0; i < pages.size(); ++i) {
        unsigned step = 0;
        for (auto& sample : pages[i].samples) {
            sample.height = std::uint16_t(32768 + 4 * step++);
            sample.color.fill(std::uint8_t(110 + i));
        }
    }
    const auto data = PackFineColors(pages, order);
    REQUIRE(data.codes.size() == pages.size());
    for (unsigned i = 0; i < pages.size(); ++i) {
        FinePage raw;
        PackFinePage(pages[order[source[i]]], raw);
        FinePage reference;
        PackFinePage(pages[i], reference);
        CHECK(reference == raw);
        const auto& codes = data.codes[source[i]];
        unsigned wrong = 0;
        for (unsigned j = 0; j < raw.size(); ++j) {
            const auto& pair = codes[j / 2];
            const auto geom = pair[(j % 2) * 2];
            const auto index = ((geom & 3) << 16) | ((pair[1] >> (16 * (j % 2))) & 65535);
            const auto color = data.colors.at(index - world::TerrainCells * world::TerrainCells);
            const auto sample = std::bit_cast<world::LandSample>(std::array{geom & ~3u, color});
            wrong += sample != reference[j];
        }
        CHECK(wrong == 0);
    }
    CHECK(PackFineColors(pages, std::array{0u, 4u, 1u, 2u}).codes.empty());
    CHECK(PackFineColors(pages, std::array{1u, 2u}).codes.empty());
    pages[3].samples[1].height |= 1;
    CHECK(PackFineColors(pages, order).codes.empty());
    CHECK_THROWS(RowPages(std::array{0u, 0u}, 2, source));
    CHECK_THROWS(RowPages(std::array{0u, 2u}, 2, source));
    CHECK_THROWS(RowPages(std::array{0u, ~0u}, 2, source));
}

TEST_CASE("Terrain transfers split at gaps in either buffer, pinned slots and wrap",
          "[stage1][synthetic][virtual-terrain]") {
    using Pool = terrain::PagePool<6, 0>;
    Pool pool;
    std::vector<unsigned> map(12, 0x5555ffffu);
    const std::vector<unsigned> data{10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21};
    std::array<unsigned, 6> gpu{};
    std::vector<unsigned> writes;
    const auto submit = [&](unsigned dst, std::span<const unsigned> run) {
        REQUIRE(dst + run.size() <= gpu.size());
        std::copy(run.begin(), run.end(), gpu.begin() + dst);
        writes.push_back(dst * 10 + unsigned(run.size()));
    };
    const auto fill = [&](std::initializer_list<unsigned> requests, unsigned expected) {
        pool.reset();
        writes.clear();
        for (unsigned i : requests) pool.request(i, map);
        unsigned uploaded = 0;
        REQUIRE(pool.fill(map, uploaded, std::span(data), [](unsigned i, unsigned) { return i; }, submit));
        REQUIRE(uploaded == expected);
        for (unsigned i : requests) {
            REQUIRE(Pool::index(map[i]) < gpu.size());
            CHECK(gpu[Pool::index(map[i])] == data[i]);
        }
        for (auto word : map) CHECK((word >> 16) == 0x5555u);
    };
    fill({0, 1, 1, 4, 5}, 4);
    CHECK(writes == std::vector<unsigned>{2, 22});
    fill({1, 5, 6, 7, 8, 9}, 4);
    CHECK(writes == std::vector<unsigned>{42, 1, 21});
    CHECK(pool.resident == 6);
    CHECK(map[0] == 0x5555ffffu);
    CHECK(map[4] == 0x5555ffffu);
    fill({8, 1, 9, 5, 6, 7}, 0);
    CHECK(writes.empty());
}

TEST_CASE("Terrain paint flushes full and partial runs before retrying a failed decode",
          "[stage1][synthetic][virtual-terrain]") {
    using Pool = terrain::PagePool<24, 16>;
    Pool pool;
    std::vector<unsigned> map(30, 0xffff0007u);
    std::vector<unsigned> scratch(terrain::UploadPages);
    std::array<unsigned, 24> gpu{};
    std::vector<unsigned> writes;
    const auto submit = [&](unsigned dst, std::span<const unsigned> run) {
        REQUIRE(dst + run.size() <= gpu.size());
        REQUIRE(run.size() <= scratch.size());
        std::copy(run.begin(), run.end(), gpu.begin() + dst);
        writes.push_back(unsigned(run.size()));
    };
    bool fail = true;
    const auto decode = [&](unsigned i, unsigned offset) {
        scratch.at(offset) = i + 100;
        return i == 19 && fail ? ~0u : offset;
    };
    const auto fill = [&] {
        pool.reset();
        for (unsigned i = 0; i < 23; ++i) pool.request(i, map);
        unsigned uploaded = 0;
        const bool ok = pool.fill(map, uploaded, std::span(scratch), decode, submit);
        CHECK(uploaded == (fail ? 19u : 4u));
        return ok;
    };
    REQUIRE_FALSE(fill());
    CHECK(writes == std::vector<unsigned>{16, 3});
    CHECK(pool.resident == 19);
    CHECK(map[19] == 0xffff0007u);
    CHECK(gpu[18] == 118);
    CHECK(gpu[19] == 0);
    fail = false;
    REQUIRE(fill());
    CHECK(writes == std::vector<unsigned>{16, 3, 4});
    for (unsigned i = 0; i < 23; ++i) {
        CHECK(map[i] == ((i << 16) | 7u));
        CHECK(gpu[i] == i + 100);
    }
}

TEST_CASE("Fine terrain pairs cover both word positions and the full 18-bit color address range",
          "[stage1][synthetic][virtual-terrain]") {
    using namespace snan::viewer::terrain;
    constexpr unsigned cells = world::TerrainCells * world::TerrainCells;
    constexpr unsigned capacity = (1u << 18) - cells;
    constexpr unsigned count = capacity / 400 + 1;
    std::vector<world::TerrainPage> pages(count);
    unsigned n = 0;
    for (auto& page : pages) {
        for (unsigned y = 0; y <= 32; ++y) for (unsigned x = 0; x <= 32; ++x) {
            // Even samples do not participate. An unencodable one must
            // not disable the fine format.
            auto& sample = page.samples[y * 33 + x];
            sample.height = 1;
            if (!((x | y) & 1)) continue;
            const unsigned height = (1u + n % 16383u) * 4u;
            const unsigned xy = n * 7919u << 16;
            const unsigned color = (n % capacity) * 0x10201u;
            sample = std::bit_cast<world::LandSample>(std::array{height | xy, color});
            ++n;
        }
    }
    const auto packed = PackFineColors(pages);
    REQUIRE(packed.codes.size() == pages.size());
    REQUIRE(packed.colors.size() == capacity);
    unsigned mismatches = 0, top = 0;
    for (unsigned i = 0; i < pages.size(); ++i) {
        FinePage raw;
        PackFinePage(pages[i], raw);
        for (unsigned k = 0; k < raw.size(); ++k) {
            const auto& words = packed.codes[i][k / 2];
            const unsigned geom = k % 2 ? words[2] : words[0];
            const unsigned index = ((geom & 3) << 16) | ((words[1] >> (k % 2 * 16)) & 65535);
            top = std::max(top, index);
            const auto sample = std::bit_cast<world::LandSample>(std::array{geom & ~3u, packed.colors.at(index - cells)});
            mismatches += sample != raw[k];
        }
    }
    CHECK(mismatches == 0);
    CHECK(top == (1u << 18) - 1);
    // A single extra color at the end must discard the entire trial.
    pages.back().samples[32 * 33 + 31].color.fill(255);
    pages.back().samples[32 * 33 + 31].normal[2] = -1;
    const auto full = PackFineColors(pages);
    CHECK(full.codes.empty());
    CHECK(full.colors.empty());
}

TEST_CASE("Fine terrain retains raw samples when the palette costs too much or height bits are needed",
          "[stage1][synthetic][virtual-terrain]") {
    using namespace snan::viewer::terrain;
    CHECK(PackFineColors({}).codes.empty());
    world::TerrainPage page{};
    for (auto& s : page.samples) {
        s.height = 32768;
        s.normal = {-128, 127, -127};
        s.color = {0, 0, 0};
    }
    const std::span pages(&page, 1);
    auto& last = page.samples[32 * 33 + 31];
    for (const auto h : std::array<std::uint16_t, 4>{32769, 32770, 32771, 65535}) {
        last.height = h;
        CHECK(PackFineColors(pages).codes.empty());
    }
    last.height = 65532;
    CHECK(PackFineColors(pages).codes.size() == 1);
    unsigned n = 0;
    for (unsigned y = 0; y <= 32; ++y) for (unsigned x = 0; x <= 32; ++x) {
        if (!((x | y) & 1) || n >= 398) continue;
        auto& s = page.samples[y * 33 + x];
        ++n;
        s.color = {std::uint8_t(n), std::uint8_t(n >> 8), 0};
    }
    CHECK(PackFineColors(pages).colors.size() == 399);
    last.color[2] = 1;
    CHECK(PackFineColors(pages).codes.empty()); // 400 entries save no bytes.
}

TEST_CASE("Terrain culling bounds use the exact drawn lattice and include child borders",
          "[stage1][virtual-terrain]") {
    world::LandSurface land;
    auto& page = land.tiles[{-128,127}];
    for (auto& sample : page.samples) sample.height = 32768;
    page.samples[1 * 33 + 1].height = 2;
    page.samples[7 * 33 + 8].height = 65535; // both southern children, not the parent
    page.samples[8 * 33 + 8].height = 32760; // all four children
    page.samples[16 * 33 + 16].height = 32776; // all four parents
    page.samples[15 * 33 + 3].height = 32750;
    page.samples[32 * 33 + 32].height = 1; // last vertex in the page
    std::vector<unsigned> cells(256 * 256, UINT_MAX);
    cells[255 * 256] = 0;
    const auto data = world::BuildVirtualTerrain(land, 60, 7);
    const auto layout = terrain::DrawClusters(data, cells);
    REQUIRE(layout.children.size() == 4);
    const auto pack = [](unsigned lo, unsigned hi) { return lo | (hi << 16); };
    CHECK(data.clusters[0].heights == pack(2, 65535));
    CHECK(layout.nodes[0].heights == pack(32760, 32776));
    CHECK(layout.children[0][0] == pack(2, 65535));
    CHECK(layout.children[0][1] == pack(32760, 65535));
    CHECK(layout.children[0][2] == pack(32750, 32768));
    CHECK(layout.children[0][3] == pack(32760, 32776));
    CHECK(layout.nodes[3].heights == pack(1, 32776));
    CHECK(layout.children[3][3] == pack(1, 32768));
    CHECK(terrain::QueueCapacity(1) == 16);
    CHECK(terrain::QueueCapacity(terrain::MaxPages) == 16 * terrain::MaxPages);
    CHECK(terrain::QueueCapacity(terrain::MaxPages + 1) == 16 * terrain::MaxPages + 4);
}

namespace {
// The old and new squares overlap. Compare each with the same complete
// heightfield under a perspective camera, then check the arriving strip
// with and without the previous square's Hi-Z history. At the maximum
// split the loaded square and both exchanged strips are unmorphed.
void CheckMovingGridDepth(D3D11NaniteRenderer& renderer, VirtualTerrainPass& terrain) {
    Camera eye;
    eye.forward = {0,0,-1};
    eye.up = {0,1,0};
    const auto w = renderer.Width(), h = renderer.Height();
    const double focal = .5 * h / std::tan(.5 * eye.fovYRadians);
    const auto draw = [&](std::optional<world::LandCoord> grid, bool hiz) {
        TerrainView view;
        view.grid = grid;
        terrain.SetView(view);
        RenderSettings drawSettings;
        drawSettings.enableHiZ = hiz;
        drawSettings.enableGrass = false;
        drawSettings.errorThresholdPx = .125f;
        renderer.RenderFrame(eye, drawSettings);
        std::vector<float> result;
        REQUIRE(renderer.ReadbackDepth(result));
        REQUIRE(result.size() == size_t(w) * h);
        REQUIRE(terrain.Readback(renderer.Context()).firstSplit == terrain::MaxSplit);
        return result;
    };
    const world::LandCoord origin{0,0};
    for (int y = -1; y <= 1; ++y) for (int x = -1; x <= 1; ++x) {
        if (!x && !y) continue;
        CAPTURE(x,y);
        const world::LandCoord next{x,y};
        eye.position = {2048.f + float(x) * 4863.f, 2048.f + float(y) * 4863.f, 34000.f};
        renderer.InvalidateHiZHistory();
        const auto full = draw(std::nullopt, true);
        const auto old = draw(origin, true);
        const auto moved = draw(next, true);
        CHECK(std::ranges::equal(moved, draw(next, false)));
        unsigned errors = 0, entered = 0, left = 0, exterior = 0;
        for (size_t i = 0; i < full.size(); ++i) {
            const auto d = full[i];
            if (!d) {
                errors += old[i] != 0 || moved[i] != 0;
                continue;
            }
            const double z = double(eye.zNear) * eye.zFar / (eye.zNear + double(d) * (eye.zFar - eye.zNear));
            const double px = eye.position.x + (double(i % w) + .5 - .5 * w) * z / focal;
            const double py = eye.position.y - (double(i / w) + .5 - .5 * h) * z / focal;
            // Only classify ownership away from the rasterized edge.
            // Compare actual D32 samples exactly, without a depth epsilon.
            const auto margin = [px,py](world::LandCoord grid) {
                return 10240. - std::max(std::abs(px - (grid.first + .5) * 4096.),
                                         std::abs(py - (grid.second + .5) * 4096.));
            };
            const double a = margin(origin), b = margin(next);
            errors += old[i] > d || moved[i] > d;
            errors += a < -4 ? old[i] != d : a > 4 && old[i] == d;
            errors += b < -4 ? moved[i] != d : b > 4 && moved[i] == d;
            entered += a < -4 && b > 4;
            left += a > 4 && b < -4;
            exterior += a < -4 && b < -4;
        }
        CAPTURE(errors, entered, left, exterior);
        CHECK(entered > 0);
        CHECK(left > 0);
        CHECK(exterior > 0);
        CHECK(errors == 0);
    }
}
} // namespace

TEST_CASE("Virtual terrain cuts close sparse edges, cross cells and rescue teleport disocclusions",
          "[stage1][gpu][virtual-terrain]") {
    TerrainFiles files;
    // More cells than the geometry pool. Leave a gap and two single-cell
    // teeth in the frontier. Every shared edge has identical heights.
    world::LandSurface land;
    for (int y = -20; y <= 20; ++y) for (int x = -23; x <= 23; ++x) {
        if ((x == 9 && y < -4) || (x == -11 && y == 3) || (x == 23 && y % 3)) continue;
        auto& tile = land.tiles[{x,y}];
        for (int j = 0; j <= 32; ++j) for (int i = 0; i <= 32; ++i) {
            auto& v = tile.samples[j * 33 + i];
            const auto u = x * 32 + i, w = y * 32 + j;
            v.height = std::uint16_t(32768 + std::lround(200 * std::cos(u * .12) + 2800 * std::sin(w * .035)));
            // Force the four merges beginning at CELL (4,0) into the
            // longer band, with smooth terrain immediately to the west.
            if (u == 128 + w && (w == 1 || w == 2 || w == 4 || w == 8)) v.height += 1024;
            v.normal = {0,0,127};
        }
    }
    const auto path = files.folder / "world.svt";
    world::SaveVirtualTerrain(path, world::BuildVirtualTerrain(land, 60, 100));
    D3D11NaniteRenderer renderer;
    RendererConfig config;
    config.width = 513;
    config.height = 287;
    config.chunkCapacity = config.candidateCapacity = config.survivorCapacity = 1024;
    config.visibleTriangleCapacity = 4096;
    std::string error;
    REQUIRE(standaloneWarpOnly);
    REQUIRE(renderer.Initialize(config, &error));
    // This call passes through the statically linked renderer. Check the
    // actual device as well as the selection in the test translation unit.
    {
        CHECK((renderer.Device()->GetCreationFlags() & D3D11_CREATE_DEVICE_DEBUG) == 0);
        Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        REQUIRE(SUCCEEDED(renderer.Device()->QueryInterface(IID_PPV_ARGS(&dxgi))));
        REQUIRE(SUCCEEDED(dxgi->GetAdapter(&adapter)));
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter1;
        REQUIRE(SUCCEEDED(adapter.As(&adapter1)));
        DXGI_ADAPTER_DESC1 desc{};
        REQUIRE(SUCCEEDED(adapter1->GetDesc1(&desc)));
        CHECK((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0);
    }
    auto pass = VirtualTerrainPass::Load(renderer.Device(), StandaloneShaders(SNAN_SHADER_DIR), path, 60, 100);
    auto* terrain = pass.get();
    renderer.SetVirtualTerrain(std::move(pass));
    Camera camera;
    RenderSettings settings;
    settings.enableHiZ = settings.enableGrass = false;
    std::vector<float> depth;
    std::vector<world::TerrainCluster> cut;
    TerrainView view;
    view.auditHalfWidth = 256.f * config.width;
    view.auditCenter = {256.f,256.f};
    // The smallest eye disk and a distant 11x11 grid do not overlap.
    // A zoom within the same cell must fetch more pages. Zooming back
    // or repeating the wide range may reuse them without uploading.
    {
        const float saved = settings.errorThresholdPx;
        camera.position = {-1.f,-1.f,8500.f};
        view.grid.emplace(-12,-12);
        terrain->SetView(view);
        const auto draw = [&](float threshold) {
            settings.errorThresholdPx = threshold;
            renderer.RenderFrame(camera, settings);
            const auto snap = terrain->Readback(renderer.Context(), &cut);
            REQUIRE(renderer.ReadbackDepth(depth));
            const auto edges = terrain->ReadEdges(renderer.Context());
            const auto proof = CheckTerrainCoverage(terrain->Data(), view, cut, edges, depth, config.width, config.height);
            REQUIRE(proof.passed());
            CHECK(proof.gridSamples == 5 * 4 * 4 * 9);
            return snap;
        };
        const auto minRange = draw(8.f);
        REQUIRE(minRange.firstSplit == 8192.f);
        CHECK(minRange.uploaded == terrain::DiskPages(2) + 121);
        CHECK(minRange.resident == minRange.uploaded);
        // Move to a disjoint disk, then return. All three windows fit,
        // so each page must be uploaded at most once across the trip.
        const auto home = camera.position;
        camera.position = {7.f * 4096.f, 5.f * 4096.f, 8500.f};
        const auto away = draw(8.f);
        CHECK(away.uploaded == terrain::DiskPages(2));
        CHECK(away.resident == minRange.resident + away.uploaded);
        camera.position = home;
        const auto returned = draw(8.f);
        CHECK(returned.uploaded == 0);
        CHECK(returned.resident == away.resident);
        // The isolated spike at (4,0) lies well outside the local
        // search square. It must arrive on the first long-range draw.
        camera.position = {-79.f * 4096.f, 0.f, 8500.f};
        const auto remote = draw(.125f);
        CHECK(remote.uploaded == 1);
        CHECK(remote.resident == returned.resident + 1);
        CHECK(draw(.125f).uploaded == 0);
        camera.position = home;
        const auto expanded = draw(.125f);
        REQUIRE(expanded.firstSplit == terrain::MaxSplit);
        CHECK(expanded.uploaded > 0);
        CHECK(expanded.resident == remote.resident + expanded.uploaded);
        const auto shrink = draw(8.f);
        const auto repeat = draw(.125f);
        CHECK(shrink.uploaded == 0);
        CHECK(repeat.uploaded == 0);
        settings.errorThresholdPx = saved;
    }
    // Include the two extreme diagonal clamps, with disjoint full-detail
    // windows around the camera and around the native grid.
    struct Focus { float x, y; int grid; };
    for (const auto [x, y, grid] : {Focus{-1.f,-1234.f,-1}, {1.f,-1234.f,0}, {69000.f,-1234.f,1},
                                   {69000.f,69000.f,1}, {-65536.f,-65536.f,0}, {-65536.f,-1234.f,0}, {1.f,-1234.f,0}}) {
        CAPTURE(x, y, grid);
        view.grid.emplace(grid,0);
        camera.position = {x,y,8500.f};
        terrain->SetView(view);
        renderer.RenderFrame(camera, settings);
        REQUIRE(renderer.ReadbackDepth(depth));
        const auto stats = terrain->Readback(renderer.Context(), &cut);
        CHECK(stats.resident <= terrain::MaxPages);
        CHECK(stats.uploaded <= terrain::MaxPages);
        CHECK(cut.size() <= terrain::QueueCapacity(unsigned(land.tiles.size())));
        // Cross-check the indirect queue against LAND directly. Reversing
        // the four child ranges can otherwise pass a top-down seam audit.
        unsigned wrongBounds = 0;
        for (const auto& patch : cut) {
            const unsigned step = 1u << (patch.flags & 255);
            const unsigned ox = patch.origin & 65535, oy = patch.origin >> 16;
            unsigned lo = 65535, hi = 0;
            for (unsigned j = 0; j <= 8; ++j) for (unsigned i = 0; i <= 8; ++i) {
                const unsigned u = ox + i * step, v = oy + j * step;
                const unsigned cx = (u - unsigned(i == 8)) / 32, cy = (v - unsigned(j == 8)) / 32;
                const auto& tile = land.tiles.at({int(cx) - 128, int(cy) - 128});
                const unsigned h = tile.samples[(v - cy * 32) * 33 + u - cx * 32].height;
                lo = std::min(lo, h);
                hi = std::max(hi, h);
            }
            wrongBounds += patch.heights != (lo | (hi << 16));
        }
        CHECK(wrongBounds == 0);
        CHECK(stats.paintResident == 0);
        CHECK(stats.paintUploaded == 0);
        auto edges = terrain->ReadEdges(renderer.Context());
        const auto proof = CheckTerrainCoverage(terrain->Data(), view, cut, edges, depth, config.width, config.height);
        CAPTURE(proof.mixed, proof.gridSamples, proof.seams, proof.badCoverage, proof.holes, proof.extras);
        REQUIRE(proof.passed());
        CHECK(proof.mixed > 0);
        CHECK(proof.gridSamples == 5 * 4 * 4 * 9);
        // Positive controls for the two independent checks.
        for (auto& edge : edges) for (auto& p : edge) p.z += 1.f;
        auto first = std::ranges::find_if(depth, [](float d) { return d > 0.f; });
        REQUIRE(first != depth.end());
        *first = 0.f;
        const auto damaged = CheckTerrainCoverage(terrain->Data(), view, cut, edges, depth, config.width, config.height);
        CHECK(damaged.seams >= proof.gridSamples);
        CHECK(damaged.holes == 1);
    }
    // With a fixed eye, moving the game grid may only
    // exchange the strips of cells that actually change ownership.
    // Compare the GPU cut and every morphed edge bit outside their union.
    const auto remainder = [&](world::LandCoord a, world::LandCoord b) {
        view.grid = a;
        terrain->SetView(view);
        renderer.RenderFrame(camera, settings);
        terrain->Readback(renderer.Context(), &cut);
        const auto edges = terrain->ReadEdges(renderer.Context());
        std::map<std::pair<UINT,UINT>, std::array<UINT,108>> outside;
        for (size_t i = 0; i < cut.size(); ++i) {
            const auto& patch = cut[i];
            const int x = int((patch.origin & 65535u) / 32) - 128;
            const int y = int((patch.origin >> 16) / 32) - 128;
            if (std::abs(x - b.first) <= 2 && std::abs(y - b.second) <= 2) continue;
            outside.emplace(std::pair{patch.origin, patch.flags}, std::bit_cast<std::array<UINT,108>>(edges[i]));
        }
        return outside;
    };
    for (const auto a : {world::LandCoord{-1,0}, {0,-1}, {-1,-1}, {1,0}, {0,1}, {1,1}, {-1,1}, {1,-1}}) {
        constexpr world::LandCoord b{0,0};
        // The engine can keep the old grid through the center of the
        // incoming cell. Exercise that point and a delayed handoff in
        // both directions. The camera is fixed across each grid swap.
        for (float lag : {-2048.f, 0.f, 512.f, 767.f}) {
            CAPTURE(a.first, a.second, lag);
            const auto from = [lag](int cell) {
                if (lag < 0) return cell > 0 ? 4096.f : 0.f;
                return 2048.f - float(cell) * lag;
            };
            camera.position = {from(a.first), from(a.second), 8500.f};
            const auto before = remainder(a,b);
            const auto after = remainder(b,a);
            REQUIRE(!before.empty());
            CHECK((before == after));
        }
    }
    CheckMovingGridDepth(renderer, *terrain);

    // Cross each merge threshold from four children to one parent. At
    // the threshold all four perimeters (including both internal lines)
    // must already lie on the parent's exact, unmorphed LAND lattice.
    // The spike produces 2051, 1028, 392.5 and 246.25 units per step
    // before truncation. Its first two levels use the longest range.
    // Its level-3 footprint protects the level-4 neighbour to the west
    // at the 32-cell radius.
    view.grid.reset();
    terrain->SetView(view);
    const float priorThreshold = settings.errorThresholdPx;
    struct Merge { float errorPx, base; unsigned start; std::array<float,4> splits; };
    for (const auto& [errorPx, base, start, splits] : {
             Merge{8.f,8192.f,0u,{8192.f,8192.f,8192.f,8192.f}},
             Merge{.125f,38400.f,0u,{38400.f,38400.f,38400.f,131072.f}},
             Merge{.125f,38400.f,128u,{344064.f,344064.f,212992.f,131072.f}}}) {
        settings.errorThresholdPx = errorPx;
        for (unsigned level = 1; level <= 4; ++level) for (bool merged : {false, true}) {
            CAPTURE(errorPx, level, merged, start);
            const unsigned step = 1u << level;
            const float distance = splits[level - 1] * float(step / 2);
            // The selector leaves a small guard between the end of the
            // morph and the merge. Move beyond it only for the parent.
            camera.position = {float(start * 128) - (distance + (merged ? 16.f : 0.f)),0.f,8500.f};
            renderer.RenderFrame(camera, settings);
            const auto stats = terrain->Readback(renderer.Context(), &cut);
            REQUIRE(stats.firstSplit == base);
            const auto edges = terrain->ReadEdges(renderer.Context());
            REQUIRE(edges.size() == cut.size());
            unsigned found = 0, mismatched = 0;
            for (size_t i = 0; i < cut.size(); ++i) {
                const auto& patch = cut[i];
                const unsigned x = (patch.origin & 65535) - 4096u;
                const unsigned y = (patch.origin >> 16) - 4096u;
                if (x - start >= 8 * step || y >= 8 * step) continue;
                REQUIRE((patch.flags & 255) == (merged ? level : level - 1));
                ++found;
                for (unsigned k = 0; k < 36; ++k) {
                    const unsigned side = k / 9;
                    const unsigned offset = (side & 1) * 8;
                    const auto coord = [&](unsigned n) { return (merged ? n : n / 2) * step; };
                    const unsigned u = x + coord(side < 2 ? offset : k % 9);
                    const unsigned v = y + coord(side < 2 ? k % 9 : offset);
                    const auto& page = land.tiles.at({int(u / 32), int(v / 32)});
                    const auto h = page.samples[(v % 32) * 33 + u % 32].height;
                    const auto& p = edges[i][k];
                    if (p.x != float(u * 128) || p.y != float(v * 128) ||
                        p.z != float((int(h) - 32768) * 2)) ++mismatched;
                }
            }
            CHECK(found == (merged ? 1u : 4u));
            CHECK(mismatched == 0);
        }
    }
    settings.errorThresholdPx = priorThreshold;
    terrain->SetView({});
    camera.position = {0,-41000,7250};
    camera.forward = {0,1,-.15f};
    renderer.RenderFrame(camera, settings);
    std::vector<float> reference;
    REQUIRE(renderer.ReadbackDepth(reference));
    REQUIRE(std::ranges::any_of(reference, [](float d) { return d > 0.f; }));
    settings.enableHiZ = true;
    Camera earlier = camera;
    earlier.position = {7000,-23000,6100};
    renderer.RenderFrame(earlier, settings);
    renderer.RenderFrame(camera, settings);
    REQUIRE(renderer.ReadbackDepth(depth));
    CHECK(std::ranges::equal(reference, depth));
    const auto stats = terrain->Readback(renderer.Context());
    CHECK(stats.deferred > 0);
    CHECK(stats.rescued > 0);
    renderer.SetVirtualTerrain({});
    renderer.RenderFrame(camera, settings);
    REQUIRE(renderer.ReadbackDepth(depth));
    CHECK(std::ranges::all_of(depth, [](float d) { return d == 0.f; }));
}

namespace {
template<class T>
std::vector<T> ReadTerrainPixels(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* texture) {
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    REQUIRE(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &staging)));
    context->CopyResource(staging.Get(), texture);
    std::vector<T> pixels(std::size_t(desc.Width) * desc.Height);
    D3D11_MAPPED_SUBRESOURCE map{};
    REQUIRE(SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map)));
    const auto* src = static_cast<const std::uint8_t*>(map.pData);
    for (UINT y = 0; y < desc.Height; ++y)
        std::memcpy(pixels.data() + y * desc.Width, src + y * map.RowPitch, desc.Width * sizeof(T));
    context->Unmap(staging.Get(), 0);
    return pixels;
}

template<class T>
T ReadTerrainPixel(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* texture) {
    return ReadTerrainPixels<T>(device, context, texture).front();
}

// A flat nine-cell cut with a one-texel occluder isolates the history
// query. A box wholly outside the previous viewport must never sample
// its border. In the current view these patches are all in the frustum.
void CheckTerrainHistory(D3D11NaniteRenderer& renderer, ID3D11RenderTargetView* target,
                         ID3D11DepthStencilView* dsv, ID3D11DepthStencilState* state) {
    using Microsoft::WRL::ComPtr;
    auto* device = renderer.Device();
    auto* context = renderer.Context();
    D3D11_TEXTURE2D_DESC desc{1, 1, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0},
                              D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE};
    const auto depth = [&](float sample) {
        const D3D11_SUBRESOURCE_DATA pixel{&sample, sizeof(sample), 0};
        ComPtr<ID3D11Texture2D> pyramid;
        ComPtr<ID3D11ShaderResourceView> srv;
        REQUIRE(SUCCEEDED(device->CreateTexture2D(&desc, &pixel, &pyramid)));
        REQUIRE(SUCCEEDED(device->CreateShaderResourceView(pyramid.Get(), nullptr, &srv)));
        return srv;
    };
    const auto occluder = depth(1.f);
    const auto empty = depth(0.f);

    // The cooker requires a ring of neighbours before merging a cell.
    // Only the center of this 3x3 has a level-2 parent.
    TerrainFiles files;
    world::LandSurface land;
    for (int y = -1; y <= 1; ++y) for (int x = -1; x <= 1; ++x) {
        auto& tile = land.tiles[{x, y}];
        for (auto& v : tile.samples) {
            v.height = 32768;
            v.normal = {0, 0, 127};
        }
    }
    const auto path = files.folder / "world.svt";
    const auto geometry = world::BuildVirtualTerrain(land, 60, 100);
    REQUIRE(geometry.clusters.size() == 9 * 4 + 1);
    world::SaveVirtualTerrain(path, geometry);
    auto terrain = VirtualTerrainPass::Load(device, StandaloneShaders(SNAN_SHADER_DIR), path, 60, 100);
    terrain->SetView({});
    NaniteFrameConstants frame{};
    frame.cameraPos = {1024, 1024, 1300};
    frame.screenWidth = frame.screenHeight = frame.projY = frame.errorThresholdPx = 1.f;
    frame.reverseZ = frame.hizMipCount = 1;
    frame.viewProj._43 = .5f;
    frame.viewProj._44 = 1;
    const D3D11_BUFFER_DESC cb{sizeof(frame), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    ComPtr<ID3D11Buffer> constants;
    REQUIRE(SUCCEEDED(device->CreateBuffer(&cb, nullptr, &constants)));
    unsigned count = 9 * 16;
    const auto deferred = [&](float x, float y, float z, float dz = 0.f, float dw = 0.f) {
        frame.prevViewProj = frame.viewProj;
        frame.prevViewProj._41 = x;
        frame.prevViewProj._42 = y;
        frame.prevViewProj._43 = z;
        frame.prevViewProj._33 = dz;
        frame.prevViewProj._34 = dw;
        context->UpdateSubresource(constants.Get(), 0, nullptr, &frame, 0, 0);
        REQUIRE(terrain->Draw(context, false, occluder.Get(), &target, 1, dsv, state, {0, 0, 1, 1, 0, 1},
                             constants.Get(), frame, {}));
        const auto stats = terrain->Readback(context);
        REQUIRE(stats.first + stats.deferred == count);
        return stats.deferred;
    };
    CHECK(deferred(0, 0, .5f) == 0);
    frame.prevHiZValid = 1;
    CHECK(deferred(0, 0, .5f) == count);
    for (float side : {-1.f, 1.f}) {
        CAPTURE(side);
        CHECK(deferred(side, 0, .5f) == count);
        CHECK(deferred(0, side, .5f) == count);
        CHECK(deferred(side * 1.25f, 0, .5f) == 0);
        CHECK(deferred(0, side * 1.25f, .5f) == 0);
    }
    // Flat LAND has z = 0 with a one-unit bound on either side.
    CHECK(deferred(0, 0, .5f, .25f) == count);
    CHECK(deferred(0, 0, .5f, .75f) == 0);
    CHECK(deferred(0, 0, -4.f, 0.f, 2.f) == 0);

    // Even the nearest cell exceeds the fine split (8192), while
    // the center cell remains inside the second split (16384).
    frame.cameraPos.x = 18432.f;
    count = 9 * 4;
    CHECK(deferred(0, 0, .5f) == count);
    CHECK(deferred(1.25f, 0, .5f) == 0);
    CHECK(deferred(0, 0, .5f, .75f) == 0);

    // With no usable history rectangle, the 32 border patches draw
    // first. Only the center waits for current depth.
    frame.cameraPos.x = 120000.f;
    count = 32 + 1;
    frame.prevHiZValid = 0;
    CHECK(deferred(1.25f, 0, .5f) == 0);
    frame.prevHiZValid = 1;
    CHECK(deferred(0, 0, .5f) == count);
    CHECK(deferred(0, 0, .5f, .75f) == 1);
    CHECK(deferred(0, 0, -4.f, 0.f, 2.f) == 1);
    const auto rescued = [&](ID3D11ShaderResourceView* current) {
        REQUIRE(terrain->Draw(context, true, current, &target, 1, dsv, state, {0, 0, 1, 1, 0, 1},
                             constants.Get(), frame, {}));
        const auto stats = terrain->Readback(context);
        REQUIRE(stats.first == 32);
        REQUIRE(stats.deferred == 1);
        return stats.rescued;
    };
    for (float side : {-1.f, 1.f}) {
        CAPTURE(side);
        REQUIRE(deferred(1.25f * side, 0, .5f) == 1);
        CHECK(rescued(empty.Get()) == 1);
        REQUIRE(deferred(0, 1.25f * side, .5f) == 1);
        CHECK(rescued(occluder.Get()) == 0);
    }
    // The current projection crosses the near plane. Even a fully
    // covered pyramid cannot establish occlusion for this box.
    frame.viewProj._33 = .75f;
    REQUIRE(deferred(1.25f, 0, .5f) == 1);
    CHECK(rescued(occluder.Get()) == 1);

    // Measure the shader's actual motion on both sides of y = 0.
    // An odd vertex starts at x = 128 and collapses to x = 0.
    terrain->SetView({.auditHalfWidth = 2048.f});
    frame.prevHiZValid = 0;
    frame.viewProj._33 = 0;
    frame.cameraPos.y = 0;
    struct Sample { float distance96, expectedX; };
    constexpr Sample samples[]{
        {84, 128}, {85, 128}, {86.5f, 122}, {88, 104}, {90.5f, 64},
        {93, 24}, {94.5f, 6}, {96, 0}, {97, 0}
    };
    for (const auto [distance96, expectedX] : samples) {
        CAPTURE(distance96);
        frame.cameraPos.x = 128.f + 8192.f * (distance96 / 96.f);
        context->UpdateSubresource(constants.Get(), 0, nullptr, &frame, 0, 0);
        REQUIRE(terrain->Draw(context, false, empty.Get(), &target, 1, dsv, state, {0, 0, 1, 1, 0, 1},
                              constants.Get(), frame, {}));
        std::vector<world::TerrainCluster> cut;
        REQUIRE(terrain->Readback(context, &cut).firstSplit == 8192.f);
        const auto edges = terrain->ReadEdges(context);
        REQUIRE(edges.size() == cut.size());
        const auto vertex = [&](unsigned y, unsigned side) {
            const unsigned origin = 4096u | (y << 16);
            const auto patch = std::ranges::find(cut, origin, &world::TerrainCluster::origin);
            REQUIRE(patch != cut.end());
            REQUIRE((patch->flags & 255u) == 0);
            return edges[size_t(patch - cut.begin())][side * 9 + 1].x;
        };
        const float x = vertex(4096, 2);
        CHECK(x == vertex(4096 - 8, 3));
        if (distance96 <= 84 || distance96 >= 96)
            CHECK(x == expectedX);
        else
            CHECK(std::abs(x - expectedX) < .002f);
    }
}

// Exercise PSTerrainNative with the five actual EnsureNativeTargets formats.
// The installed shader checks separately compile the downstream lighting pass.
struct MaterialTargets {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> depth;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> dsv;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> state;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> textures[5];
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> targets[5];
    ID3D11RenderTargetView* views[5]{};
};
constexpr float materialClear[]{.25f, .25f, .25f, .25f};

MaterialTargets CreateMaterialTargets(ID3D11Device* device, ID3D11DeviceContext* context, UINT size) {
    MaterialTargets result;
    auto& [depth, dsv, state, textures, targets, views] = result;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = size;
    desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    desc.Format = DXGI_FORMAT_D32_FLOAT;
    REQUIRE(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &depth)));
    REQUIRE(SUCCEEDED(device->CreateDepthStencilView(depth.Get(), nullptr, &dsv)));
    D3D11_DEPTH_STENCIL_DESC ds{};
    ds.DepthEnable = TRUE;
    ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    ds.DepthFunc = D3D11_COMPARISON_GREATER;
    REQUIRE(SUCCEEDED(device->CreateDepthStencilState(&ds, &state)));
    context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 0, 0);

    constexpr DXGI_FORMAT formats[]{DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R16G16B16A16_SNORM,
                                    DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R16G16_FLOAT};
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    for (size_t i = 0; i < std::size(formats); ++i) {
        desc.Format = formats[i];
        REQUIRE(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &textures[i])));
        REQUIRE(SUCCEEDED(device->CreateRenderTargetView(textures[i].Get(), nullptr, &targets[i])));
        views[i] = targets[i].Get();
        context->ClearRenderTargetView(views[i], materialClear);
    }
    return result;
}

void CheckJoinedMaterials(D3D11NaniteRenderer& renderer, VirtualTerrainPass& terrain,
                          const Camera& camera, float threshold, const std::vector<float>& expected) {
    using namespace DirectX;
    auto* device = renderer.Device();
    auto* context = renderer.Context();
    constexpr UINT size = 512, x = 9, y = 5, extent = size + 16;
    REQUIRE(expected.size() == size * size);
    std::vector<float> shifted(extent * extent);
    for (UINT row = 0; row < size; ++row)
        std::copy_n(expected.begin() + row * size, size, shifted.begin() + (y + row) * extent + x);
    auto targets = CreateMaterialTargets(device, context, extent);

    // Offset the viewport when repeating the five-target material pass.
    // Convert its relative projection to world-space reverse Z.
    auto projection = camera.recorded->viewProj;
    const float scale = camera.zNear / (camera.zNear - camera.zFar);
    projection._23 = -scale;
    projection._43 = -scale * camera.zFar;
    NaniteFrameConstants frame{};
    const auto p = camera.position;
    XMStoreFloat4x4(&frame.viewProj, XMMatrixMultiply(XMMatrixTranslation(-p.x, -p.y, -p.z),
                                                     XMLoadFloat4x4(&projection)));
    frame.cameraPos = p;
    frame.projY = camera.recorded->projY;
    frame.zNear = camera.zNear;
    frame.zFar = camera.zFar;
    frame.screenWidth = frame.screenHeight = float(size);
    frame.errorThresholdPx = threshold;
    frame.reverseZ = 1;
    D3D11_BUFFER_DESC cb{sizeof(frame), D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER};
    D3D11_SUBRESOURCE_DATA data{&frame};
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants;
    REQUIRE(SUCCEEDED(device->CreateBuffer(&cb, &data, &constants)));
    REQUIRE(terrain.Draw(context, false, nullptr, targets.views, 5, targets.dsv.Get(), targets.state.Get(),
                         {x,y,size,size,0,1}, constants.Get(), frame, {}));
    const auto depth = ReadTerrainPixels<float>(device, context, targets.depth.Get());
    // Moving the viewport changes WARP's depth interpolation by up
    // to two ULPs. Coverage must agree exactly in both directions.
    const auto sameDepth = [](float a, float b) {
        if (a == 0 || b == 0) return a == b;
        return a > 0 && b > 0 && std::abs(std::bit_cast<int>(a) - std::bit_cast<int>(b)) <= 2;
    };
    const auto first = std::ranges::mismatch(depth, shifted, sameDepth).in1;
    CAPTURE(first - depth.begin());
    CHECK(first == depth.end());

    // Sky must keep the original clear value in every target. Covered
    // pixels write the landscape class, a vertical vertex normal and no glow,
    // extra tint or specular. The sampled normal and diffuse RGB can vary.
    const auto check = [&]<class T>(unsigned i, T mask, T value) {
        CAPTURE(i);
        const auto pixels = ReadTerrainPixels<T>(device, context, targets.textures[i].Get());
        const T clear = pixels.front();
        REQUIRE((clear & mask) != value);
        const auto mismatch = std::ranges::mismatch(pixels, shifted, [=](T pixel, float z) {
            return z == 0 ? pixel == clear : (pixel & mask) == value;
        });
        const auto index = mismatch.in1 - pixels.begin();
        CAPTURE(index);
        CHECK(mismatch.in1 == pixels.end());
    };
    check(0, 0xff000000u, 0xf2000000u);
    check(1, 0xffffffff00000000ull, 0ull);
    check(2, 0xffffffffu, 0u);
    check(3, 0xffffffffu, 0x00ffffffu);
    check(4, 0xffffffffu, 0u);
}

void CheckTerrainMaterials(D3D11NaniteRenderer& renderer, VirtualTerrainPass& terrain, std::uint32_t albedo,
                           VirtualTerrainPass& banks, VirtualTerrainPass& corner, VirtualTerrainPass& slope,
                           VirtualTerrainPass& rawSlope) {
    using Microsoft::WRL::ComPtr;
    auto* device = renderer.Device();
    auto* context = renderer.Context();
    auto [depth, dsv, state, textures, targets, views] = CreateMaterialTargets(device, context, 1);

    CheckTerrainHistory(renderer, views[0], dsv.Get(), state.Get());
    context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 0, 0);
    context->ClearRenderTargetView(views[0], materialClear);

    // The audit projection fixes this pixel at the same painted sample
    // as the center pixel of the ordinary top-down albedo pass.
    terrain.SetView({.auditHalfWidth = 4.f, .auditCenter = {1024, 1024}});
    NaniteFrameConstants frame{};
    frame.cameraPos = {1024, 1024, 1300};
    frame.screenWidth = frame.screenHeight = frame.projY = frame.errorThresholdPx = 1.f;
    frame.reverseZ = 1;
    D3D11_BUFFER_DESC cb{sizeof(frame), D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    D3D11_SUBRESOURCE_DATA data{&frame, 0, 0};
    ComPtr<ID3D11Buffer> constants;
    REQUIRE(SUCCEEDED(device->CreateBuffer(&cb, &data, &constants)));
    const auto draw = [&](unsigned count) {
        return terrain.Draw(context, false, nullptr, views, count, dsv.Get(), state.Get(), {0,0,1,1,0,1},
                            constants.Get(), frame, {});
    };
    CHECK_FALSE(draw(4));
    REQUIRE(draw(5));
    const auto color = ReadTerrainPixel<std::uint32_t>(device, context, textures[0].Get());
    for (int shift : {0, 8, 16})
        CHECK(std::abs(int((color >> shift) & 255u) - int((albedo >> shift) & 255u)) <= 1);
    CHECK((color >> 24) == 242);
    const auto normals = ReadTerrainPixel<std::array<std::int16_t, 4>>(device, context, textures[1].Get());
    CHECK(std::abs(normals[0]) < 256);
    CHECK(std::abs(normals[1]) < 256);
    CHECK(normals[2] == 0);
    CHECK(normals[3] == 0);
    CHECK(ReadTerrainPixel<std::uint32_t>(device, context, textures[2].Get()) == 0u);
    CHECK(ReadTerrainPixel<std::uint32_t>(device, context, textures[3].Get()) == 0x00ffffffu);
    CHECK(ReadTerrainPixel<std::uint32_t>(device, context, textures[4].Get()) == 0u);
    CHECK(ReadTerrainPixel<float>(device, context, depth.Get()) == .5f);

    // The northeast CELL alone has water above this flat patch. Eliminate
    // paint variation by sampling a constant snow-free macro tint from
    // beyond the detail range. Use the actual five-target material pass.
    frame.cameraPos = {0, 0, 40000};
    REQUIRE(SUCCEEDED(device->CreateBuffer(&cb, &data, constants.ReleaseAndGetAddressOf())));
    const auto checkBank = [&](VirtualTerrainPass& bank, float x, float y, float wet) {
        CAPTURE(x, y, wet);
        context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 0, 0);
        bank.SetView({.auditHalfWidth = 4.f, .auditCenter = {x, y}});
        REQUIRE(bank.Draw(context, false, nullptr, views, 5, dsv.Get(), state.Get(), {0,0,1,1,0,1},
                          constants.Get(), frame, {}));
        const auto pixel = ReadTerrainPixel<std::uint32_t>(device, context, textures[0].Get());
        const float dry = std::pow(128.f / 255.f, 1.f / 1.2f) * 255.f;
        constexpr float reduction[] = {.13f, .09f, .06f};
        for (unsigned c = 0; c < 3; ++c) {
            const float channel = float((pixel >> (8u * c)) & 255u);
            CHECK(std::abs(channel - dry * (1.f - reduction[c] * wet)) <= 1.f);
        }
        CHECK((pixel >> 24) == 242u);
        CHECK(ReadTerrainPixel<float>(device, context, depth.Get()) == .5f);
    };
    for (float side : {-1.f, 1.f}) {
        checkBank(banks, side * 128.f, 1024.f, side < 0 ? 0.f : 1.f);
        checkBank(banks, 1024.f, side * 64.f, side < 0 ? .25f : .75f);
        checkBank(banks, side * .25f, 1024.f, .5f);
        checkBank(banks, 1024.f, side * .25f, .5f);
        for (float other : {-1.f, 1.f}) checkBank(banks, side * .25f, other * .25f, .25f);
    }
    checkBank(banks, 0.f, 0.f, .25f);
    checkBank(banks, 4095.75f, 4095.75f, 1.f); // No adjacent LAND beyond either outer edge.
    // The top raster edge is inclusive. Exact samples must still use
    // the interior page when there is no CELL directly to the north.
    checkBank(banks, 1024.f, 4096.f, 1.f);
    checkBank(corner, 1024.f, 4096.f, 1.f);
    checkBank(corner, 127.f * 4096.f + 1024.f, 128.f * 4096.f, 0.f);
    checkBank(banks, 4095.75f, -.25f, .5f);    // One missing edge of the four-CELL stencil.
    // With only diagonal neighbours, both owners must contribute at
    // their shared corner. There is no blend towards an empty side.
    checkBank(corner, -.25f, -.25f, .5f);
    checkBank(corner,  .25f,  .25f, .5f);
    checkBank(corner,  .25f, 1024.f, 1.f);
    checkBank(corner, -.25f,-1024.f, 0.f);

    // A filtered SNORM view maps -128 and -127 to the same value.
    // Check that the geometric normal instead preserves both signed bytes.
    frame.cameraPos = {6144, 2048, 1024};
    REQUIRE(SUCCEEDED(device->CreateBuffer(&cb, &data, constants.ReleaseAndGetAddressOf())));
    const auto normalBytes = [&](VirtualTerrainPass& pass) {
        pass.SetView({.auditHalfWidth = 4.f, .auditCenter = {6144, 2048}});
        context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 0, 0);
        REQUIRE(pass.Draw(context, false, nullptr, views, 5, dsv.Get(), state.Get(), {0,0,1,1,0,1},
                          constants.Get(), frame, {}));
        const auto n = ReadTerrainPixel<std::array<std::int16_t, 4>>(device, context, textures[1].Get());
        CHECK(std::abs(int(n[2]) + 32767 * 128 / 319) < 8);
        CHECK(std::abs(int(n[3]) + 32767 * 127 / 319) < 8);
        CHECK(ReadTerrainPixel<float>(device, context, depth.Get()) == .5f);
        return pass.Readback(context).gpuBytes;
    };
    const auto packedBytes = normalBytes(slope);
    const auto rawBytes = normalBytes(rawSlope);
    // 33 x 17 even vertices, a padding word and two distinct Z/tint words.
    CHECK(rawBytes == packedBytes + 4 * (33 * 17 - 3));

    // This odd vertex lies between the resident 256-unit normal samples.
    // Fix XY at that vertex while varying distance and projected scale.
    // The two packed normals belong to the shaded and geometric surfaces.
    slope.SetView({.auditHalfWidth = 4.f, .auditCenter = {1152, 1152}});
    struct Sample { int red, normalX; };
    const auto sampleSlope = [&](float distance, float projY) {
        CAPTURE(distance, projY);
        frame.cameraPos = {1152, 1152, distance};
        frame.projY = projY;
        REQUIRE(SUCCEEDED(device->CreateBuffer(&cb, &data, constants.ReleaseAndGetAddressOf())));
        context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 0, 0);
        REQUIRE(slope.Draw(context, false, nullptr, views, 5, dsv.Get(), state.Get(), {0,0,1,1,0,1},
                           constants.Get(), frame, {}));
        const auto rgba = ReadTerrainPixel<std::uint32_t>(device, context, textures[0].Get());
        const auto n = ReadTerrainPixel<std::array<std::int16_t, 4>>(device, context, textures[1].Get());
        CHECK(std::abs(int(n[2]) - 32767 * 76 / (76 + 101)) < 8);
        CHECK(n[1] == 0);
        CHECK(n[3] == 0);
        CHECK(ReadTerrainPixel<float>(device, context, depth.Get()) == .5f);
        return Sample{int(rgba & 255u), int(n[0])};
    };
    // At the highest first split the normal transition spans 38,400 to
    // 76,800. A lower focal length moves it closer without moving the paint.
    const auto nearby = sampleSlope(8192, 1024);
    const auto startPaintFade = sampleSlope(20480, 1024);
    const auto halfPaintFade = sampleSlope(26624, 1024);
    const auto halfway = sampleSlope(57600, 1024);
    const auto distant = sampleSlope(76800, 1024);
    const auto halfLow = sampleSlope(24576, 1);
    const auto low = sampleSlope(32768, 1);
    const auto high = sampleSlope(32768, 1024);
    CHECK(nearby.normalX > 13500);
    CHECK(high.normalX > 13500);
    CHECK(halfway.normalX > 6500);
    CHECK(halfway.normalX < 9500);
    CHECK(halfLow.normalX > 6500);
    CHECK(halfLow.normalX < 9500);
    CHECK(distant.normalX == 0);
    CHECK(low.normalX == 0);

    // The dark half of the noise tile attenuates the far tint by 7%.
    // The same paint close to the native ground has no additional noise.
    const float dry = std::pow(128.f / 255.f, 1.f / 1.2f) * 255.f;
    CHECK(std::abs(float(nearby.red) - dry) < 1.f);
    CHECK(startPaintFade.red == nearby.red);
    CHECK(std::abs(float(halfPaintFade.red) - dry * .965f) < 1.f);
    CHECK(std::abs(float(distant.red) - dry * .93f) < 1.f);
    CHECK(low.red == distant.red);
    CHECK(high.red == distant.red);
}
} // namespace

TEST_CASE("Terrain paint specialization includes gaps and every reachable fallback",
          "[stage1][synthetic][virtual-terrain]") {
    using namespace snan::pipeline;
    world::LandSurface land;
    land.materials.emplace();
    land.diffuse[1] = "textures\\landscape\\moss.dds";
    land.materials->normal[1] = "textures\\landscape\\moss_n.dds";
    auto& tile = land.tiles[{0,0}];
    for (auto& sample : tile.samples) sample.height = 32768;
    for (auto& quad : tile.quads) quad.layers[0] = 1;
    const auto field = world::BuildVirtualTerrain(land, 60, 1234);
    const auto atlas = [&](AtlasKind kind) {
        SnanTextureAtlas a;
        a.kind = kind;
        a.sliceSize = 8;
        a.paths = {"", kind == AtlasKind::Diffuse ? land.diffuse.at(1) : land.materials->normal.at(1)};
        a.pixels.resize(a.TexelBytes(), 129);
        return a;
    };
    const auto inspect = [&] {
        TerrainFiles files;
        TerrainMaterialStats stats;
        auto data = BuildTerrainMaterials(land, field, atlas(AtlasKind::Diffuse), atlas(AtlasKind::Normal), stats);
        SaveTerrainMaterials(files.folder, field, data);
        TerrainPaintUsage usage;
        const auto loaded = LoadTerrainMaterials(files.folder, field, &usage);
        CHECK(loaded.pages == data.pages);
        return usage;
    };
    // The last vertex of the last quadrant is the only potential user
    // of the high slot. Counting populated layers would alias the gaps.
    auto& q = tile.quads.back();
    for (unsigned slot = 0; slot < 8; ++slot) {
        CAPTURE(slot);
        q.layers = {1};
        q.layers[slot] = 1;
        q.weights.back().fill(0);
        q.weights.back()[slot] = 64;
        const auto usage = inspect();
        CHECK(usage.layers == slot + 1);
        CHECK(usage.pairedMaps);
    }
    // A missing base may still carry the entire weight. Zero overlays
    // cannot, and the default dirt slice is absent from this atlas.
    tile.quads.front().layers[0] = 0;
    const auto absent = inspect();
    CHECK(absent.layers == 8);
    CHECK_FALSE(absent.pairedMaps);
}

TEST_CASE("Visible WRLD defaults extend the terrain cut without changing authored LAND or losing a native edge",
          "[stage1][synthetic][virtual-terrain]") {
    using namespace snan::pipeline;
    world::LandSurface land;
    auto& materials = land.materials.emplace();
    materials.defaults = world::LandDefaults{{-2, -2}, {2, 2}, 32768};
    land.diffuse[1] = "textures\\landscape\\dirt02.dds";
    land.diffuse[2] = "textures\\landscape\\rock.dds";
    const world::LandSample west{32800, {12, 0, 124}, {10, 30, 50}};
    const world::LandSample south{32800, {0, 12, 124}, {30, 50, 70}};
    land.tiles[{-1, 0}].samples.fill(west);
    land.tiles[{0, -1}].samples.fill(south);
    for (auto& q : land.tiles.at({0, -1}).quads) q.layers[0] = 2;
    materials.nativeEdges[{0, -1}] = {{16, 32775}};
    const auto raw = land.tiles;

    const auto field = world::BuildVirtualTerrain(land, 0x02001408, 1234);
    REQUIRE(field.pages.size() == 16);
    const auto page = [&](int x, int y) -> const world::TerrainPage& {
        const auto& result = field.pages.at(size_t((x + 2) * 4 + y + 2));
        REQUIRE(result.x == x);
        REQUIRE(result.y == y);
        return result;
    };
    const world::LandSample flat{32768, {0, 0, 127}};
    CHECK(page(-1, -1).samples[16 * 33 + 16] == flat);
    CHECK(page(-1, -1).samples[32 * 33 + 4] == west);
    CHECK(page(-1, -1).samples[4 * 33 + 32] == south);
    CHECK(page(-1, -1).samples.back() == west);
    CHECK(page(0, 0).samples.front() == west);
    CHECK(page(0, -1).samples[32 * 33] == west);
    CHECK(page(0, -1).samples[16] == south);
    CHECK(page(-1, 0).samples == raw.at({-1, 0}).samples);
    CHECK(land.tiles == raw);

    const auto atlas = [&](AtlasKind kind) {
        SnanTextureAtlas a;
        a.kind = kind;
        a.sliceSize = 8;
        a.paths = {""};
        if (kind == AtlasKind::Diffuse) a.paths = {"", land.diffuse.at(1), land.diffuse.at(2)};
        a.pixels.resize(a.TexelBytes(), 189);
        return a;
    };
    TerrainMaterialStats stats;
    const auto paint = [&](const world::VirtualTerrain& terrain) {
        return BuildTerrainMaterials(land, terrain, atlas(AtlasKind::Diffuse), atlas(AtlasKind::Normal), stats, 2);
    };
    const auto cooked = paint(field);
    REQUIRE(cooked.pages.size() == 16);
    REQUIRE(cooked.nativeEdges.size() == 1);
    CHECK((cooked.nativeEdges.front() == world::NativeTerrainHeight{9, 16, 32775}));
    CHECK(stats.missing == 60);
    CHECK(stats.bases == 4);
    CHECK(stats.water == 0);
    TerrainPaint detail;
    REQUIRE(cooked.pages[5].Decode(detail));
    CHECK(detail.quads[0].palette[0] == 1);
    CHECK(detail.quads[0].weights[10][0] == 255);
    REQUIRE(cooked.pages[9].Decode(detail));
    CHECK(detail.quads[0].palette[0] == 2);
    auto bad = field;
    bad.pages.front().x = -3;
    CHECK_THROWS(paint(bad));
    bad = field;
    bad.pages.pop_back();
    CHECK_THROWS(paint(bad));
    materials.defaults->minimum = {0, -2};
    CHECK_FALSE(world::TerrainDefaults(land));
    CHECK(world::BuildVirtualTerrain(land, 1, 2).pages.size() == 2);
    CHECK_THROWS(paint(field));

    // The block origin is WRLD-relative. Trailing unused blocks are omitted.
    materials.defaults = world::LandDefaults{{-52,-51}, {80,52}, 32768};
    land.tiles[{-52,-43}].samples.fill(flat);
    land.tiles[{31,44}].samples.fill(flat);
    const auto domain = world::TerrainDefaults(land);
    REQUIRE(domain);
    CHECK((domain->begin == world::LandCoord{-52,-51}));
    CHECK((domain->end == world::LandCoord{44,45}));
    CHECK(domain->Size() == 9216);
}

TEST_CASE("Terrain cooking keeps the same blocks and paint across worker counts",
          "[stage1][synthetic][virtual-terrain]") {
    using namespace snan::pipeline;
    world::LandSurface land;
    land.materials.emplace();
    land.diffuse[1] = "textures\\landscape\\dirt02.dds";
    land.diffuse[2] = "textures\\landscape\\snow.dds";
    land.materials->normal[2] = "textures\\landscape\\snow_n.dds";
    // Seven geometry blocks and fourteen paint groups. Both have a
    // partial tail, and three workers need a second geometry window.
    for (int x = -8; x <= 8; ++x) for (int y = -6; y <= 6; ++y) {
        auto& tile = land.tiles[{x, y}];
        for (int j = 0; j < 33; ++j) for (int i = 0; i < 33; ++i) {
            auto& sample = tile.samples[j * 33 + i];
            sample.height = uint16_t(32768 + (x * 32 + i) * 17 + (y * 32 + j) * 29);
            sample.normal = {0, 0, 127};
            sample.color[1] = uint8_t(x * 32 + i);
        }
        for (auto& q : tile.quads) {
            q.layers = {uint32_t(x != 0), 2};
            for (size_t i = 0; i < q.weights.size(); ++i)
                q.weights[i][1] = uint8_t(i + (y + 6) * 17);
        }
        if (x == y) land.materials->water[{x, y}] = float(y * 128);
        if (y == 0) land.materials->nativeEdges[{x, y}] = {{0, 20000}, {32, 20001}};
    }
    const auto atlas = [&](AtlasKind kind) {
        SnanTextureAtlas a;
        a.kind = kind;
        a.sliceSize = 8;
        if (kind == AtlasKind::Normal) a.paths = {"", land.materials->normal.at(2)};
        else a.paths = {"", land.diffuse.at(1), land.diffuse.at(2)};
        a.pixels.resize(a.TexelBytes(), 189);
        return a;
    };
    const auto field = world::BuildVirtualTerrain(land, 60, 1234);
    const auto bake = [&](const TerrainFiles& files, unsigned threads) {
        world::SaveVirtualTerrain(files.folder / "world.svt", field, threads);
        REQUIRE(world::LoadVirtualTerrain(files.folder / "world.svt", 60, 1234) == field);
        TerrainMaterialStats stats;
        auto data = BuildTerrainMaterials(land, field, atlas(AtlasKind::Diffuse), atlas(AtlasKind::Normal), stats, threads);
        REQUIRE(data.nativeEdges.size() == 34);
        SaveTerrainMaterials(files.folder, field, data);
        TerrainPaintUsage usage;
        const auto read = LoadTerrainMaterials(files.folder, field, &usage);
        CHECK(usage.layers == 2);
        CHECK_FALSE(usage.pairedMaps); // Dirt has no normal.
        REQUIRE(read.pages == data.pages);
        REQUIRE(read.nativeEdges == data.nativeEdges);
        return std::array{stats.bases, stats.painted, stats.normals, stats.snow, stats.water, stats.missing};
    };
    const auto bytes = [](const fs::path& path) {
        std::ifstream file(path, std::ios::binary);
        REQUIRE(file.good());
        return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    };
    TerrainFiles serial, parallel;
    const auto counts = bake(serial, 1);
    CHECK((counts == std::array<size_t, 6>{832, 884, 884, 884, 13, 52}));
    CHECK(bake(parallel, 3) == counts);
    for (const auto* name : {"world.svt", "world.svm", "terrain-diffuse.satl", "terrain-normal.satl"})
        CHECK(bytes(serial.folder / name) == bytes(parallel.folder / name));

    // A bad source lookup in a later group must propagate to the caller.
    land.tiles.erase({8, 5});
    land.tiles[{9, 5}] = {};
    TerrainMaterialStats stats;
    CHECK_THROWS_AS(BuildTerrainMaterials(land, field, atlas(AtlasKind::Diffuse),
                                         atlas(AtlasKind::Normal), stats, 3), std::out_of_range);
}

TEST_CASE("Virtual terrain paint survives the missing-base, overfull and stale-atlas cases",
          "[stage1][synthetic][virtual-terrain]") {
    using namespace snan::pipeline;
    TerrainFiles files;
    world::LandSurface land;
    land.materials.emplace();
    land.diffuse = {{1, "textures\\landscape\\rock.dds"}, {2, "textures\\landscape\\snow.dds"}};
    land.materials->normal[2] = "textures\\landscape\\snow_n.dds";
    land.diffuse[3] = "textures\\landscape\\dirt02.dds";
    land.materials->normal[3] = "textures\\landscape\\custom_dirt_n.dds";
    land.materials->water[{0,0}] = 150.f;
    land.materials->nativeEdges[{0,0}] = {{0, 32760}, {1, 32768}, {33, 32776}};
    for (int y = -1; y <= 0; ++y) for (int x = -1; x <= 0; ++x) {
        auto& tile = land.tiles[{x,y}];
        for (auto& sample : tile.samples) {
            sample.height = 32768;
            sample.normal = {0,0,127};
            sample.color = {255, 128, 255};
        }
        for (auto& q : tile.quads) {
            q.layers = {1, 2, 0, 7};
            for (auto& w : q.weights) w = {0, uint8_t(x ? 64 : 255), 0, 100};
        }
    }
    land.tiles.at({-1,-1}).quads[0].layers[0] = 0;
    auto& over = land.tiles.at({0,0}).quads[0];
    over.layers[7] = 1;
    over.weights[0][7] = 128;
    const auto make = [&](AtlasKind kind) {
        const bool normal = kind == AtlasKind::Normal;
        SnanTextureAtlas a;
        a.kind = kind;
        a.sliceSize = 8;
        a.paths.emplace_back();
        if (normal) a.paths.append_range(std::array{land.materials->normal[2], land.materials->normal[3]});
        else a.paths.append_range(std::array{land.diffuse[1], land.diffuse[2], land.diffuse[3]});
        a.pixels.resize(a.TexelBytes(), 255);
        const auto stride = a.pixels.size() / a.paths.size();
        for (size_t i = 0; i < a.pixels.size(); i += 4) {
            if (normal) a.pixels[i] = a.pixels[i+1] = 128;
            else if (i / stride == 1) {
                a.pixels[i] = 0;
                a.pixels[i+1] = 100;
                a.pixels[i+2] = 50;
            }
        }
        return a;
    };
    auto geometry = world::BuildVirtualTerrain(land, 60, 0x1234);
    TerrainMaterialStats stats;
    auto material = BuildTerrainMaterials(land, geometry, make(AtlasKind::Diffuse), make(AtlasKind::Normal), stats);
    REQUIRE(material.pages.size() == 4);
    CHECK(stats.water == 1);
    CHECK(stats.bases == 15);
    CHECK(stats.missing == 1);
    CHECK(stats.normals == 16);
    CHECK(stats.snow == 16);
    CHECK(stats.painted == 16);
    const auto& pages = material.pages;
    CHECK(pages[0].water == NoTerrainWater);
    CHECK(pages[3].water == 150.f);
    CHECK(pages[0].color[288] == pages[1].color[16]);
    CHECK(pages[0].color[288] == pages[2].color[272]);
    CHECK(pages[0].color[288] == pages[3].color[0]);
    for (size_t i = 0; i < 17; ++i) CHECK(pages[1].color[17*i+16] == pages[3].color[17*i]);
    // Snow is white, its green channel must be tinted once.
    CHECK(pages[3].color[144] == 0xffff80ffu);
    TerrainPaint detail;
    REQUIRE(pages[0].Decode(detail));
    CHECK(detail.quads[0].palette[0] == (3u | (2u << 12)));
    CHECK(detail.quads[0].weights[1][0] == 191);
    CHECK(detail.quads[0].weights[1][3] == 0);
    CHECK_FALSE(detail.Decode({}));
    CHECK_FALSE(detail.Decode(std::span(pages[3].detail).first(1)));
    REQUIRE(detail.Decode(pages[3].detail));
    CHECK(detail.quads[0].weights[0][0] == 0);
    CHECK(detail.quads[0].weights[0][7] == 128);
    CHECK(detail.quads[0].palette[1] == (2u | (1u << 12) | (1u << 24)));

    world::SaveVirtualTerrain(files.folder / "world.svt", geometry);
    SaveTerrainMaterials(files.folder, geometry, material);
    TerrainPaintUsage usage;
    const auto loaded = LoadTerrainMaterials(files.folder, geometry, &usage);
    CHECK(usage.layers == 8); // Gaps below the last painted slot are legal.
    CHECK_FALSE(usage.pairedMaps);
    CHECK(loaded.pages == pages);
    REQUIRE(loaded.nativeEdges == material.nativeEdges);
    REQUIRE(loaded.nativeEdges.size() == 2); // Omit the restored value at sample 1.
    CHECK(loaded.nativeEdges.front() == world::NativeTerrainHeight{3,0,32760});
    for (const auto bad : {world::NativeTerrainHeight{4,0,32766}, {3,34,32766}, {3,0,0}, {3,0,32768},
                           {3,1089,32770}, {3,33,32776}, {3,32,32770}}) {
        material.nativeEdges.push_back(bad);
        CHECK_THROWS(SaveTerrainMaterials(files.folder, geometry, material));
        material.nativeEdges.pop_back();
    }
    ++geometry.pages[1].samples[34].height;
    CHECK_THROWS(LoadTerrainMaterials(files.folder, geometry));
    --geometry.pages[1].samples[34].height;
    // A valid digest alone cannot certify edge continuity. Simulate an
    // inconsistent producer at a four-way corner and at a two-cell edge.
    for (const auto index : {0, 17 * 7}) {
        material.pages[3].color[index] ^= 0xff000001u;
        SaveTerrainMaterials(files.folder, geometry, material);
        TerrainPaintUsage unpublished{3, true};
        CHECK_THROWS(LoadTerrainMaterials(files.folder, geometry, &unpublished));
        CHECK(unpublished.layers == 3);
        CHECK(unpublished.pairedMaps);
        material.pages[3].color[index] ^= 0xff000001u;
    }
    SaveTerrainMaterials(files.folder, geometry, material);
    D3D11NaniteRenderer renderer;
    RendererConfig cfg;
    cfg.width = 257;
    cfg.height = 145;
    cfg.chunkCapacity = cfg.candidateCapacity = cfg.survivorCapacity = 1024;
    cfg.visibleTriangleCapacity = 4096;
    std::string error;
    REQUIRE(renderer.Initialize(cfg, &error));
    const auto load = [&] { return VirtualTerrainPass::Load(renderer.Device(), StandaloneShaders(SNAN_SHADER_DIR),
                                                        files.folder / "world.svt", 60, 0x1234); };
    auto terrain = load();
    REQUIRE(terrain->HasMaterials());
    auto* pass = terrain.get();
    const auto& grid = pass->Data();
    CHECK(grid.world == geometry.world);
    CHECK(grid.order == geometry.order);
    REQUIRE(grid.pages.size() == geometry.pages.size());
    CHECK(grid.clusterCount == geometry.clusters.size());
    for (unsigned i = 0; i < grid.pages.size(); ++i) {
        CHECK(grid.pages[i].x == geometry.pages[i].x);
        CHECK(grid.pages[i].y == geometry.pages[i].y);
        CHECK(grid.pages[i].Height(32, 32) == geometry.pages[i].samples.back().height);
    }
    TerrainView view;
    view.albedoOnly = true;
    terrain->SetView(view);
    renderer.SetVirtualTerrain(std::move(terrain));
    Camera camera;
    camera.position = {1024,1024,1300};
    camera.forward = {0,0,-1};
    RenderSettings settings;
    settings.enableHiZ = settings.enableGrass = false;
    // Paint can be visible before any fine geometry is needed.
    Camera distant = camera;
    distant.position.x += 6.f * 4096.f;
    const float savedError = settings.errorThresholdPx;
    settings.errorThresholdPx = 8.f;
    renderer.RenderFrame(distant, settings);
    const auto painted = pass->Readback(renderer.Context());
    REQUIRE(painted.firstSplit == 8192.f);
    CHECK(painted.uploaded == 0);
    CHECK(painted.resident == 0);
    CHECK(painted.paintUploaded == 4);
    CHECK(painted.paintResident == 4);
    settings.errorThresholdPx = savedError;
    renderer.RenderFrame(camera, settings);
    const auto initial = pass->Readback(renderer.Context());
    CHECK(initial.uploaded == 4);
    CHECK(initial.paintResident == 4);
    CHECK(initial.paintUploaded == 0);
    std::vector<uint32_t> pixels;
    REQUIRE(renderer.ReadbackColorRgba8(pixels));
    const auto center = pixels[pixels.size()/2];
    CHECK((center & 255u) > 230u);
    // Fully covered horizontal snow has one VCLR tint and 1.8% scatter.
    const float snowGreen = (std::pow(128.f / 255.f, .86f) * .982f + .89f * .018f) * 255.f;
    CHECK(std::abs(float((center >> 8) & 255u) - snowGreen) < 1.f);
    CHECK(((center >> 16) & 255u) > 230u);
    REQUIRE(renderer.ReloadShaders(&error));
    renderer.RenderFrame(camera, settings);
    CHECK(renderer.ReadbackTerrainStats().uploaded == 0);
    CHECK(renderer.ReadbackTerrainStats().paintUploaded == 0);
    REQUIRE(renderer.ReadbackColorRgba8(pixels));
    CHECK(pixels[pixels.size()/2] == center);
    // A slow warmup must be excluded from the same set of frames as
    // the GPU queries. Use exact binary fractions for the check interval.
    for (int i = 0; i < 4; ++i) {
        CHECK_FALSE(renderer.MeasureTerrain(7, 1, 3, i == 0 ? 1. : double(i) / 16.));
        renderer.RenderFrame(camera, settings);
        REQUIRE(renderer.ReadbackLastFrameTimings().valid);
    }
    const auto measured = renderer.MeasureTerrain(7, 1, 3);
    REQUIRE(measured);
    CHECK(measured->samples == 3);
    CHECK(measured->drawn == 3);
    CHECK(measured->terrainCheckMs == .125);
    const auto last = pass->Readback(renderer.Context());
    CHECK(measured->gpuBytes == last.gpuBytes);
    CHECK(measured->stagingBytes == kQueryRingSize * 14 * sizeof(UINT));
    REQUIRE(measured->readbacks == measured->drawn);
    REQUIRE(last.triangles() > 0);
    CHECK(measured->triangles == 3 * last.triangles());
    CHECK(measured->peakTriangles == last.triangles());
    CHECK(measured->rescued == 0);
    CHECK(measured->stitches == 0);
    CHECK(measured->peakResident == 4);
    CHECK(measured->peakPaint == 4);
    CHECK(measured->uploads == 0);
    CHECK(measured->paintUploads == 0);
    CHECK(measured->terrainThread.median >= .125);
    CHECK(measured->terrainThread.peak >= 3. / 16.);
    CHECK(measured->terrainThread.peak >= measured->terrainCpuMs + measured->terrainCheckMs);
    CHECK(measured->terrainGpu.peak >= measured->terrainGpuMs);
    CHECK(measured->mainGpu.p95 >= measured->terrainGpu.p95);
    for (const auto& time : {measured->mainThread, measured->mainGpu, measured->terrainThread, measured->terrainGpu}) {
        CHECK(time.median >= 0);
        CHECK(time.median == time.p95);  // Three accepted frames, both ranks are 1.
        CHECK(time.peak >= time.p95);
    }
    CHECK(measured->mainGpuMs >= measured->terrainGpuMs);
    CHECK(measured->terrainGpuMs >= 0);
    CHECK(measured->mainCpuMs >= measured->terrainCpuMs);
    CHECK(measured->terrainCpuMs >= 0);
    CHECK_FALSE(renderer.MeasureTerrain(7, 1, 3));
    CHECK_FALSE(renderer.MeasureTerrain(0, 1, 3));
    const auto loadField = [&](const world::VirtualTerrain& testField, const TerrainMaterials& testMaterial) {
        TerrainFiles tmp;
        world::SaveVirtualTerrain(tmp.folder / "world.svt", testField);
        SaveTerrainMaterials(tmp.folder, testField, testMaterial);
        return VirtualTerrainPass::Load(renderer.Device(), StandaloneShaders(SNAN_SHADER_DIR),
                                        tmp.folder / "world.svt", 60, 0x1234);
    };
    const auto makeBank = [&] {
        const auto field = world::BuildVirtualTerrain(land, 60, 0x1234);
        TerrainMaterialStats counts;
        auto bank = BuildTerrainMaterials(land, field, make(AtlasKind::Diffuse), make(AtlasKind::Normal), counts);
        for (size_t i = 0; i < bank.pages.size(); ++i) {
            auto& color = bank.pages[i].color;
            color.fill(0x00808080u);
            // Detect wrapping from the last row of the last CELL to row zero.
            if (field.pages[i].y == 127) std::fill_n(color.begin(), 17, 0u);
        }
        return loadField(field, bank);
    };
    auto banks = makeBank();
    land.tiles.erase({-1, 0});
    land.tiles.erase({0, -1});
    land.tiles[{127, 127}] = land.tiles.at({-1, -1});
    auto corner = makeBank();
    world::LandSurface patch;
    patch.materials.emplace();
    patch.diffuse[3] = land.diffuse.at(3);
    auto& tile = patch.tiles[{0,0}];
    for (auto& s : tile.samples) {
        s.height = 32768;
        s.normal = {0,0,127};
        s.color = {128,128,128};
    }
    tile.samples[9 * 33 + 9].normal = {76,0,101};
    for (auto& q : tile.quads) q.layers[0] = 3;
    auto& neighbour = patch.tiles[{1,0}];
    neighbour = tile;
    neighbour.samples[16 * 33 + 16].normal = {-128, -127, 64};
    auto diffuse = make(AtlasKind::Diffuse);
    diffuse.paths[1] = "textures\\terrain\\noise.dds";
    const size_t stride = diffuse.pixels.size() / diffuse.paths.size();
    for (unsigned y = 0; y < 8; ++y) for (unsigned x = 4; x < 8; ++x)
        diffuse.pixels[stride + 4 * (y * 8 + x)] = 255;
    const auto field = world::BuildVirtualTerrain(patch, 60, 0x1234);
    auto surface = BuildTerrainMaterials(patch, field, std::move(diffuse), make(AtlasKind::Normal), stats);
    REQUIRE(surface.noise == 1);
    REQUIRE(surface.noiseMean == .5f);
    auto slope = loadField(field, surface);
    // Force raw coarse samples without changing the material or the
    // visible sample. The changed corner is outside the shared edge.
    patch.tiles.at({0,0}).samples[0].height += 2;
    const auto rawField = world::BuildVirtualTerrain(patch, 60, 0x1234);
    auto rawSlope = loadField(rawField, surface);
    CheckTerrainMaterials(renderer, *pass, center, *banks, *corner, *slope, *rawSlope);
    material.normal.pixels.back() ^= 1;
    material.normal.Save(files.folder / "terrain-normal.satl");
    CHECK_THROWS(load());
    material.normal.pixels.back() ^= 1;
    material.pages[0].detail.resize(1);
    SaveTerrainMaterials(files.folder, geometry, material);
    CHECK_THROWS(load());
}
