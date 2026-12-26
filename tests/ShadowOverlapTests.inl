// Uses the external target helpers from D3D11NaniteGpuTests.cpp.
TEST_CASE("Shadow overlap keeps a native edge caster without duplicating its color or depth",
          "[stage1][gpu][distant-sun][shadow-overlap]")
{
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    UINT flags = D3D11_CREATE_DEVICE_DEBUG;
    if (FAILED(CreateStandaloneDevice(flags, &dev, &ctx))) SKIP("No D3D11 adapter");
    constexpr unsigned size = 128;
    auto color = MakeColorTarget(dev.Get(), size, size, DXGI_FORMAT_R16G16B16A16_FLOAT);
    auto depth = MakeDepthTarget(dev.Get(), size, size);
    D3D11NaniteRenderer renderer;
    RendererConfig cfg;
    cfg.width = cfg.height = size;
    cfg.chunkCapacity = cfg.survivorCapacity = cfg.visibleTriangleCapacity = 4096;
    cfg.candidateCapacity = 32;
    std::string err;
    const bool ok = renderer.InitializeExternal(dev.Get(), ctx.Get(), cfg, StandaloneShaders(SNAN_SHADER_DIR), &err);
    INFO(err);
    REQUIRE(ok);
    auto board = [&](float half) {
        SnanAsset a;
        a.materials.emplace_back().flags = kMaterialFlagDoubleSided;
        AddRefinementQuad(a, 0, 0, half, half * 1.5f, -1, std::numeric_limits<float>::max());
        // Lay the test quad flat, retaining its default +Z normals.
        for (auto& v : a.vertices) std::swap(v.pos[1], v.pos[2]);
        auto& c = a.clusters.front();
        std::swap(c.aabbMin[1], c.aabbMin[2]);
        std::swap(c.aabbMax[1], c.aabbMax[2]);
        return renderer.AddAsset(std::move(a));
    };
    // From overhead, the caster itself and its shadow are both on screen.
    // The cell edge at x=0 is also a 32-bit mask word boundary.
    renderer.AddInstance(board(1024), MakeInstanceTransform(-224, 2048, 0, 0, 1), CellGridIndex(-1, 0));
    const auto asset = board(160);
    const auto raised = MakeInstanceTransform(224, 2048, 448, 0, 1);
    const auto edge = CellGridIndex(0, 0);
    const auto blocker = renderer.AddInstance(asset, raised, edge, {}, 1, true, false, {}, 0, {}, 0x1001);
    // Deeper, persistent, FullLOD and untracked references cannot join the ring.
    renderer.AddInstance(asset, MakeInstanceTransform(4320, 2048, 448, 0, 1),
                         CellGridIndex(1, 0), {}, 0, false, false, {}, 0, {}, 0x1002);
    renderer.AddInstance(asset, raised, edge, {}, 0, false, false, {}, 0, {}, 0x1003, 0x400);
    renderer.AddInstance(asset, raised, edge, {}, 0, false, false, {}, 0, {}, 0x1004, 0x10000);
    renderer.AddInstance(asset, raised, edge);
    const std::array<unsigned, 1> enabled{1}, disabled{0};
    REQUIRE(renderer.CommitScene(&err, enabled));
    std::array<unsigned, kCellMaskWords> cells;
    cells.fill(UINT32_MAX);
    for (int y = -2; y <= 2; ++y) {
        for (int x = 0; x < 5; ++x) {
            const auto c = CellGridIndex(x, y);
            cells[c >> 5] &= ~(1u << (c & 31u));
        }
    }
    ExternalRenderParams p;
    p.cellVisibleBitmask = cells;
    p.viewport = {0, 0, float(size), float(size), 0, 1};
    p.rtWidth = p.rtHeight = size;
    p.mainRTV = color.rtv.Get();
    p.skyrimDSV = depth.dsv.Get();
    p.cameraWorldPos = {-224, 2048, 2048};
    p.zFar = 8192;
    p.projY = 2.5f;
    const auto view = XMMatrixLookToRH(XMLoadFloat3(&p.cameraWorldPos),
                                      XMVectorSet(0, 0, -1, 0), XMVectorSet(0, 1, 0, 0));
    XMStoreFloat4x4(&p.viewProj, view * XMMatrixPerspectiveFovRH(2 * std::atan(1.f / p.projY), 1, p.zNear, p.zFar));
    p.viewProjUnjittered = p.prevViewProj = p.prevViewProjUnjittered = p.viewProj;
    p.enableHiZ = p.enableBackfaceCone = false;
    p.sunDir = {1, 0, 1};
    p.sunColor = {1, 0, 0};
    p.skyAmbient = p.groundAmbient = {0, .25f, 0};
    p.distantSunShadows = true;
    std::vector<std::uint32_t> referenceDepth;
    auto draw = [&](bool shadow) {
        const float clear[4]{};
        ctx->ClearRenderTargetView(color.rtv.Get(), clear);
        ctx->ClearDepthStencilView(depth.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.f, 0);
        REQUIRE(renderer.RenderIntoExternalTargets(p));
        REQUIRE(renderer.DistantSunReady());
        CHECK(renderer.ReadbackDistantSunChunks() == (shadow ? 2u : 1u));
        CHECK(renderer.ReadbackLastFrameStats().VisibleTriangles() == 2u);
        const auto pixels = ReadTexels32(dev.Get(), ctx.Get(), color.tex.Get());
        const auto d24 = ReadTexels32(dev.Get(), ctx.Get(), depth.tex.Get());
        if (referenceDepth.empty()) referenceDepth = d24;
        CHECK((referenceDepth == d24));
        const auto rg = pixels[2 * (size / 2 * size + size / 2)];
        CHECK((rg >> 16) == 0x3400u); // .25 ambient
        if (shadow) CHECK((rg & 0xffffu) < 0x2800u); // below .03125
        else CHECK((rg & 0xffffu) > 0x3800u); // above .5
        CHECK_FALSE(renderer.IsCellVisible(edge));
    };
    draw(false);
    p.shadowOverlap = true;
    draw(true);
    draw(true);
    CHECK(renderer.DistantSunRefreshes() == 2u);
    REQUIRE(renderer.SetConditionVisibilityMask(disabled));
    draw(false);
    REQUIRE(renderer.SetConditionVisibilityMask(enabled));
    renderer.SetHiddenInstances(std::array{blocker});
    draw(false);
    renderer.SetHiddenInstances({});
    draw(true);
    p.shadowOverlap = false;
    draw(false);
    for (const auto& message : renderer.DrainDebugMessages()) FAIL_CHECK(message);
}
