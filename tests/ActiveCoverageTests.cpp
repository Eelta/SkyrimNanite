#include "ActiveCellCoverage.h"
#include "ActiveCellBindings.h"
#include "ActiveIndexCache.h"
#include "core/StaticMeshCut.h"
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <fstream>
#include <string>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <d3dcompiler.h>
#include <span>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace snan::skse::activecell;
using Microsoft::WRL::ComPtr;

TEST_CASE("Coverage probes see missing triangles and only the original call writes to all targets", "[active-cell]") {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                       D3D11_SDK_VERSION, &device, nullptr, &ctx)));
    CoverageAudit audit;
    REQUIRE(audit.Open(*ctx.Get()));
    REQUIRE_FALSE(audit.Open(*ctx.Get()));
    constexpr char shader[] = R"(
        float4 vs(uint id : SV_VertexID) : SV_Position {
            float2 p = id % 3 == 0 ? float2(-1,1) : (id % 3 == 1 ? float2(3,1) : float2(-1,-3));
            return float4(p.x + (id >= 3 ? 8 : 0), p.y, 0.5, 1);
        }
        struct Output {
            float4 a : SV_Target0; float4 b : SV_Target1; float4 c : SV_Target2; float4 d : SV_Target3;
            float4 e : SV_Target4; float4 f : SV_Target5; float4 g : SV_Target6; float4 h : SV_Target7;
        };
        Output ps() {
            Output o;
            o.a = o.b = o.c = o.d = o.e = o.f = o.g = o.h = float4(0.25, 0, 0, 1);
            return o;
        }
    )";
    auto compile = [&](const char* name, const char* profile) {
        ComPtr<ID3DBlob> code, errors;
        const auto status = D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr,
                                       name, profile, 0, 0, &code, &errors);
        if (errors) WARN(static_cast<char*>(errors->GetBufferPointer()));
        REQUIRE(SUCCEEDED(status));
        return code;
    };
    auto vs = compile("vs", "vs_5_0");
    auto ps = compile("ps", "ps_5_0");
    ComPtr<ID3D11VertexShader> vertex;
    ComPtr<ID3D11PixelShader> pixel;
    REQUIRE(SUCCEEDED(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vertex)));
    REQUIRE(SUCCEEDED(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &pixel)));
    ctx->VSSetShader(vertex.Get(), nullptr, 0);
    ctx->PSSetShader(pixel.Get(), nullptr, 0);

    Bindings b;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = 16;
    desc.ArraySize = desc.SampleDesc.Count = desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    std::array<ComPtr<ID3D11Texture2D>, 8> color;
    ID3D11RenderTargetView* targets[8]{};
    for (unsigned i = 0; i < 8; ++i) {
        REQUIRE(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &color[i])));
        REQUIRE(SUCCEEDED(device->CreateRenderTargetView(color[i].Get(), nullptr, &b.rt[i])));
        targets[i] = b.rt[i].Get();
        const float clear[4]{};
        ctx->ClearRenderTargetView(targets[i], clear);
    }
    auto stage = desc;
    stage.Usage = D3D11_USAGE_STAGING;
    stage.BindFlags = 0;
    stage.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> read;
    REQUIRE(SUCCEEDED(device->CreateTexture2D(&stage, nullptr, &read)));
    desc.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    ComPtr<ID3D11Texture2D> depth;
    REQUIRE(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &depth)));
    REQUIRE(SUCCEEDED(device->CreateDepthStencilView(depth.Get(), nullptr, &b.dsv)));
    SECTION("cached formats are valid only for the exact frame's bound views") {
        FrameOutputs cache;
        Outputs descriptions;
        descriptions.format.fill(DXGI_FORMAT_R8G8B8A8_UNORM);
        descriptions.depth = desc.Format;
        descriptions.width = descriptions.height = 16;
        descriptions.singleSample = true;
        Outputs sample;
        sample.viewport.Width = 11;
        sample.writesColor = false;
        sample.compare = D3D11_COMPARISON_GREATER_EQUAL;
        CHECK_FALSE(cache.Read(b.rt, b.dsv.Get(), depth.Get(), sample));
        cache.Remember(b.rt, b.dsv.Get(), depth.Get(), descriptions);
        CHECK(cache.Read(b.rt, b.dsv.Get(), depth.Get(), sample));
        CHECK(sample.format == descriptions.format);
        CHECK(sample.depth == desc.Format);
        CHECK(sample.mainDepth);
        CHECK(sample.sameTargets);
        CHECK(sample.singleSample);
        CHECK(sample.width == 16);
        CHECK(sample.height == 16);
        CHECK(sample.viewport.Width == 11);
        CHECK_FALSE(sample.writesColor);
        CHECK(sample.compare == D3D11_COMPARISON_GREATER_EQUAL);
        for (unsigned slot = 0; slot < b.rt.size(); ++slot) {
            auto other = b.rt;
            other[slot] = other[(slot + 1) % other.size()];
            CHECK_FALSE(cache.Read(other, b.dsv.Get(), depth.Get(), sample));
            other[slot].Reset();
            CHECK_FALSE(cache.Read(other, b.dsv.Get(), depth.Get(), sample));
        }
        CHECK_FALSE(cache.Read(b.rt, nullptr, depth.Get(), sample));
        CHECK_FALSE(cache.Read(b.rt, b.dsv.Get(), color[0].Get(), sample));
        CHECK(cache.hits == 1);
        cache.Clear();
        CHECK(cache.hits == 0);
        CHECK_FALSE(cache.depth);
        for (const auto& view : cache.color) CHECK_FALSE(view);
        CHECK_FALSE(cache.Read(b.rt, b.dsv.Get(), depth.Get(), sample));
    }
    enum class Probe { Partial, WrongPartial, Cull, WrongCull, Native, SurveyVisible, SurveyHidden };
    auto run = [&](Probe mode) {
        const bool control = mode == Probe::Native;
        const bool survey = mode == Probe::SurveyVisible || mode == Probe::SurveyHidden;
        const bool empty = mode == Probe::Cull || mode == Probe::WrongCull || mode == Probe::SurveyHidden;
        CoverageAudit observe;
        if (survey) REQUIRE(observe.Open(*ctx.Get(), CoverageAudit::Mode::NativeVisibility));
        const bool lose = mode == Probe::WrongPartial || mode == Probe::WrongCull;
        ctx->ClearDepthStencilView(b.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, .5f, 13);
        ctx->OMSetRenderTargets(8, targets, b.dsv.Get());
        b.ds = CD3D11_DEPTH_STENCIL_DESC(D3D11_DEFAULT);
        b.ds.DepthFunc = D3D11_COMPARISON_EQUAL;
        b.ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        REQUIRE(SUCCEEDED(device->CreateDepthStencilState(&b.ds, &b.dss)));
        ctx->OMSetDepthStencilState(b.dss.Get(), 13);
        D3D11_BLEND_DESC blend = CD3D11_BLEND_DESC(D3D11_DEFAULT);
        blend.RenderTarget[0].BlendEnable = TRUE;
        blend.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
        REQUIRE(SUCCEEDED(device->CreateBlendState(&blend, &b.blend)));
        b.blendFactor = {.25f, .5f, .75f, 1};
        b.sampleMask = UINT_MAX;
        ctx->OMSetBlendState(b.blend.Get(), b.blendFactor.data(), b.sampleMask);
        const D3D11_VIEWPORT viewport{0, 0, 16, 16, 0, 1};
        ctx->RSSetViewports(1, &viewport);
        D3D11_RASTERIZER_DESC rs = CD3D11_RASTERIZER_DESC(D3D11_DEFAULT);
        rs.CullMode = D3D11_CULL_NONE;
        REQUIRE(SUCCEEDED(device->CreateRasterizerState(&rs, &b.raster)));
        ctx->RSSetState(b.raster.Get());
        auto indices = [&](std::span<const std::uint16_t> data) {
            D3D11_BUFFER_DESC ib{};
            ib.ByteWidth = UINT(data.size_bytes());
            ib.Usage = D3D11_USAGE_IMMUTABLE;
            ib.BindFlags = D3D11_BIND_INDEX_BUFFER;
            D3D11_SUBRESOURCE_DATA initial{data.data(), 0, 0};
            ComPtr<ID3D11Buffer> buffer;
            REQUIRE(SUCCEEDED(device->CreateBuffer(&ib, &initial, &buffer)));
            return buffer;
        };
        constexpr std::uint16_t full[]{0, 1, 2, 3, 4, 5}, hidden[]{3, 4, 5}, visible[]{0, 1, 2};
        const auto omitted = lose ? std::span(visible) : std::span(hidden);
        b.ib = empty ? indices(omitted) : indices(full);
        b.indexFormat = DXGI_FORMAT_R16_UINT;
        ctx->IASetIndexBuffer(b.ib.Get(), b.indexFormat, 0);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        auto kept = indices(lose ? std::span(hidden) : std::span(visible));
        Ready cut{};
        cut.empty = empty;
        cut.full = control;
        if (!empty && !control) {
            cut.index = kept.Get();
            cut.count = 3;
        }
        const CoverageAudit::Stamp stamp{123, 1, 2, 0, empty ? 3u : 6u, 7};
        const std::span<const std::uint16_t> none{};
        CHECK_FALSE(audit.Record(stamp, b, cut, control ? omitted : none));
        if (control) {
            auto invalid = cut;
            invalid.empty = true;
            CHECK_FALSE(audit.Record(stamp, b, invalid, none));
            invalid = cut;
            invalid.count = 3;
            CHECK_FALSE(audit.Record(stamp, b, invalid, none));
        }
        b.ds.StencilEnable = TRUE;
        CHECK_FALSE(audit.Record(stamp, b, cut, control ? none : omitted));
        b.ds.StencilEnable = FALSE;
        auto native = stamp;
        native.series = 42;
        SurveyProjection projection;
        projection.x = {1, 0, -0.f, .125f};
        projection.y = {0, 0, 1, .25f};
        projection.w = {0, 1, 0, 1};
        projection.z = {0, 0, 0, 15};
        projection.eye = {-.125f, -1, -.25f};
        projection.width = projection.height = 16;
        projection.pad = 1;
        projection.maxDepth = .9999979734420776f;
        projection.world = {1, 0, 0, 0, 1, 0, 0, 0, 1, 10, -20, 30, 1};
        projection.vertices = 4;
        CHECK_FALSE(audit.Observe(native, b, projection));
        if (survey) {
            CHECK_FALSE(observe.Record(stamp, b, cut, omitted));
            CHECK_FALSE(observe.Observe(stamp, b, projection));
            CHECK_FALSE(observe.Observe(native, b, {}));
            b.ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
            CHECK_FALSE(observe.Observe(native, b, projection));
            b.ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
            REQUIRE(observe.Observe(native, b, projection));
            // Query completion and serialization can happen after the live
            // observation has already changed.
            projection = {};
        } else {
            REQUIRE(audit.Record(stamp, b, cut, control ? none : omitted));
        }
        ComPtr<ID3D11BlendState> actual;
        std::array<float, 4> factors{};
        UINT mask{};
        ctx->OMGetBlendState(&actual, factors.data(), &mask);
        CHECK(actual.Get() == b.blend.Get());
        CHECK(b.blendFactor == factors);
        CHECK(b.sampleMask == mask);
        ComPtr<ID3D11Buffer> bound;
        DXGI_FORMAT format{};
        UINT offset{};
        ctx->IAGetIndexBuffer(&bound, &format, &offset);
        CHECK(bound.Get() == b.ib.Get());
        CHECK(format == b.indexFormat);
        CHECK(offset == 0);
        ctx->Flush();
        auto& result = survey ? observe : audit;
        for (unsigned i = 0; i < 200 && !result.Poll(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        REQUIRE(result.Poll());
        const auto& stats = result.Stats();
        CHECK(stats.submitted == 1);
        CHECK(stats.completed == 1);
        CHECK(stats.failed == 0);
        CHECK(stats.invalid == unsigned(lose));
        CHECK(stats.samples == (empty && !lose ? 0u : 256u));
        CHECK(stats.omitted == (lose ? 256u : 0u));
        CHECK(stats.kept == (lose || empty || survey ? 0u : 256u));
        CHECK(stats.visible == unsigned(!empty || lose));
        if (survey) {
            const auto file = std::filesystem::path("survey-" + std::to_string(GetCurrentProcessId()) +
                "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".csv");
            REQUIRE(result.Write(file));
            CHECK_FALSE(result.Write(file));
            std::ifstream input(file);
            std::string header, line, more;
            std::getline(input, header);
            std::getline(input, line);
            const bool extra = bool(std::getline(input, more));
            input.close();
            REQUIRE(std::filesystem::remove(file));
            CHECK_FALSE(extra);
            CHECK(header == "run,ordinal,frame,reference,base,radius,original,series,native_samples,complete,projection_v1");
            const std::string prefix = empty ? "7,0,123,1,2,0,1,42,0,1," : "7,0,123,1,2,0,2,42,256,1,";
            // X,Y,W,Z, eye, viewport, pad, reverse range, world transform.
            CHECK(line == prefix +
                "000000043f80000000000000800000003e00000000000000000000003f800000"
                "3e800000000000003f800000000000003f800000000000000000000000000000"
                "41700000be000000bf800000be80000041800000418000003f8000003f7fffde"
                "3f8000000000000000000000000000003f800000000000000000000000000000"
                "3f80000041200000c1a0000041f000003f800000");
        }
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
        for (const auto& texture : color) {
            ctx->CopyResource(read.Get(), texture.Get());
            D3D11_MAPPED_SUBRESOURCE m{};
            REQUIRE(SUCCEEDED(ctx->Map(read.Get(), 0, D3D11_MAP_READ, 0, &m)));
            const auto* pixels = static_cast<const unsigned char*>(m.pData);
            const auto red = pixels[8 * m.RowPitch + 8 * 4];
            ctx->Unmap(read.Get(), 0);
            CHECK(red == (empty && !lose ? 0 : 64));
        }
    };
    SECTION("exact partial cut") { run(Probe::Partial); }
    SECTION("deliberately wrong partial cut") { run(Probe::WrongPartial); }
    SECTION("fully culled") { run(Probe::Cull); }
    SECTION("deliberately wrong full cull") { run(Probe::WrongCull); }
    SECTION("write-masked positive control") { run(Probe::Native); }
    SECTION("native survey only, all pixels visible") { run(Probe::SurveyVisible); }
    SECTION("native survey only, all pixels hidden") { run(Probe::SurveyHidden); }
}

TEST_CASE("Exact meshlet partitions preserve WARP coverage across a reverse-depth prepass", "[active-cell]") {
    namespace ac = snan::active;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                       D3D11_SDK_VERSION, &device, nullptr, &ctx)));

    // X right, Z up, Y forward. Render the same rows that go to Project.
    constexpr unsigned width = 256, height = 128;
    constexpr float range = .9999979734420776f;
    const D3D11_VIEWPORT viewport{0, 0, float(width), float(height), 1.f - range, 1.f};
    ctx->RSSetViewports(1, &viewport);
    const auto view = ac::Project({1, 0, 0, 0}, {0, 0, 1, 0}, {0, 1, 0, 0}, {}, width, height, .25f,
                                  {0, 0, 0, 15}, range);
    REQUIRE(view);
    constexpr char shader[] = "float4 vs(float3 p : POSITION) : SV_Position { return float4(p.x, p.z, 15, p.y); }";
    ComPtr<ID3DBlob> bytecode;
    REQUIRE(SUCCEEDED(D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, "vs", "vs_5_0",
                                 D3DCOMPILE_WARNINGS_ARE_ERRORS, 0, &bytecode, nullptr)));
    auto* code = bytecode->GetBufferPointer();
    const auto size = bytecode->GetBufferSize();
    ComPtr<ID3D11VertexShader> vs;
    REQUIRE(SUCCEEDED(device->CreateVertexShader(code, size, nullptr, &vs)));
    ctx->VSSetShader(vs.Get(), nullptr, 0);
    D3D11_INPUT_ELEMENT_DESC pos{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
    ComPtr<ID3D11InputLayout> layout;
    REQUIRE(SUCCEEDED(device->CreateInputLayout(&pos, 1, code, size, &layout)));
    ctx->IASetInputLayout(layout.Get());
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    auto raster = [&](D3D11_CULL_MODE mode) {
        D3D11_RASTERIZER_DESC desc = CD3D11_RASTERIZER_DESC(D3D11_DEFAULT);
        desc.FrontCounterClockwise = TRUE;
        desc.CullMode = mode;
        ComPtr<ID3D11RasterizerState> state;
        REQUIRE(SUCCEEDED(device->CreateRasterizerState(&desc, &state)));
        return state;
    };
    const auto back = raster(D3D11_CULL_BACK), both = raster(D3D11_CULL_NONE);
    ctx->RSSetState(back.Get());

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
    desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    ComPtr<ID3D11Texture2D> depth, read;
    ComPtr<ID3D11DepthStencilView> dsv;
    REQUIRE(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &depth)));
    D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
    dsvDesc.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    REQUIRE(SUCCEEDED(device->CreateDepthStencilView(depth.Get(), &dsvDesc, &dsv)));
    desc.BindFlags = 0;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    REQUIRE(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &read)));
    auto compare = [&](D3D11_COMPARISON_FUNC func, D3D11_DEPTH_WRITE_MASK mask) {
        D3D11_DEPTH_STENCIL_DESC state = CD3D11_DEPTH_STENCIL_DESC(D3D11_DEFAULT);
        state.DepthFunc = func;
        state.DepthWriteMask = mask;
        ComPtr<ID3D11DepthStencilState> ds;
        REQUIRE(SUCCEEDED(device->CreateDepthStencilState(&state, &ds)));
        ctx->OMSetDepthStencilState(ds.Get(), 0);
    };
    auto immutable = [&](unsigned bind, std::span<const std::byte> bytes) {
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = UINT(bytes.size());
        b.Usage = D3D11_USAGE_IMMUTABLE;
        b.BindFlags = bind;
        D3D11_SUBRESOURCE_DATA init{bytes.data(), 0, 0};
        ComPtr<ID3D11Buffer> result;
        REQUIRE(SUCCEEDED(device->CreateBuffer(&b, &init, &result)));
        return result;
    };
    using Index = std::uint16_t;
    std::vector<ac::Plane> vertices;
    std::vector<Index> indices;
    auto grid = [&](float x, bool reverse) {
        const auto first = unsigned(vertices.size());
        for (unsigned y = 0; y <= 16; ++y)
            for (unsigned i = 0; i <= 16; ++i)
                vertices.push_back({x + float(i), 64, float(y) - 8, 1});
        for (unsigned y = 0; y < 16; ++y) {
            for (unsigned i = 0; i < 16; ++i) {
                const unsigned p = first + y * 17 + i;
                unsigned a = p + 1, b = p + 17;
                if (reverse) std::swap(a, b);
                for (unsigned j : {p, a, b, a, p + 18, b}) indices.push_back(Index(j));
            }
        }
    };
    grid(-24, false);
    grid(8, true);
    grid(80, false);
    const ac::Source source{std::as_bytes(std::span(vertices)), std::as_bytes(std::span(indices)), sizeof(ac::Plane)};
    auto bind = [&](std::span<const std::byte> data) {
        auto buffer = immutable(D3D11_BIND_VERTEX_BUFFER, data);
        const unsigned stride = sizeof(ac::Plane), offset = 0;
        ctx->IASetVertexBuffers(0, 1, buffer.GetAddressOf(), &stride, &offset);
    };
    auto draw = [&](std::span<const Index> list) {
        if (list.empty()) return;
        auto ib = immutable(D3D11_BIND_INDEX_BUFFER, std::as_bytes(list));
        ctx->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
        ctx->DrawIndexed(UINT(list.size()), 0, 0);
    };
    const D3D11_QUERY_DESC query{D3D11_QUERY_OCCLUSION, 0};
    ComPtr<ID3D11Query> samples;
    REQUIRE(SUCCEEDED(device->CreateQuery(&query, &samples)));
    auto count = [&](std::span<const Index> list) {
        ctx->Begin(samples.Get());
        draw(list);
        ctx->End(samples.Get());
        ctx->Flush();
        HRESULT status = S_FALSE;
        UINT64 n{};
        for (unsigned i = 0; i < 500 && status == S_FALSE; ++i) {
            status = ctx->GetData(samples.Get(), &n, sizeof(n), D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (status == S_FALSE) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(status == S_OK);
        return n;
    };

    for (bool opening : {false, true}) {
        CAPTURE(opening);
        ctx->RSSetState(back.Get());
        ctx->OMSetRenderTargets(0, nullptr, dsv.Get());
        ctx->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.f, 13);
        compare(D3D11_COMPARISON_GREATER_EQUAL, D3D11_DEPTH_WRITE_MASK_ALL);
        bind(source.vertices);
        draw(indices);
        // At half the distance, this covers either all or exactly half the front grid.
        const float edge = opening ? -8.f : 0.f;
        const ac::Plane panel[]{{-16, 32, -8, 1}, {edge, 32, -8, 1}, {edge, 32, 8, 1}, {-16, 32, 8, 1}};
        constexpr Index quad[]{0, 1, 2, 0, 2, 3};
        bind(std::as_bytes(std::span(panel)));
        draw(quad);
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
        ctx->CopyResource(read.Get(), depth.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        std::vector<std::byte> pixels(width * height * 8);
        REQUIRE(SUCCEEDED(ctx->Map(read.Get(), 0, D3D11_MAP_READ, 0, &mapped)));
        for (unsigned y = 0; y < height; ++y)
            std::memcpy(pixels.data() + y * width * 8, static_cast<const std::byte*>(mapped.pData) + y * mapped.RowPitch,
                        width * 8);
        ctx->Unmap(read.Get(), 0);
        ac::DepthPyramid pyramid;
        REQUIRE(pyramid.Build(pixels, width, height));
        ctx->OMSetRenderTargets(0, nullptr, dsv.Get());
        bind(source.vertices);
        compare(D3D11_COMPARISON_ALWAYS, D3D11_DEPTH_WRITE_MASK_ZERO);
        REQUIRE(count(indices) == 512);
        ctx->RSSetState(both.Get());
        REQUIRE(count(indices) == 1024);
        ctx->RSSetState(back.Get());
        compare(D3D11_COMPARISON_EQUAL, D3D11_DEPTH_WRITE_MASK_ZERO);
        const auto original = count(indices);
        REQUIRE(original == (opening ? 256u : 0u));
        for (bool fine : {false, true}) {
            CAPTURE(fine);
            auto data = source;
            data.fine = fine;
            auto mesh = ac::Build(data, false);
            REQUIRE(mesh);
            ac::Cut plain, tested;
            REQUIRE(ac::Select(*mesh, *view, {true, true}, plain));
            REQUIRE(plain.count < mesh->original);
            CHECK(plain.outside > 0);
            CHECK(plain.backface > 0);
            const bool kept = ac::Select(*mesh, *view, {true, true, 0, &pyramid}, tested);
            REQUIRE(kept == (tested.count != 0));
            REQUIRE(tested.count <= plain.count);
            CHECK(tested.selected + tested.occluded == plain.selected);
            if (!opening) CHECK(tested.occluded > 0);
            for (const auto* cut : {&plain, &tested}) {
                std::vector<Index> selected(cut->count), omitted(mesh->original - cut->count);
                if (!selected.empty()) REQUIRE(ac::Emit(*mesh, *cut, selected));
                if (cut->occluded) {
                    // The live coverage probe deliberately excludes depth-dependent cuts.
                    // Independently invert the exact mask for this private EQUAL test.
                    REQUIRE_FALSE(ac::EmitOmitted(*mesh, *cut, omitted));
                    ac::Cut complement;
                    complement.count = unsigned(omitted.size());
                    for (auto visible : cut->visible) complement.visible.push_back(visible == 0);
                    REQUIRE(ac::Emit(*mesh, complement, omitted));
                } else {
                    REQUIRE(ac::EmitOmitted(*mesh, *cut, omitted));
                }
                CHECK(count(selected) == original);
                CHECK(count(omitted) == 0);
                if (cut == &plain) {
                    compare(D3D11_COMPARISON_ALWAYS, D3D11_DEPTH_WRITE_MASK_ZERO);
                    CHECK(count(selected) == 512);
                    CHECK(count(omitted) == 0);
                    ctx->RSSetState(both.Get());
                    CHECK(count(omitted) > 0);
                    ctx->RSSetState(back.Get());
                    compare(D3D11_COMPARISON_EQUAL, D3D11_DEPTH_WRITE_MASK_ZERO);
                }
            }
        }
    }
}
} // namespace
