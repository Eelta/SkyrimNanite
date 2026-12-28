TEST_CASE("Two full index windows double the cold triangle limit without growing the buffer",
          "[stage1][gpu][compact-work]")
{
    RendererConfig cfg;
    const auto original = cfg.visibleTriangleCapacity;
    cfg.compactWorkBuffers = true;
    cfg.visibleTriangleCapacity *= 2u;
    CHECK(cfg.PhysicalTriangleCapacity() == original);
    cfg.width = cfg.height = 64;
    cfg.chunkCapacity = cfg.candidateCapacity = cfg.survivorCapacity = 128;
    const bool forceFallback = GENERATE(false, true);
    CAPTURE(forceFallback);
    if (forceFallback) cfg.survivorCapacity = (1u << 22) + 1u; // exceeds the indexed slot limit
    D3D11NaniteRenderer r;
    std::string err;
    if (!r.Initialize(cfg, &err)) {
        if (err.find("D3D11CreateDevice") != std::string::npos) SKIP("No hardware adapter");
        FAIL(err);
    }
    REQUIRE(r.IndexedObjects() == !forceFallback);
    REQUIRE(r.CompactWorkBuffers() == !forceFallback);
    CHECK(r.VisibleTriangleCapacity() == (forceFallback ? original : 2u * original));
}

TEST_CASE("Expanded budget accepts 4M indexed survivor slots over eight 32M windows",
          "[stage1][gpu][compact-work]")
{
    // The 2026-12-27 exterior at ErrorThresholdPx=1.75 filled all 2^21 survivor
    // slots while requesting 126,236,011 triangles. The expanded runtime tier now
    // uses 256M logical triangles, 4M survivors and 8M candidates per phase.
    RendererConfig cfg;
    cfg.width = cfg.height = 64;
    cfg.compactWorkBuffers = true;
    cfg.compactIndexWindows = 8;
    cfg.visibleTriangleCapacity = 256u << 20;
    cfg.chunkCapacity = 1u << 21;
    cfg.candidateCapacity = 1u << 23;
    cfg.survivorCapacity = 1u << 22;
    D3D11NaniteRenderer r;
    std::string err;
    if (!r.Initialize(cfg, &err)) {
        if (err.find("D3D11CreateDevice") != std::string::npos) SKIP("No hardware adapter");
        FAIL(err);
    }
    CHECK(r.IndexedObjects());
    CHECK(r.CompactWorkBuffers());
    CHECK(r.IndexWindowCount() == 8);
    CHECK(r.VisibleTriangleCapacity() == (256u << 20));
}

TEST_CASE("External index budget preserves logical capacity on 8 GiB adapters", "[stage1][compact-work]")
{
    RendererConfig cfg;
    cfg.ApplyIndexBudget(0);
    CHECK_FALSE(cfg.compactWorkBuffers);
    cfg.ApplyIndexBudget(12ull << 30);
    CHECK_FALSE(cfg.compactWorkBuffers);
    for (UINT capacity : {32u << 20, 64u << 20}) {
        cfg.visibleTriangleCapacity = capacity;
        cfg.ApplyIndexBudget(8ull << 30);
        CHECK(cfg.visibleTriangleCapacity == capacity);
        CHECK(cfg.PhysicalTriangleCapacity() * 12u == (96u << 20));
        CHECK(cfg.PhysicalTriangleCapacity() * cfg.compactIndexWindows == capacity);
    }
    cfg.indexedObjects = false;
    CHECK(cfg.PhysicalTriangleCapacity() == cfg.visibleTriangleCapacity);
}

// Deliberately small logical limits exercise the index windows without a
// memory-heavy stress scene. The camera and all geometry stay fixed.
TEST_CASE("Compact object indices preserve capacity through a cold start and Hi-Z rescues",
          "[stage1][gpu][compact-work]")
{
    Scene scene;
    auto addQuad = [&](bool alpha) {
        auto& a = scene.assets.emplace_back();
        auto& m = a.materials.emplace_back();
        m.flags = kMaterialFlagDoubleSided | (alpha ? kMaterialFlagAlphaTest : 0u);
        m.alphaThreshold = .5f;
        m.baseColor[0] = alpha ? .1f : 1.f;
        m.baseColor[1] = alpha ? 1.f : .1f;
        m.baseColor[2] = .2f;
        m.baseColor[3] = 1.f;
        AddRefinementQuad(a, 0, 0, 100, 150, -1, 1.e20f);
        auto& c = a.clusters.front();
        a.boundingSphere[3] = 150;
        c.packedMeta = PackClusterMeta(0, 0, kClusterFlagDoubleSided | (alpha ? kClusterFlagAlphaTest : 0u));
        for (int i = 0; i < 3; ++i) {
            a.aabbMax[i] = c.aabbMax[i] = i == 1 ? 1.f : 100.f;
            a.aabbMin[i] = c.aabbMin[i] = -c.aabbMax[i];
        }
    };
    addQuad(true); // Alpha bucket comes before opaque in the asset list.
    addQuad(false);
    // 13 splits a quad between two windows. 23 puts a triangle in window eight.
    const UINT limit = GENERATE(13u, 23u);
    const UINT behindWall = (limit - 3) / 2;
    const float scale = 5.f / behindWall;
    for (UINT i = 0; i < behindWall; ++i) {
        const float x = (i - (behindWall - 1) * .5f) * 220.f * scale;
        scene.instances.push_back({ i % 2, MakeInstanceTransform(x, 0, 0, 0, scale), 0 });
    }
    scene.instances.push_back({ 1, MakeInstanceTransform(0, -500, 0, 0, 4), 1 }); // wall
    scene.instances.push_back({ 1, MakeInstanceTransform(980, 0, 0, 0, 1), 2 }); // outside wall

    const auto camera = MakeCamera({0,-1000,0}, {0,1,0});
    std::vector<std::uint32_t> colors;
    std::vector<float> depth;
    for (UINT windows : {1u, 2u, 4u, 8u}) {
        CAPTURE(windows);
        RendererConfig cfg;
        cfg.compactWorkBuffers = windows > 1;
        cfg.compactIndexWindows = windows;
        CHECK(cfg.PhysicalTriangleCapacity() == (32u << 20) / windows);
        cfg.width = 512;
        cfg.height = 256;
        cfg.chunkCapacity = cfg.candidateCapacity = cfg.survivorCapacity = 128;
        cfg.visibleTriangleCapacity = limit;
        D3D11NaniteRenderer r;
        std::string err;
        if (!r.Initialize(cfg, &err)) {
            if (err.find("D3D11CreateDevice") != std::string::npos) SKIP("No hardware adapter");
            FAIL(err);
        }
        REQUIRE(r.IndexedObjects());
        REQUIRE(r.CompactWorkBuffers() == (windows > 1));
        REQUIRE(r.IndexWindowCount() == windows);
        REQUIRE(UploadScene(r, scene, &err));
        CHECK(r.Summary().visibleTriangleBytes == ((limit + windows - 1u) / windows) * 12u);
        auto compareImage = [&] {
            std::vector<std::uint32_t> actual;
            std::vector<float> z;
            REQUIRE(r.ReadbackColorRgba8(actual));
            REQUIRE(r.ReadbackDepth(z));
            if (depth.empty()) {
                // The row keeps its width while the height scales with each quad.
                REQUIRE(std::ranges::count_if(z, [](float d) { return d > 0.f; }) > int(8000 * scale));
                colors = std::move(actual);
                depth = std::move(z);
            } else {
                CHECK(std::ranges::equal(colors, actual));
                CHECK(std::ranges::equal(depth, z));
            }
        };
        RenderSettings s;
        r.SetCellVisible(1, false);
        const auto cold = RenderAndRead(r, camera, s);
        REQUIRE(cold.valid);
        REQUIRE(cold.VisibleTriangles() == limit - 1u);
        CHECK(cold.OverflowFlags() == 0u);
        compareImage();
        r.SetCellVisible(1, true);
        r.SetCellVisible(2, false);
        const auto hidden = RenderAndRead(r, camera, s, 3);
        REQUIRE(hidden.VisibleTriangles() == 2u);
        r.SetCellVisible(1, false);
        r.SetCellVisible(2, true);
        const auto rescued = RenderAndRead(r, camera, s);
        REQUIRE(rescued.valid);
        REQUIRE(rescued.Phase2RescuedClusters() == behindWall);
        REQUIRE(rescued.VisibleTriangles() == limit - 1u);
        CHECK(rescued.OverflowFlags() == 0u);
        compareImage();
        // The old overflow signal still trips above the logical limit.
        s.enableHiZ = false;
        r.SetCellVisible(1, true);
        const auto full = RenderAndRead(r, camera, s);
        CHECK(full.VisibleTriangles() == limit + 1u);
        CHECK(full.OverflowFlags() == 0x10u);
    }
}
