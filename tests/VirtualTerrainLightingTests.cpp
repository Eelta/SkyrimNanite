// Optional comparison with the installed landscape pixel shader. Both programs run on the
// same software device. The fixture never needs a game, a GPU, or a copy of a host shader.
#include "viewer/NativeLighting.h"
#include "viewer/StandaloneD3D11.h"
#include <catch2/catch_test_macros.hpp>
#include <d3d11shader.h>
#include <d3dcompiler.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <optional>
#include <random>
#include <span>
#include <string_view>
#include <utility>

namespace {
namespace fs = std::filesystem;
using namespace snan::viewer;
using Microsoft::WRL::ComPtr;

struct Fixture {
    fs::path root, plugin, settings, shader, sources;
    explicit Fixture(fs::path source = fs::path(PROJECT_ROOT) / "src/viewer/Shaders") : sources(std::move(source)) {
        do { root = fs::temp_directory_path() / ("snan-land-" + std::to_string(std::random_device{}())); }
        while (!fs::create_directory(root));
        plugin = root / "SkyrimNanite";
        shader = plugin / "Shaders/CommunityLighting.hlsl";
        settings = root / "CommunityShaders/SettingsUser.json";
        fs::create_directories(shader.parent_path());
        fs::create_directories(settings.parent_path());
        fs::copy_file(sources / "NativeSurface.hlsli", shader.parent_path() / "NativeSurface.hlsli");
    }
    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;
    ~Fixture() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    void configure(bool linear, bool blend, bool materials = true) const {
        // Compare the same lighting without depending on captured terrain or sky-shadow maps.
        std::ofstream(settings) << R"({"Disable at Boot":{"PhysicalSky":true,"ExponentialHeightFog":true,
            "CloudShadows":true,"TerrainShadows":true,"GrassLighting":true,"ImageBasedLighting":true,
            "Effects11":true,"LinearLighting":)" << std::boolalpha << !linear
            << R"(,"LODBlending":)" << !blend << R"(,"ExtendedMaterials":)" << !materials << "}}";
    }
    std::vector<char> compile(const fs::path& host, bool enabled, bool reference = false,
                              bool* usesPages = nullptr, bool resident = false) const {
        std::ofstream source(shader);
        if (reference) {
            if (resident) source << R"(
#define LOD
#define EXTENDED_MATERIALS
#define EM_TERRAIN_VT
#define WETNESS_EFFECTS
)";
            // Use the installed shader directly. The wrapper selects the host's LOD land permutation.
            source << R"(
#define main Resolve
#define VC
#define MODELSPACENORMALS
#define LODLANDSCAPE
#define LOD_BLENDING
#include "Lighting.hlsl"
)";
        } else {
            source << std::ifstream(sources / "CommunityLighting.hlsl").rdbuf();
        }
        source.close();
        REQUIRE(source.good());
        UINT row{};
        std::string error;
        const auto code = community::CompileLighting(plugin, host, enabled, row, &error, usesPages);
        INFO(error);
        REQUIRE(code.has_value());
        return *code;
    }
};

using Pixel = std::array<float, 4>;
// Objects, grass classes, uncovered sky, then six terrain colors including dark rock and bright snow.
constexpr std::array<unsigned, 11> colors{
    0xff5c87b0, 0x405c87b0, 0x805c87b0, 0xbf5c87b0, 0,
    0xf25c87b0, 0xf2322018, 0xf2e4d9cf, 0xf24a7a52, 0xf27c634e, 0xf2ffffff
};
constexpr UINT width = UINT(colors.size());
constexpr UINT firstLand = 5;
// Negative CELL coordinates beyond the page table's first wrap on both axes.
constexpr Pixel farOrigin{-131328, -66048, 0, 0};
struct Result {
    std::array<std::array<Pixel, width>, 8> mrt{};
    std::array<float, width> depth{};
};
constexpr Pixel sun{.75f, .875f, 1.f, 1.f}, direction{0.f, .6f, .8f, 0.f};
constexpr float height = 12288.f;
struct Controls {
    bool linear{};
    float gamma{1}, brightness{1};
    bool moving{};
};

constexpr DirectX::XMFLOAT4X4 identity{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
NativeResolveConstants resolveConstants() {
    NativeResolveConstants cb{};
    cb.invViewProjRel = cb.skyViewProjRel = identity;
    cb.invViewProjRel._33 = -2 * height;
    cb.skyViewProjRel._33 = -0.5f / height;
    cb.viewportSize[0] = float(width);
    cb.viewportSize[1] = cb.sourceScale[0] = cb.sourceScale[1] = cb.maxDepth = cb.grassBrightnessScale = 1;
    return cb;
}

// Write the constants by reflected name, never by a particular version's byte offsets.
void setConstant(std::span<char> bytes, std::string_view name, ID3D11ShaderReflectionType* type, Controls c) {
    auto put = [&](const auto& value) {
        REQUIRE(bytes.size() >= sizeof(value));
        std::memcpy(bytes.data(), &value, sizeof(value));
    };
    if (const auto ns = name.rfind("::"); ns != name.npos) name.remove_prefix(ns + 2);
    if (name == "CameraView" || name == "CameraViewProj" || name == "CameraViewProjUnjittered" ||
        name == "CameraPreviousViewProjUnjittered") put(identity);
    if (name == "DynamicResolutionParams1" || name == "DynamicResolutionParams2" || name == "MaterialData")
        put(Pixel{1,1,1,1});
    if (name == "DirLightDirection" || name == "DirLightColor") {
        const auto& rgb = name == "DirLightDirection" ? direction : sun;
        put(std::array{rgb[0], rgb[1], rgb[2]});
    }
    if (name == "TonemapOwner") put(unsigned(c.linear));
    if (name == "PreExposure" || name == "RcpPreExposure") put(1.f);
    const auto field = [&](const char* key, auto value) {
        D3D11_SHADER_TYPE_DESC td{};
        if (auto* member = type->GetMemberTypeByName(key); member && SUCCEEDED(member->GetDesc(&td))) {
            REQUIRE(td.Offset + sizeof(value) <= bytes.size());
            std::memcpy(bytes.data() + td.Offset, &value, sizeof(value));
        }
    };
    if (c.moving) {
        // Offset a previous clip-space coordinate. Both resolves must emit the same nonzero motion.
        if (name == "CameraPreviousViewProjUnjittered") {
            auto previous = identity;
            previous._14 = .125f;
            previous._24 = -.0625f;
            put(previous);
        }
        // The finest resident page in the fixture spans 1024 world units.
        // Keep the eye strictly inside the last row and column of that signed table.
        if (name == "CameraPosAdjust" || name == "CameraPreviousPosAdjust")
            put(farOrigin);
        if (name == "PreExposure") put(c.linear ? 1.75f : 1.f);
        if (name == "RcpPreExposure") put(c.linear ? 1.f / 1.75f : 1.f);
        if (name == "truePBRSettings") {
            field("EnableMicroShadows", 1u);
            field("MicroShadowStrength", .9f);
        }
        // Native land uses a 3x4 affine ambient transform. The combined resolve sees
        // its equivalent in the per-frame first-order spherical harmonics.
        constexpr std::array sky{.14f, .18f, .23f};
        constexpr float slope = .05f;
        if (name == "DirectionalAmbient")
            put(std::array{Pixel{0,0,slope,sky[0]}, Pixel{0,0,slope,sky[1]}, Pixel{0,0,slope,sky[2]}});
        if (name == "AmbientSHR" || name == "AmbientSHG" || name == "AmbientSHB") {
            const float value = sky[name.back() == 'R' ? 0 : name.back() == 'G' ? 1 : 2];
            put(Pixel{value / .2820947918f, 0, slope / .4886025119f, 0});
        }
    }
    if (name == "linearLightingSettings") {
        field("enableLinearLighting", unsigned(c.linear));
        field("isDirLightLinear", 1u);
        field("colorGamma", 1.8f);
        field("diffuseGamma", 1.8f);
        for (auto key : {"directionalLightMult", "vanillaDiffuseColorMult", "ambientMult", "dirLightMult",
                         "diffuseCurve", "diffuseWhiteReflectance", "lightGamma", "ambientGamma", "emitColorGamma"})
            field(key, 1.f);
    }
    if (name == "grassLightingSettings") field("BasicGrassBrightness", 1.f);
    if (name == "lodBlendingSettings") {
        field("LODTerrainGamma", c.gamma);
        field("LODTerrainBrightness", c.brightness);
    }
}

struct Warp {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11SamplerState> sampler;
    std::array<ComPtr<ID3D11Texture2D>, 8> targets;
    std::array<ComPtr<ID3D11RenderTargetView>, 8> views;
    ComPtr<ID3D11Texture2D> depth;
    ComPtr<ID3D11DepthStencilView> dsv;

    Warp() {
        REQUIRE(standaloneWarpOnly);
        UINT flags{};
        REQUIRE(SUCCEEDED(CreateStandaloneDevice(flags, &device, &context)));
        constexpr char source[] = R"(
struct Vertex {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
    float4 world : POSITION1;
    float4 previous : POSITION2;
    float4 color : COLOR0;
    float4 fog : COLOR1;
    float3 model : TEXCOORD12;
};
Vertex Main(uint id : SV_VertexID) {
    Vertex o = (Vertex)0;
    o.uv = float2((id << 1) & 2, id & 2);
    o.position = float4(o.uv * float2(2,-2) + float2(-1,1), .5, 1);
    o.world = o.previous = float4(o.position.xy, -12288, 1);
    o.color = 1;
    return o;
}
)";
        ComPtr<ID3DBlob> code;
        REQUIRE(SUCCEEDED(D3DCompile(source, sizeof(source)-1, nullptr, nullptr, nullptr, "Main", "vs_5_0",
                                     D3DCOMPILE_ENABLE_STRICTNESS, 0, &code, nullptr)));
        REQUIRE(SUCCEEDED(device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &vs)));
        D3D11_SAMPLER_DESC s{};
        s.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        s.AddressU = s.AddressV = s.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        s.ComparisonFunc = D3D11_COMPARISON_NEVER;
        s.MaxAnisotropy = 1;
        s.MaxLOD = D3D11_FLOAT32_MAX;
        REQUIRE(SUCCEEDED(device->CreateSamplerState(&s, &sampler)));
        D3D11_TEXTURE2D_DESC d{};
        d.Width = width;
        d.Height = d.ArraySize = d.MipLevels = d.SampleDesc.Count = 1;
        d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        d.BindFlags = D3D11_BIND_RENDER_TARGET;
        for (UINT i = 0; i < targets.size(); ++i) {
            REQUIRE(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &targets[i])));
            REQUIRE(SUCCEEDED(device->CreateRenderTargetView(targets[i].Get(), nullptr, &views[i])));
        }
        d.Format = DXGI_FORMAT_D32_FLOAT;
        d.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        REQUIRE(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &depth)));
        REQUIRE(SUCCEEDED(device->CreateDepthStencilView(depth.Get(), nullptr, &dsv)));
    }

    void constants(std::span<const char> shader, Controls c, bool pages) const {
        ComPtr<ID3D11ShaderReflection> reflection;
        REQUIRE(SUCCEEDED(D3DReflect(shader.data(), shader.size(), IID_PPV_ARGS(&reflection))));
        D3D11_SHADER_DESC desc{};
        REQUIRE(SUCCEEDED(reflection->GetDesc(&desc)));
        for (UINT i = 0; i < desc.ConstantBuffers; ++i) {
            auto* cb = reflection->GetConstantBufferByIndex(i);
            D3D11_SHADER_BUFFER_DESC d{};
            REQUIRE(SUCCEEDED(cb->GetDesc(&d)));
            if (d.Type != D3D_CT_CBUFFER) continue;
            D3D11_SHADER_INPUT_BIND_DESC binding{};
            REQUIRE(SUCCEEDED(reflection->GetResourceBindingDescByName(d.Name, &binding)));
            std::vector<char> bytes(d.Size);
            if (std::string_view(d.Name) == "NaniteResolveCB") {
                auto rc = resolveConstants();
                rc.terrainPages = unsigned(pages);
                REQUIRE(sizeof(rc) == bytes.size());
                std::memcpy(bytes.data(), &rc, sizeof(rc));
            } else {
                for (UINT j = 0; j < d.Variables; ++j) {
                    auto* variable = cb->GetVariableByIndex(j);
                    D3D11_SHADER_VARIABLE_DESC v{};
                    REQUIRE(SUCCEEDED(variable->GetDesc(&v)));
                    if (!(v.uFlags & D3D_SVF_USED)) continue;
                    REQUIRE(v.StartOffset + v.Size <= bytes.size());
                    setConstant(std::span(bytes).subspan(v.StartOffset, v.Size), v.Name, variable->GetType(), c);
                }
            }
            D3D11_BUFFER_DESC bd{d.Size, D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER};
            const D3D11_SUBRESOURCE_DATA data{bytes.data()};
            ComPtr<ID3D11Buffer> buffer;
            REQUIRE(SUCCEEDED(device->CreateBuffer(&bd, &data, &buffer)));
            context->PSSetConstantBuffers(binding.BindPoint, 1, buffer.GetAddressOf());
        }
    }

    template <class T> void input(UINT slot, DXGI_FORMAT format, const std::array<T, width>& row) const {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = width;
        d.Height = d.ArraySize = d.MipLevels = d.SampleDesc.Count = 1;
        d.Format = format;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        d.Usage = D3D11_USAGE_IMMUTABLE;
        const D3D11_SUBRESOURCE_DATA data{row.data(), sizeof(row)};
        ComPtr<ID3D11Texture2D> tex;
        ComPtr<ID3D11ShaderResourceView> srv;
        REQUIRE(SUCCEEDED(device->CreateTexture2D(&d, &data, &tex)));
        REQUIRE(SUCCEEDED(device->CreateShaderResourceView(tex.Get(), nullptr, &srv)));
        context->PSSetShaderResources(slot, 1, srv.GetAddressOf());
    }

    template <class T> void read(ID3D11Texture2D* tex, std::array<T, width>& row) const {
        D3D11_TEXTURE2D_DESC d{};
        tex->GetDesc(&d);
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> result;
        REQUIRE(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &result)));
        context->CopyResource(result.Get(), tex);
        D3D11_MAPPED_SUBRESOURCE data{};
        REQUIRE(SUCCEEDED(context->Map(result.Get(), 0, D3D11_MAP_READ, 0, &data)));
        std::memcpy(row.data(), data.pData, sizeof(row));
        context->Unmap(result.Get(), 0);
    }

    Result draw(std::span<const char> shader, Controls c, bool reference = false,
                const NativeLightingInputs* pages = nullptr) const {
        context->ClearState();
        ComPtr<ID3D11PixelShader> ps;
        REQUIRE(SUCCEEDED(device->CreatePixelShader(shader.data(), shader.size(), nullptr, &ps)));
        constants(shader, c, pages != nullptr);
        if (pages) {
            REQUIRE(pages->HasTerrainPages());
            for (UINT slot : {23u, 105u})
                context->PSSetShaderResources(slot, 1, pages->textures[slot].GetAddressOf());
        }
        auto albedo = colors;
        std::array<Pixel, width> normals{};
        std::array<unsigned, width> vertices{};
        std::array<float, width> depths{};
        if (reference) {
            for (auto& color : albedo) color |= 0xff000000u;
            normals.fill(Pixel{.5f,1,.5f,0});
        } else {
            vertices.fill(0x00ffffffu);
            depths.fill(.5f);
            depths[firstLand - 1] = 0;
            input(3, DXGI_FORMAT_R8G8B8A8_UNORM, vertices);
            input(5, DXGI_FORMAT_R32_FLOAT, depths);
        }
        // Feed the same slopes to both paths. The host samples a biased XZY
        // normal, while the private target stores two signed octahedral pairs.
        constexpr std::array<float, 3> slopes[]{
            {0, 0, 1}, {.6f, 0, .8f}, {0, -.6f, .8f}, {-.8f, .48f, .36f},
            {.36f, .48f, .8f}, {-.6f, 0, .8f}
        };
        static_assert(std::size(slopes) == width - firstLand);
        for (UINT i = firstLand; i < width; ++i) {
            const auto& [x, y, z] = slopes[i - firstLand];
            const float sum = std::abs(x) + std::abs(y) + z;
            normals[i] = reference ? Pixel{.5f + .5f*x, .5f + .5f*z, .5f + .5f*y, 0} :
                                     Pixel{x/sum, y/sum, x/sum, y/sum};
        }
        input(0, DXGI_FORMAT_R8G8B8A8_UNORM, albedo);
        input(1, DXGI_FORMAT_R32G32B32A32_FLOAT, normals);
        for (UINT i : {0u, 1u, 7u, 14u}) context->PSSetSamplers(i, 1, sampler.GetAddressOf());
        const float clear[]{-1,-1,-1,-1};
        ID3D11RenderTargetView* rt[8]{};
        for (UINT i = 0; i < views.size(); ++i) {
            rt[i] = views[i].Get();
            context->ClearRenderTargetView(rt[i], clear);
        }
        context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1, 0);
        context->OMSetRenderTargets(8, rt, dsv.Get());
        const D3D11_VIEWPORT viewport{0,0,float(width),1,0,1};
        context->RSSetViewports(1, &viewport);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(vs.Get(), nullptr, 0);
        context->PSSetShader(ps.Get(), nullptr, 0);
        context->Draw(3, 0);
        context->ClearState();
        Result result;
        for (UINT i = 0; i < targets.size(); ++i) read(targets[i].Get(), result.mrt[i]);
        read(depth.Get(), result.depth);
        return result;
    }
};

// The real 2.1.3 pool is a 9216-square array of four BC3 slices. Only one tile
// is populated. All valid table entries in the fixture point at that tile.
struct Pages {
    NativeLightingInputs input;
    ComPtr<ID3D11Texture2D> table, pool;

    Pages(ID3D11Device* device) {
        auto create = [&](UINT slot, UINT side, UINT slices, DXGI_FORMAT format, ID3D11Texture2D** out) {
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = desc.Height = side;
            desc.MipLevels = desc.SampleDesc.Count = 1;
            desc.ArraySize = slices;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.Format = format;
            REQUIRE(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, out)));
            REQUIRE(SUCCEEDED(device->CreateShaderResourceView(*out, nullptr, &input.textures[slot])));
        };
        create(23, 64, 12, DXGI_FORMAT_R32_UINT, &table);
        CHECK_FALSE(input.HasTerrainPages());
        create(105, 144, 4, DXGI_FORMAT_BC3_UNORM, &pool);
        CHECK_FALSE(input.HasTerrainPages());
        input.textures[105].Reset();
        create(105, 9216, 4, DXGI_FORMAT_BC3_UNORM, pool.ReleaseAndGetAddressOf());
        REQUIRE(input.HasTerrainPages());
        std::swap(input.textures[23], input.textures[105]);
        CHECK_FALSE(input.HasTerrainPages());
        std::swap(input.textures[23], input.textures[105]);
    }

    void map(ID3D11DeviceContext* context, bool stale, UINT firstMip = 0, bool negative = false) const {
        std::array<unsigned, 64*64> entries{};
        for (UINT mip = 0; mip < 12; ++mip) {
            entries.fill(0);
            if (mip >= firstMip) {
                const auto write = [&](UINT x, UINT y) {
                    const auto tag = (((x >> 6) & 127u) << 16) | (((y >> 6) & 127u) << 23);
                    entries[64*(y & 63u) + (x & 63u)] = 0x80000000u | (tag ^ (stale ? 0x10000u : 0u));
                };
                if (negative) {
                    const auto page = [&](float v) { return UINT(int(std::floor(v / float(16u << mip)))); };
                    write(page(farOrigin[0]), page(farOrigin[1]));
                } else {
                    for (int y : {0, -1}) for (int x : {0, -1}) write(UINT(x), UINT(y));
                }
            }
            context->UpdateSubresource(table.Get(), mip, nullptr, entries.data(), 64*sizeof(unsigned), 0);
        }
    }

    void paint(ID3D11DeviceContext* context, UINT coverage, UINT power, UINT heightCode = 128) const {
        auto write = [&](UINT slice, UINT alpha, UINT r, UINT g, UINT b) {
            const UINT rgb = (r << 11) | (g << 5) | b;
            using Block = std::array<unsigned,4>;
            const Block bc3{alpha | (alpha << 8), 0, rgb | (rgb << 16), 0};
            std::array<Block, 36*36> blocks{};
            blocks.fill(bc3);
            const D3D11_BOX box{0,0,0,144,144,1};
            context->UpdateSubresource(pool.Get(), slice, &box, blocks.data(), 36*sizeof(Block), 0);
        };
        write(0, coverage, 11, 17, 8);
        write(1, 80, 19, 25, power);
        write(2, 10, 17, 5, 22);
        write(3, heightCode, 0, 0, 0);
    }
};

void compareLand(const Result& actual, const Result& expected, const Result& control, bool moving) {
    CHECK(actual.depth == control.depth);
    CHECK((actual.mrt[1][firstLand][0] != 0) == moving);
    CHECK((actual.mrt[6][firstLand][2] > 0) == moving);
    std::array<float, 8> peak{};
    for (UINT i = 0; i < width; ++i) {
        CAPTURE(i);
        if (i < firstLand) {
            for (UINT j = 0; j < peak.size(); ++j) CHECK(actual.mrt[j][i] == control.mrt[j][i]);
            continue;
        }
        CHECK(actual.depth[i] == .5f);
        CHECK(actual.depth[i] == expected.depth[i]);
        for (UINT j = 0; j < peak.size(); ++j) {
            for (UINT k = 0; k < 4; ++k) {
                const float delta = std::abs(expected.mrt[j][i][k] - actual.mrt[j][i][k]);
                REQUIRE(std::isfinite(delta));
                peak[j] = std::max(peak[j], delta);
            }
        }
    }
    for (UINT j = 0; j < peak.size(); ++j) {
        CAPTURE(j, actual.mrt[j][firstLand], expected.mrt[j][firstLand]);
        CHECK(peak[j] < .0001f);
    }
    std::printf(" motion=%d", int(moving));
    for (float error : peak) std::printf(" %.7g", double(error));
    std::puts("");
}
} // namespace

TEST_CASE("Virtual terrain follows the installed landscape G-buffer and LOD controls",
          "[.][community-terrain]") {
    wchar_t name[32768]{};
    const auto length = GetEnvironmentVariableW(L"SNAN_TEST_HOST_SHADERS", name, 32768);
    REQUIRE((length > 0 && length < 32768));
    const fs::path host(name);
    const bool modern = fs::is_regular_file(host / "Common/ColorManagement.hlsli");
    Fixture fixture;
    Warp warp;
    for (const bool linear : {false, true}) {
        CAPTURE(linear);
        fixture.configure(linear, true);
        const auto reference = fixture.compile(host, true, true);
        const auto on = fixture.compile(host, true);
        const auto off = fixture.compile(host, false);
        fixture.configure(linear, false);
        const auto disabled = fixture.compile(host, true);
        for (const bool moving : {false, true}) {
            CAPTURE(moving);
            const auto unscaled = warp.draw(on, {linear, 1, 1, moving});
            const Controls adjusted{linear, 1.25f, .72f, moving};
            const auto original = warp.draw(off, adjusted);
            const auto unchanged = warp.draw(disabled, adjusted);
            const auto expected = warp.draw(reference, adjusted, true);
            const auto actual = warp.draw(on, adjusted);
            const auto noFeatures = warp.draw(on, {linear, 0, 0, moving});
            REQUIRE(unchanged.depth == unscaled.depth);
            for (UINT j = 0; j < unscaled.mrt.size(); ++j) {
                CAPTURE(j);
                CHECK(unchanged.mrt[j] == unscaled.mrt[j]);
                CHECK(noFeatures.mrt[j] == unscaled.mrt[j]);
            }
            CHECK(actual.depth[firstLand - 1] == 1);
            CHECK(actual.mrt[3][firstLand][0] < original.mrt[3][firstLand][0]);
            CHECK(actual.mrt[0][firstLand][0] > 0);
            CHECK(expected.mrt[0][firstLand][0] > 0);
            CHECK(expected.mrt[7][firstLand][1] == float(modern));
            std::printf("VTCS LAND linear=%d", int(linear));
            compareLand(actual, expected, original, moving);
        }
    }
}

TEST_CASE("Resident landscape pages use host normals and specular with exact fallback",
          "[.][community-shading]") {
    wchar_t name[32768]{};
    const auto length = GetEnvironmentVariableW(L"SNAN_TEST_HOST_SHADERS", name, 32768);
    REQUIRE((length > 0 && length < 32768));
    const fs::path host(name);
    const bool supported = fs::is_regular_file(host / "ExtendedMaterials/ExtendedMaterialsTerrainVT.hlsli");
    Fixture fixture;
    Warp warp;
    fixture.configure(true, true, false);
    bool usesPages{};
    const auto disabled = fixture.compile(host, true, false, &usesPages);
    REQUIRE_FALSE(usesPages);
    fixture.configure(true, true);
    const auto enabled = fixture.compile(host, true, false, &usesPages);
    REQUIRE(usesPages == supported);
    if (supported) {
        Pages pages(warp.device.Get());
        auto* context = warp.context.Get();
        for (bool linear : {false, true}) {
            CAPTURE(linear);
            fixture.configure(linear, true);
            const auto code = fixture.compile(host, true, false, &usesPages);
            REQUIRE(usesPages);
            const auto reference = fixture.compile(host, true, true, &usesPages, true);
            REQUIRE(usesPages);
            for (const bool moving : {false, true}) {
                CAPTURE(moving);
                const Controls c{linear, 1.25f, .72f, moving};
                const auto missing = warp.draw(code, c);
                const auto checkFallback = [&] {
                    const auto test = warp.draw(code, c, false, &pages.input);
                    CHECK(test.depth == missing.depth);
                    for (UINT j = 0; j < test.mrt.size(); ++j) CHECK(test.mrt[j] == missing.mrt[j]);
                };
                pages.paint(context, 255, 0);
                pages.map(context, true, 6, moving);
                checkFallback();  // position wrapped onto a stale page
                pages.map(context, false, 12);
                checkFallback();  // all levels invalid
                pages.map(context, false, 6, moving);
                pages.paint(context, 0, 0);
                checkFallback();  // resident, but zero land coverage
                for (UINT coverage : {255u, 128u}) for (UINT power : {0u, 8u}) {
                    CAPTURE(coverage, power);
                    pages.paint(context, coverage, power, 0);
                    const auto actual = warp.draw(code, c, false, &pages.input);
                    const auto expected = warp.draw(reference, c, true, &pages.input);
                    pages.paint(context, coverage, power, 255);
                    const auto high = warp.draw(code, c, false, &pages.input);
                    CHECK(high.depth == actual.depth);
                    CHECK(high.mrt == actual.mrt);
                    CHECK(actual.mrt[3][firstLand] != missing.mrt[3][firstLand]);
                    CHECK(actual.mrt[2][firstLand] != missing.mrt[2][firstLand]);
                    CHECK(actual.mrt[4][firstLand][0] > 0);
                    CHECK((actual.mrt[2][firstLand][2] > 0) == (power == 0));
                    std::printf("VTCS page linear=%d coverage=%u power=%u", int(linear), coverage, power);
                    compareLand(actual, expected, missing, moving);
                }
            }
        }
    } else {
        const auto baseline = warp.draw(disabled, {true});
        const auto test = warp.draw(enabled, {true});
        CHECK(test.depth == baseline.depth);
        CHECK(test.mrt == baseline.mrt);
    }
}

TEST_CASE("Terrain resolve honors the installed shader feature set at startup", "[.][community-boot]") {
    wchar_t name[32768]{};
    const auto length = GetEnvironmentVariableW(L"SNAN_TEST_HOST_SHADERS", name, 32768);
    REQUIRE((length > 0 && length < 32768));
    const fs::path host(name);
    const bool pool = fs::is_regular_file(host / "ExtendedMaterials/ExtendedMaterialsTerrainVT.hlsli");
    Fixture fixture;
    // An optional prior release makes the off-state check cover the entire pixel shader,
    // including the resource table, on each installed host and each boot configuration.
    std::optional<Fixture> prior;
    const auto old = GetEnvironmentVariableW(L"SNAN_TEST_PREVIOUS_SHADERS", name, 32768);
    REQUIRE(old < 32768);
    if (old) prior.emplace(fs::path(name));
    Warp warp;
    for (const auto* settings : {"{}", R"({"Linear Lighting":{"enableACEScg":true}})",
                                 R"({"Disable at Boot":{"LinearLighting":true}})",
                                 R"({"Disable at Boot":{"PostProcessing":true,"PhysicalSky":true,"Effects11":true}})"}) {
        INFO(settings);
        std::ofstream(fixture.settings) << settings;
        for (const bool terrain : {false, true}) {
            CAPTURE(terrain);
            bool pages{};
            const auto shader = fixture.compile(host, terrain, false, &pages);
            CHECK(pages == (pool && terrain));
            if (prior && !terrain) {
                std::ofstream(prior->settings) << settings;
                const auto reference = prior->compile(host, false);
                const bool identical = reference == shader;
                CHECK(identical);
                std::printf("VTCS previous identical=%d bytes=%zu\n", int(identical), shader.size());
            }
            ComPtr<ID3D11PixelShader> ps;
            REQUIRE(SUCCEEDED(warp.device->CreatePixelShader(shader.data(), shader.size(), nullptr, &ps)));
            ComPtr<ID3D11ShaderReflection> reflection;
            REQUIRE(SUCCEEDED(D3DReflect(shader.data(), shader.size(), IID_PPV_ARGS(&reflection))));
            D3D11_SHADER_DESC desc{};
            REQUIRE(SUCCEEDED(reflection->GetDesc(&desc)));
            CHECK(desc.OutputParameters == 9); // 8 targets and SV_Depth
            std::printf("VTCS boot terrain=%d pages=%d instructions=%u samples=%u\n",
                        int(terrain), int(pages), desc.InstructionCount, desc.TextureNormalInstructions);
        }
    }
}
