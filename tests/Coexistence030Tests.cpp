// SkyrimNanite 0.3.0 coexistence tests on WARP:
// Exercises Default-OFF, pairwise, and ALL-3-FEATURES-ON combinations of:
//   1) SW Raster (SM5 visibility buffer + indexed coverage routing)
//   2) 0-Horizon (ActiveCellStaticNanite meshlet cuts on shared WARP device/context)
//   3) Virtual Terrain (VirtualTerrainPass streamed terrain alongside objects)
// Verifies shader compilation, renderer/pipeline init, 18-counter ABI integrity,
// and conflict-free CBV/SRV/UAV/slot rendering in both vanilla and Community Shaders modes.

#include "TestDevice.h"
#include "TestHostShaders.inl"
#include "core/Quantization.h"
#include "core/StaticMeshCut.h"
#include "pipeline/VirtualTerrainMaterials.h"
#include "viewer/D3D11NaniteRenderer.h"
#include "viewer/SceneBuilder.h"
#include "viewer/StandaloneD3D11.h"
#include "world/VirtualTerrain.h"

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include <DirectXMath.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <vector>

namespace
{
using namespace DirectX;
using namespace snan;
using namespace snan::viewer;
using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

struct CoexistTempDir
{
    fs::path path;
    explicit CoexistTempDir(const char* prefix)
    {
        do {
            path = fs::temp_directory_path() / (std::string(prefix) + "-" + std::to_string(std::random_device{}()));
        } while (!fs::create_directory(path));
    }
    ~CoexistTempDir()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

struct ColorSurface
{
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11ShaderResourceView> srv;
};

struct DepthSurface
{
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11DepthStencilView> dsv;
    ComPtr<ID3D11ShaderResourceView> srv;
};

ColorSurface MakeColorSurface(ID3D11Device* dev, UINT w, UINT h, DXGI_FORMAT fmt)
{
    ColorSurface out;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
    d.Format = fmt;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &out.tex)));
    REQUIRE(SUCCEEDED(dev->CreateRenderTargetView(out.tex.Get(), nullptr, &out.rtv)));
    REQUIRE(SUCCEEDED(dev->CreateShaderResourceView(out.tex.Get(), nullptr, &out.srv)));
    return out;
}

DepthSurface MakeDepthSurface(ID3D11Device* dev, UINT w, UINT h)
{
    DepthSurface out;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
    d.Format = DXGI_FORMAT_R32_TYPELESS;
    d.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &out.tex)));
    D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
    dsvDesc.Format = DXGI_FORMAT_D32_FLOAT;
    dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    REQUIRE(SUCCEEDED(dev->CreateDepthStencilView(out.tex.Get(), &dsvDesc, &out.dsv)));
    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = DXGI_FORMAT_R32_FLOAT;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;
    REQUIRE(SUCCEEDED(dev->CreateShaderResourceView(out.tex.Get(), &srvDesc, &out.srv)));
    return out;
}

XMFLOAT4X4 StoreMat(XMMATRIX m)
{
    XMFLOAT4X4 out;
    XMStoreFloat4x4(&out, m);
    return out;
}

// Dense 8x8 opaque micro-triangle cluster (64 verts, 98 tris) that qualifies for SW raster.
void AppendMicroGridCluster(SnanAsset& asset, float halfSpan)
{
    constexpr unsigned side = 8;
    const auto vBase = static_cast<std::uint32_t>(asset.vertices.size());
    const auto tBase = static_cast<std::uint32_t>(asset.packedTriangles.size());
    for (unsigned z = 0; z < side; ++z) {
        for (unsigned x = 0; x < side; ++x) {
            const float u = float(x) / float(side - 1);
            const float v = float(z) / float(side - 1);
            SnanGpuVertex vert{};
            vert.pos[0] = (u * 2.f - 1.f) * halfSpan;
            vert.pos[1] = 0.f;
            vert.pos[2] = (v * 2.f - 1.f) * halfSpan;
            vert.octNormal = EncodeOctahedralSnorm16(0.f, -1.f, 0.f);
            vert.octTangent = EncodeOctahedralSnorm16(1.f, 0.f, 0.f);
            vert.uvHalf = PackHalf2(u, v);
            vert.colorRgba8 = 0xffc0d0e0u;
            asset.vertices.push_back(vert);
        }
    }
    for (unsigned z = 0; z + 1 < side; ++z) {
        for (unsigned x = 0; x + 1 < side; ++x) {
            const std::uint32_t a = z * side + x;
            const std::uint32_t b = a + 1u;
            const std::uint32_t c = a + side;
            const std::uint32_t d = c + 1u;
            asset.packedTriangles.push_back(a | (b << 8) | (d << 16));
            asset.packedTriangles.push_back(a | (d << 8) | (c << 16));
        }
    }
    const auto gIdx = static_cast<std::uint32_t>(asset.groups.size());
    auto& g = asset.groups.emplace_back();
    g.clusterOffset = static_cast<std::uint32_t>(asset.clusters.size());
    g.clusterCount = 1;
    g.error = 1.e20f;
    g.radius = halfSpan * 1.5f;
    auto& c = asset.clusters.emplace_back();
    c.vertexOffset = vBase;
    c.triangleOffset = tBase;
    c.packedCounts = PackClusterCounts(side * side, (side - 1) * (side - 1) * 2);
    c.packedMeta = PackClusterMeta(0, 0, kClusterFlagDoubleSided);
    c.parentGroup = gIdx;
    c.refinedGroup = -1;
    c.radius = halfSpan * 1.5f;
    c.packedCone = 0x7f000000u;
    c.aabbMin[0] = -halfSpan;
    c.aabbMin[1] = -1.f;
    c.aabbMin[2] = -halfSpan;
    c.aabbMax[0] = halfSpan;
    c.aabbMax[1] = 1.f;
    c.aabbMax[2] = halfSpan;
    asset.boundingSphere[3] = std::max(asset.boundingSphere[3], halfSpan * 2.f);
}

SceneInstance PlaceCoexistInstance(std::uint32_t assetIdx, float x, float y, float z, float scale = 1.f)
{
    SceneInstance inst{};
    inst.assetIndex = assetIdx;
    inst.world = StoreMat(XMMatrixScaling(scale, scale, scale) * XMMatrixTranslation(x, y, z));
    inst.cellIndex = kInvalidCell;
    return inst;
}

Scene BuildCoexistenceObjectScene()
{
    Scene scene;
    for (unsigned i = 0; i < 4; ++i) {
        auto& asset = scene.assets.emplace_back();
        auto& mat = asset.materials.emplace_back();
        mat.flags = kMaterialFlagDoubleSided | kMaterialFlagVertexColor;
        mat.baseColor[0] = 0.25f + 0.15f * float(i);
        mat.baseColor[1] = 0.55f;
        mat.baseColor[2] = 0.70f;
        mat.baseColor[3] = 1.f;
        AppendMicroGridCluster(asset, 28.f);
        scene.instances.push_back(PlaceCoexistInstance(i, 90.f * (float(i) - 1.5f), 0.f, 400.f, 1.f));
    }
    return scene;
}

fs::path BuildSyntheticVirtualTerrain(const fs::path& folder)
{
    world::LandSurface land;
    land.diffuse[1] = "textures\\landscape\\dirt02.dds";
    land.diffuse[2] = "textures\\landscape\\snow01.dds";
    land.materials.emplace();
    land.materials->normal[1] = "textures\\landscape\\dirt02_n.dds";
    land.materials->normal[2] = "textures\\landscape\\snow01_n.dds";
    for (int cy = -2; cy <= 4; ++cy) {
        for (int cx = -3; cx <= 3; ++cx) {
            auto& tile = land.tiles[{cx, cy}];
            for (int j = 0; j <= 32; ++j) {
                for (int i = 0; i <= 32; ++i) {
                    auto& v = tile.samples[std::size_t(j * 33 + i)];
                    const int u = cx * 32 + i;
                    const int w = cy * 32 + j;
                    v.height = static_cast<std::uint16_t>(
                        32768 + std::lround(120.0 * std::cos(double(u) * 0.12) + 220.0 * std::sin(double(w) * 0.08)));
                    v.normal = {0, 0, 127};
                    v.color = {128, 144, 112};
                }
            }
            for (auto& q : tile.quads) {
                q.layers = {1u, 2u};
                for (auto& w : q.weights) w[1] = 96u;
            }
        }
    }
    const auto makeAtlas = [&](pipeline::AtlasKind kind) {
        pipeline::SnanTextureAtlas a;
        a.kind = kind;
        a.sliceSize = 8;
        if (kind == pipeline::AtlasKind::Normal)
            a.paths = {"", land.materials->normal.at(1), land.materials->normal.at(2)};
        else
            a.paths = {"", land.diffuse.at(1), land.diffuse.at(2)};
        a.pixels.resize(a.TexelBytes(), 180);
        return a;
    };
    const auto field = world::BuildVirtualTerrain(land, 0x3cu, 0x03000001ull);
    const fs::path svt = folder / "world.svt";
    world::SaveVirtualTerrain(svt, field);
    pipeline::TerrainMaterialStats matStats;
    const auto matData = pipeline::BuildTerrainMaterials(
        land, field, makeAtlas(pipeline::AtlasKind::Diffuse), makeAtlas(pipeline::AtlasKind::Normal), matStats);
    pipeline::SaveTerrainMaterials(folder, field, matData);
    return svt;
}

// Exercise 0-Horizon's active-cell static meshlet build, view projection, cut selection,
// index emission, and dynamic D3D11 index-buffer upload on the shared WARP device/context.
unsigned ExerciseActiveCellStaticCut(ID3D11Device* dev, ID3D11DeviceContext* ctx, const XMMATRIX& viewProj,
                                     const XMFLOAT3& eye, UINT w, UINT h)
{
    struct ActiveVertex { float x, y, z, pad; };
    std::vector<ActiveVertex> verts;
    std::vector<std::uint16_t> indices;
    constexpr unsigned grid = 9; // 8x8 quads = 128 triangles
    for (unsigned r = 0; r < grid; ++r) {
        for (unsigned c = 0; c < grid; ++c) {
            const float fx = (float(c) / float(grid - 1) - 0.5f) * 320.f;
            const float fz = (float(r) / float(grid - 1)) * 220.f + 260.f;
            verts.push_back({fx, -120.f, fz, 0.f});
        }
    }
    for (unsigned r = 0; r + 1 < grid; ++r) {
        for (unsigned c = 0; c + 1 < grid; ++c) {
            const auto a = static_cast<std::uint16_t>(r * grid + c);
            const auto b = static_cast<std::uint16_t>(a + 1);
            const auto d = static_cast<std::uint16_t>(a + grid);
            const auto e = static_cast<std::uint16_t>(d + 1);
            indices.insert(indices.end(), {a, b, e, a, e, d});
        }
    }
    snan::active::Source src{};
    src.vertices = std::as_bytes(std::span{verts});
    src.indices = std::as_bytes(std::span{indices});
    src.stride = sizeof(ActiveVertex);
    const auto mesh = snan::active::Build(src, false);
    REQUIRE(mesh.has_value());
    REQUIRE(mesh->original == indices.size());

    XMFLOAT4X4 m{};
    XMStoreFloat4x4(&m, viewProj);
    // Row-vector clip planes: x, y, w, z columns of row-major viewProj.
    const snan::active::Plane px{m._11, m._21, m._31, m._41};
    const snan::active::Plane py{m._12, m._22, m._32, m._42};
    const snan::active::Plane pz{m._13, m._23, m._33, m._43};
    const snan::active::Plane pw{m._14, m._24, m._34, m._44};
    const auto view = snan::active::Project(px, py, pw, {eye.x, eye.y, eye.z}, float(w), float(h), 1.f, pz, 1.f);
    REQUIRE(view.has_value());

    snan::active::Policy policy{};
    policy.frustum = true;
    policy.cones = false;
    snan::active::Cut cut{};
    REQUIRE(snan::active::Select(*mesh, *view, policy, cut));
    REQUIRE(cut.count > 0u);

    std::vector<std::uint16_t> emitted(cut.count);
    REQUIRE(snan::active::Emit(*mesh, cut, emitted));

    // Upload emitted cut into a dynamic D3D11 index buffer on the shared device/context,
    // mirroring ActiveIndexCache slot interaction without corrupting renderer state.
    D3D11_BUFFER_DESC ibDesc{};
    ibDesc.ByteWidth = static_cast<UINT>(emitted.size() * sizeof(std::uint16_t));
    ibDesc.Usage = D3D11_USAGE_DYNAMIC;
    ibDesc.BindFlags = D3D11_BIND_INDEX_BUFFER;
    ibDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ComPtr<ID3D11Buffer> ib;
    REQUIRE(SUCCEEDED(dev->CreateBuffer(&ibDesc, nullptr, &ib)));
    D3D11_MAPPED_SUBRESOURCE mapped{};
    REQUIRE(SUCCEEDED(ctx->Map(ib.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)));
    std::memcpy(mapped.pData, emitted.data(), ibDesc.ByteWidth);
    ctx->Unmap(ib.Get(), 0);
    ctx->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
    ctx->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);
    return cut.count;
}
} // namespace

TEST_CASE("0.3.0 coexistence: default-OFF, pairwise, and ALL-3-ON render cleanly on WARP",
          "[stage1][gpu][coexistence][0.3.0]")
{
    static_assert(kStatCount == 18u);
    static_assert(kStreamFeedbackBaseBytes == 72u);

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    test::MakeDevice(dev, ctx);
    REQUIRE((test::HardwareTests() || test::IsSoftware(dev.Get())));

    constexpr UINT w = 481, h = 271;
    CoexistTempDir temp("snan-coexist-030");
    const fs::path svtPath = BuildSyntheticVirtualTerrain(temp.path);
    const fs::path hostDir = temp.path / "host_shaders";
    fs::create_directories(hostDir);
    WriteTestHostShaders(hostDir / "Common");

    const auto scene = BuildCoexistenceObjectScene();
    const auto color = MakeColorSurface(dev.Get(), w, h, DXGI_FORMAT_R16G16B16A16_FLOAT);
    const auto depth = MakeDepthSurface(dev.Get(), w, h);

    std::array<ColorSurface, 8> csTargets;
    NativeLightingInputs native{};
    for (std::size_t i = 0; i < csTargets.size(); ++i) {
        csTargets[i] = MakeColorSurface(dev.Get(), w, h, DXGI_FORMAT_R16G16B16A16_FLOAT);
        native.targets[i] = csTargets[i].rtv.Get();
    }
    const float sharedCbData[37 * 4]{};
    const D3D11_BUFFER_DESC cbDesc{sizeof(sharedCbData), D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    const D3D11_SUBRESOURCE_DATA cbInit{sharedCbData, 0, 0};
    REQUIRE(SUCCEEDED(dev->CreateBuffer(&cbDesc, &cbInit, &native.constants[5])));

    struct Mode
    {
        const char* name;
        bool swRaster;
        bool activeCell;
        bool virtualTerrain;
    };
    constexpr Mode modes[] = {
        {"default-OFF",     false, false, false},
        {"SW-only",         true,  false, false},
        {"Active-only",     false, true,  false},
        {"VT-only",         false, false, true},
        {"SW+Active",       true,  true,  false},
        {"SW+VT",           true,  false, true},
        {"Active+VT",       false, true,  true},
        {"ALL-3-ON",        true,  true,  true},
    };

    const XMFLOAT3 eye{0.f, -1000.f, 550.f};
    const XMMATRIX view = XMMatrixLookAtRH(
        XMVectorSet(eye.x, eye.y, eye.z, 1.f),
        XMVectorSet(0.f, 0.f, 360.f, 1.f),
        XMVectorSet(0.f, 0.f, 1.f, 0.f));
    const XMMATRIX proj = XMMatrixPerspectiveFovRH(XM_PI / 3.f, float(w) / float(h), 10.f, 100000.f);
    const XMMATRIX viewProj = view * proj;

    for (const bool useCommunityShaders : {false, true}) {
        CAPTURE(useCommunityShaders);
        D3D11NaniteRenderer renderer;
        RendererConfig cfg;
        cfg.width = w;
        cfg.height = h;
        cfg.chunkCapacity = 2048;
        cfg.candidateCapacity = 1024;
        cfg.survivorCapacity = 2048;
        cfg.visibleTriangleCapacity = 65536;
        std::string err;
        REQUIRE(renderer.InitializeExternal(dev.Get(), ctx.Get(), cfg, StandaloneShaders(SNAN_SHADER_DIR), &err));
        REQUIRE(UploadScene(renderer, scene, &err));
        if (useCommunityShaders) {
            const bool loaded = renderer.LoadNativeLighting(fs::path(PROJECT_ROOT) / "src/viewer", hostDir, &err);
            INFO(err);
            REQUIRE(loaded);
        }

        std::uint64_t frame = 1;
        for (const auto& m : modes) {
            CAPTURE(m.name, m.swRaster, m.activeCell, m.virtualTerrain);
            if (m.virtualTerrain) {
                auto vt = VirtualTerrainPass::Load(dev.Get(), StandaloneShaders(SNAN_SHADER_DIR), svtPath, 0x3cu, 0x03000001ull);
                REQUIRE(vt != nullptr);
                renderer.SetVirtualTerrain(std::move(vt));
                REQUIRE(renderer.HasVirtualTerrain());
            } else {
                renderer.SetVirtualTerrain(nullptr);
                REQUIRE_FALSE(renderer.HasVirtualTerrain());
            }

            ExternalRenderParams p{};
            p.rtWidth = w;
            p.rtHeight = h;
            p.viewport = {0.f, 0.f, float(w), float(h), 0.f, 1.f};
            p.cameraWorldPos = p.posAdjust = p.prevPosAdjust = eye;
            p.view = StoreMat(view);
            p.viewProj = p.viewProjUnjittered = p.prevViewProj = p.prevViewProjUnjittered = StoreMat(viewProj);
            p.projY = XMVectorGetY(proj.r[1]);
            p.zNear = 10.f;
            p.zFar = 100000.f;
            p.mainRTV = useCommunityShaders ? csTargets[0].rtv.Get() : color.rtv.Get();
            p.skyrimDSV = depth.dsv.Get();
            p.skyrimDepthSRV = depth.srv.Get();
            p.nativeLighting = useCommunityShaders ? &native : nullptr;
            p.enableGrass = false;
            p.softwareRaster = m.swRaster;
            p.forceSm5Raster = m.swRaster;
            if (m.virtualTerrain) p.virtualTerrainGrid = world::LandCoord{0, -10};

            // Run 2 frames per mode so both cold-frame visibility/SW raster and
            // Hi-Z Phase 2 / adaptive coverage paths execute cleanly without hazards.
            for (int step = 0; step < 2; ++step) {
                p.mainFrameNumber = frame++;
                p.forceSm5Raster = m.swRaster && (step == 0);
                const float clear[4]{0.f, 0.f, 0.f, 0.f};
                if (useCommunityShaders) {
                    for (const auto& t : csTargets) ctx->ClearRenderTargetView(t.rtv.Get(), clear);
                } else {
                    ctx->ClearRenderTargetView(color.rtv.Get(), clear);
                }
                ctx->ClearDepthStencilView(depth.dsv.Get(), D3D11_CLEAR_DEPTH, 1.f, 0);

                if (m.activeCell) {
                    const unsigned activeIdx = ExerciseActiveCellStaticCut(dev.Get(), ctx.Get(), viewProj, eye, w, h);
                    CHECK(activeIdx > 0u);
                }

                REQUIRE(renderer.RenderIntoExternalTargets(p));
                if (useCommunityShaders) CHECK(renderer.NativeLightingResolved());

                const auto stats = renderer.ReadbackLastFrameStats();
                REQUIRE(stats.valid);
                CHECK(stats.OverflowFlags() == 0u);
                CHECK(stats.DrawnClusters() >= 4u);
                if (m.swRaster) {
                    CHECK(stats.raw[kStatSoftwareClusters] > 0u);
                } else {
                    CHECK(stats.raw[kStatSoftwareClusters] == 0u);
                }
                if (m.virtualTerrain) {
                    const auto vtStats = renderer.ReadbackTerrainStats();
                    CHECK(vtStats.triangles() > 0u);
                }

                std::vector<float> z;
                REQUIRE(renderer.ReadbackDepth(z));
                REQUIRE(z.size() == std::size_t(w) * std::size_t(h));
                std::size_t covered = 0;
                for (float d : z) {
                    REQUIRE(std::isfinite(d));
                    covered += (d > 0.f);
                }
                CHECK(covered > 100u);
            }
            CHECK(renderer.DrainDebugMessages().empty());
        }
    }
    ctx->ClearState();
}
