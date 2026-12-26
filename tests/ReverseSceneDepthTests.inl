// No driver hooks on WARP. The test exercises the actual depth tests, MRT
// ownership and snapshot shaders with the floating-point stencil format.
TEST_CASE("A D32S8 shoreline only receives winning distant pixels in both snapshots",
          "[stage1][external][reverse-scene][warp]")
{
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                       D3D11_SDK_VERSION, &dev, nullptr, &ctx)));
    constexpr UINT size = 128;
    auto main = MakeColorTarget(dev.Get(), size, size, DXGI_FORMAT_R16G16B16A16_FLOAT);
    auto copy = MakeColorTarget(dev.Get(), size, size, DXGI_FORMAT_R16G16B16A16_FLOAT);
    auto depth = MakeDepthTarget(dev.Get(), size, size, true);
    auto copied = MakeDepthTarget(dev.Get(), size, size, true);
    auto post = MakeDepthTarget(dev.Get(), size, size, true);
    auto mask = MakeColorTarget(dev.Get(), size, size, DXGI_FORMAT_R8G8B8A8_UNORM);
    RendererConfig cfg;
    cfg.width = cfg.height = size;
    cfg.chunkCapacity = cfg.candidateCapacity = cfg.survivorCapacity = cfg.visibleTriangleCapacity = 512;
    D3D11NaniteRenderer r;
    std::string err;
    INFO(err);
    REQUIRE(r.InitializeExternal(dev.Get(), ctx.Get(), cfg, StandaloneShaders(SNAN_SHADER_DIR), &err));
    Scene scene;
    auto& asset = scene.assets.emplace_back();
    asset.materials.emplace_back().flags = kMaterialFlagDoubleSided;
    AddRefinementQuad(asset, 0, 0, 100, 150, -1, 1.e20f);
    asset.boundingSphere[3] = 150;
    for (int i = 0; i < 3; ++i) {
        asset.aabbMax[i] = asset.clusters.front().aabbMax[i] = i == 1 ? 1.f : 100.f;
        asset.aabbMin[i] = asset.clusters.front().aabbMin[i] = -asset.aabbMax[i];
    }
    scene.instances.push_back(PlaceInstance(0, 0, 0, 0, 0, 1));
    REQUIRE(UploadScene(r, scene, &err));
    ExternalRenderParams p;
    p.rtWidth = p.rtHeight = size;
    p.mainRTV = main.rtv.Get();
    p.normalRTV = mask.rtv.Get(); // the same packed target that ISWaterBlend will sample
    p.skyrimDSV = depth.dsv.Get();
    p.skyrimDepthSRV = depth.srv.Get();
    p.mainCopyRTV = copy.rtv.Get();
    p.mainCopyDSV = copied.dsv.Get();
    p.postZCopyDSV = post.dsv.Get();
    p.enableBackfaceCone = false;
    p.cameraWorldPos = p.posAdjust = p.prevPosAdjust = {0, -1000, 0};
    p.zNear = 15.f;
    p.zFar = 1000000.f;
    const auto view = XMMatrixLookToLH(XMVectorZero(), XMVectorSet(0, 1, 0, 0), XMVectorSet(0, 0, 1, 0));
    p.view = Store(view);
    const float sky[] = {.875f, .125f, .875f, .5f};
    for (bool reverse : {false, true}) {
        CAPTURE(reverse);
        const auto proj = XMMatrixPerspectiveFovLH(1.f, 1.f, reverse ? 353840.f : 15.f, reverse ? 15.f : 353840.f);
        p.projY = XMVectorGetY(proj.r[1]);
        p.viewProj = p.viewProjUnjittered = p.prevViewProj = p.prevViewProjUnjittered = Store(view * proj);
        const float clearZ = reverse ? 0.f : 1.f;
        const float quadZ = XMVectorGetZ(proj.r[2]) + XMVectorGetZ(proj.r[3]) / 1000.f;
        auto draw = [&](bool occluded, bool copyBlocked, bool protect, bool seed) {
            CAPTURE(occluded, copyBlocked, protect, seed);
            r.InvalidateHiZHistory();
            ++p.mainFrameNumber;
            p.repairWaterHorizon = protect;
            p.sceneDepthHiZ = p.enableHiZ = seed;
            const UINT dim = seed ? size : 96; // top-left dynamic resolution viewport
            p.viewport = {0, 0, float(dim), float(dim), 0, 1};
            const float normal[] = {.25f, .5f, .375f, .75f};
            ctx->ClearRenderTargetView(mask.rtv.Get(), normal);
            ctx->ClearRenderTargetView(main.rtv.Get(), sky);
            ctx->ClearRenderTargetView(copy.rtv.Get(), sky);
            const UINT flags = D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL;
            ctx->ClearDepthStencilView(depth.dsv.Get(), flags, occluded ? .5f : clearZ, 71);
            ctx->ClearDepthStencilView(copied.dsv.Get(), flags, copyBlocked ? .5f : clearZ, 82);
            ctx->ClearDepthStencilView(post.dsv.Get(), flags, clearZ, 93);
            REQUIRE(r.RenderIntoExternalTargets(p));
            const auto stats = r.ReadbackLastFrameStats();
            REQUIRE(stats.valid);
            CHECK(stats.VisibleTriangles() == (seed && occluded ? 0u : 2u));
            const UINT center = (size + 1u) * (dim / 2u);
            auto checkDepth = [&](const SimTarget& target, float expected, UINT stencil) {
                const auto z = ReadTexels32(dev.Get(), ctx.Get(), target.tex.Get());
                float actual;
                std::memcpy(&actual, z.data() + center * 2, sizeof(actual));
                CHECK(std::abs(actual - expected) < 1.e-6f);
                CHECK((z[center * 2 + 1] & 255u) == stencil);
            };
            const bool winner = !occluded || !protect;
            checkDepth(depth, occluded ? .5f : quadZ, 71);
            checkDepth(copied, copyBlocked ? .5f : winner ? quadZ : clearZ, 82);
            checkDepth(post, winner ? quadZ : clearZ, 93);
            const auto mainPixels = ReadTexels32(dev.Get(), ctx.Get(), main.tex.Get());
            const auto copyPixels = ReadTexels32(dev.Get(), ctx.Get(), copy.tex.Get());
            CHECK((HalfAt(mainPixels, center, 0) != sky[0]) == !occluded);
            CHECK((HalfAt(copyPixels, center, 0) != sky[0]) == (winner && !copyBlocked));
            // B is the water flag. Never punch holes in a nearer water
            // surface, even when the independent copy is empty. Conversely
            // a closer object must hide the water behind it in the same draw.
            const auto packed = ReadTexels32(dev.Get(), ctx.Get(), mask.tex.Get());
            REQUIRE((packed[0] & 0x00ff0000u) != 0);
            CHECK(((packed[center] & 0xffffu) != (packed[0] & 0xffffu)) == !occluded);
            CHECK((packed[center] & 0x00ff0000u) == (occluded ? packed[0] & 0x00ff0000u : 0u));
            CHECK(packed[0] == packed.back());
            CHECK(packed[center] == packed[center + 1]);
        };
        draw(true, false, false, false); // control: depth-only snapshots leak the hidden quad
        draw(true, false, true, false);
        draw(false, false, true, false);
        draw(false, true, true, false);
        draw(true, false, true, true);
        draw(false, false, true, true);
    }
}
