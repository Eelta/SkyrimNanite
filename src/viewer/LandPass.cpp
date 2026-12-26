#include "viewer/LandPass.h"
#include "viewer/D3D11NaniteRenderer.h"
#include "pipeline/DistantTextureAtlas.h"
#include "world/LandSurface.h"
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <algorithm>
#include <bitset>
#include <cmath>
#include <cstring>
#include <stdexcept>

namespace snan::viewer {
namespace {
using Microsoft::WRL::ComPtr;
constexpr int Radius = 6; // NearLandWeight reaches zero at 5.5 cells.
// The viewer has no native distant terrain beyond the near detail ring.
constexpr int ViewerRadius = 16;
constexpr UINT MaxSide = 2 * ViewerRadius + 1;
constexpr UINT MaxQuads = MaxSide * MaxSide * 4;
constexpr UINT VerticesPerQuad = 17 * 17;
constexpr UINT IndicesPerQuad = 16 * 16 * 6;
constexpr float EndDistance = 22528.f; // NearLandWeight in NaniteCommon.hlsli
constexpr float HalfQuad = 1024.f;
constexpr float Padding = 32.f; // Retain grazing boxes despite projection/interpolation rounding.

struct QuadBounds {
    float centerX, centerY, minZ, maxZ;

    bool visible(const DirectX::XMFLOAT3& camera, const DirectX::XMFLOAT4* frustum, float distance) const noexcept {
        const float dx = std::max(0.f, std::abs(centerX - camera.x) - HalfQuad);
        const float dy = std::max(0.f, std::abs(centerY - camera.y) - HalfQuad);
        if (dx * dx + dy * dy > (distance + Padding) * (distance + Padding)) return false;
        if (!frustum) return true;
        for (int i = 0; i < 6; ++i) {
            const auto& p = frustum[i];
            // Only reject if the corner farthest inside this plane is still outside.
            const float x = centerX + (p.x < 0 ? -HalfQuad : HalfQuad);
            const float y = centerY + (p.y < 0 ? -HalfQuad : HalfQuad);
            const float z = p.z < 0 ? minZ : maxZ;
            if (p.x * x + p.y * y + p.z * z + p.w < -Padding) return false;
        }
        return true;
    }
};

struct Vertex {
    float x, y, z;
    std::array<int8_t, 4> normal;
    std::array<uint8_t, 4> color;
    std::array<uint8_t, 8> weights;
    std::array<uint8_t, 8> slices;
};
static_assert(sizeof(Vertex) == 36);

void check(HRESULT hr, const char* message) {
    if (FAILED(hr)) throw std::runtime_error(message);
}
ComPtr<ID3DBlob> compile(const std::filesystem::path& file, const char* entry, const char* profile, bool standalone = false) {
    ComPtr<ID3DBlob> code, errors;
    const D3D_SHADER_MACRO macros[] = {{"STANDALONE_LAND", "1"}, {nullptr, nullptr}};
    const HRESULT hr = D3DCompileFromFile(file.c_str(), standalone ? macros : nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE,
        entry, profile, D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (FAILED(hr))
        throw std::runtime_error(errors ? static_cast<const char*>(errors->GetBufferPointer()) : "Cannot open LandPass.hlsl");
    return code;
}

// The IA uses one index grid per palette. Keep vertices split at palette
// boundaries even though their world coordinates and heights coincide.
constexpr auto QuadIndices = [] {
    std::array<uint32_t, IndicesPerQuad> indices{};
    auto* dst = indices.data();
    for (UINT y = 0; y < 16; ++y) for (UINT x = 0; x < 16; ++x) {
        const auto i = y * 17 + x;
        const std::array<UINT, 6> face = ((x ^ y) & 1u)
            ? std::array{i, i+1, i+17, i+17, i+1, i+18}
            : std::array{i, i+1, i+18, i, i+18, i+17};
        for (const auto index : face) *dst++ = index;
    }
    return indices;
}();

void writeIndices(uint32_t* dst, UINT quad) noexcept {
    const auto base = quad * VerticesPerQuad;
    for (UINT i = 0; i < IndicesPerQuad; ++i) dst[i] = base + QuadIndices[i];
}

QuadBounds append(Vertex*& dst, const world::LandTile& tile, int cx, int cy, UINT quad) {
    const auto& q = tile.quads[quad];
    const UINT ox = (quad & 1u) * 16, oy = (quad >> 1) * 16;
    QuadBounds bounds{float(cx * 4096) + float(ox * 128) + HalfQuad,
                      float(cy * 4096) + float(oy * 128) + HalfQuad, 65536.f, -65536.f};
    std::array<uint8_t, 8> ids;
    for (size_t i = 0; i < ids.size(); ++i) ids[i] = uint8_t(q.layers[i]);
    for (UINT y = 0; y < 17; ++y) for (UINT x = 0; x < 17; ++x) {
        const auto& v = tile.samples[(y + oy) * 33 + x + ox];
        const Vertex vertex{
            float(cx * 4096) + float((x + ox) * 128), float(cy * 4096) + float((y + oy) * 128),
            float(int(v.height) - 32768) * 2.f,
            {v.normal[0], v.normal[1], v.normal[2], 0},
            {v.color[0], v.color[1], v.color[2], 255},
            q.weights[y * 17 + x], ids
        };
        bounds.minZ = std::min(bounds.minZ, vertex.z);
        bounds.maxZ = std::max(bounds.maxZ, vertex.z);
        std::memcpy(dst++, &vertex, sizeof(vertex));
    }
    return bounds;
}
} // namespace

struct LandPass::State {
    world::LandPages land;
    int radius = Radius;
    float distance = EndDistance;
    ComPtr<ID3D11Buffer> vb, ib, visibleIb;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11InputLayout> layout;
    ComPtr<ID3D11ShaderResourceView> atlas;
    ComPtr<ID3D11RasterizerState> raster;
    ComPtr<ID3D11SamplerState> sampler;
    // Track only the cells that can actually contribute to this view.
    struct Window {
        int x{}, y{};
        std::array<bool, MaxSide * MaxSide> include{};
        bool operator==(const Window&) const = default;
    } previous;
    UINT quadCount{};
    std::array<QuadBounds, MaxQuads> bounds{};
    std::bitset<MaxQuads> indexed;
    bool refresh(ID3D11DeviceContext* context, const DirectX::XMFLOAT3& camera,
                 std::span<const uint32_t> cells) noexcept {
        if (!(std::abs(camera.x) < 140 * 4096.f && std::abs(camera.y) < 140 * 4096.f) ||
            (!cells.empty() && cells.size() < kCellMaskWords)) return false;
        const UINT side = UINT(2 * radius + 1);
        Window window{int(std::floor(camera.x / 4096.f)) - radius, int(std::floor(camera.y / 4096.f)) - radius};
        for (UINT i = 0; i < side * side; ++i) {
            const auto bit = CellGridIndex(window.x + int(i % side), window.y + int(i / side));
            window.include[i] = bit != kInvalidCell && (cells.empty() || (cells[bit >> 5] & (1u << (bit & 31u))));
        }
        if (previous == window) return quadCount != 0;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(vb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
        auto* dst = static_cast<Vertex*>(mapped.pData);
        world::LandTile tile;
        quadCount = 0;
        for (UINT i = 0; i < side * side; ++i) {
            const int x = window.x + int(i % side), y = window.y + int(i / side);
            if (!window.include[i] || !land.Decode({x, y}, tile)) continue;
            for (UINT q = 0; q < 4; ++q) {
                if (!tile.quads[q].layers[0]) continue;
                bounds[quadCount++] = append(dst, tile, x, y, q);
            }
        }
        context->Unmap(vb.Get(), 0);
        previous = window;
        return quadCount != 0;
    }

    struct DrawList { ID3D11Buffer* buffer; UINT count; };
    DrawList select(ID3D11DeviceContext* context, const DirectX::XMFLOAT3& camera,
                    const DirectX::XMFLOAT4* frustum) noexcept {
        const DrawList all{ib.Get(), quadCount * IndicesPerQuad};
        if (!visibleIb) return all;
        std::bitset<MaxQuads> visible;
        UINT count = 0;
        for (UINT q = 0; q < quadCount; ++q) {
            if (!bounds[q].visible(camera, frustum, distance)) continue;
            visible[q] = true;
            ++count;
        }
        if (!count) return {};
        if (count == quadCount) return all;
        // The index pattern depends only on VB slot numbers. Reuse the same
        // subset across frames and even across changes in window contents.
        if (visible != indexed) {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(context->Map(visibleIb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return all;
            auto* dst = static_cast<uint32_t*>(mapped.pData);
            for (UINT q = 0; q < quadCount; ++q) {
                if (!visible[q]) continue;
                writeIndices(dst, q);
                dst += IndicesPerQuad;
            }
            context->Unmap(visibleIb.Get(), 0);
            indexed = visible;
        }
        return {visibleIb.Get(), count * IndicesPerQuad};
    }
};

LandPass::LandPass() : state_(std::make_unique<State>()) {}
LandPass::~LandPass() = default;

std::unique_ptr<LandPass> LandPass::Load(ID3D11Device* device, const std::filesystem::path& shaderDir,
                                         const std::filesystem::path& worldDir, uint32_t worldId,
                                         uint64_t loadOrderHash, bool standalone) {
    if (!device) throw std::invalid_argument("No device for LAND detail");
    auto pass = std::unique_ptr<LandPass>(new LandPass());
    auto& s = *pass->state_;
    if (standalone) {
        s.radius = ViewerRadius;
        s.distance = ViewerRadius * 4096.f;
    }
    const UINT side = UINT(2 * s.radius + 1);
    const UINT capacity = side * side * 4;
    auto atlas = pipeline::SnanTextureAtlas::Load(worldDir / "land.satl");
    if (atlas.kind != pipeline::AtlasKind::Diffuse || atlas.sliceSize > 256)
        throw std::runtime_error("Invalid LAND texture format");
    s.land = world::LoadLandSurface(worldDir / "world.land", {atlas.paths, atlas.pixels}, worldId, loadOrderHash);
    s.atlas = atlas.UploadToD3D11TextureArrays(device)[0];
    const auto shader = shaderDir / "LandPass.hlsl";
    const auto vs = compile(shader, "VSLand", "vs_5_0");
    const auto ps = compile(shader, "PSLand", "ps_5_0", standalone);
    check(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &s.vs), "LAND vertex shader");
    check(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &s.ps), "LAND pixel shader");
    const D3D11_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"NORMAL",   0, DXGI_FORMAT_R8G8B8A8_SNORM, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR",    0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 20, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 1, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 2, DXGI_FORMAT_R8G8B8A8_UINT, 0, 28, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 3, DXGI_FORMAT_R8G8B8A8_UINT, 0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0}
    };
    check(device->CreateInputLayout(layout, UINT(std::size(layout)), vs->GetBufferPointer(), vs->GetBufferSize(),
                                    &s.layout), "LAND input layout");
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = capacity * VerticesPerQuad * sizeof(Vertex);
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    check(device->CreateBuffer(&desc, nullptr, &s.vb), "LAND vertex buffer");
    std::vector<uint32_t> indices(capacity * IndicesPerQuad);
    for (UINT q = 0; q < capacity; ++q) writeIndices(indices.data() + q * IndicesPerQuad, q);
    D3D11_SUBRESOURCE_DATA init{indices.data(), 0, 0};
    desc.ByteWidth = UINT(indices.size() * sizeof(uint32_t));
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
    desc.CPUAccessFlags = 0;
    check(device->CreateBuffer(&desc, &init, &s.ib), "LAND index buffer");
    // Keep the immutable full grid as a fallback on allocation or map failure.
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&desc, nullptr, &s.visibleIb))) s.visibleIb.Reset();
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    check(device->CreateRasterizerState(&rd, &s.raster), "LAND raster state");
    D3D11_SAMPLER_DESC sampler{};
    sampler.Filter = D3D11_FILTER_ANISOTROPIC;
    sampler.MaxAnisotropy = 4;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampler.MaxLOD = D3D11_FLOAT32_MAX;
    check(device->CreateSamplerState(&sampler, &s.sampler), "LAND sampler");
    return pass;
}

void LandPass::Draw(ID3D11DeviceContext* context, ID3D11RenderTargetView* const* rtvs, uint32_t rtvCount,
                    ID3D11DepthStencilView* dsv, ID3D11DepthStencilState* depthState,
                    const D3D11_VIEWPORT& viewport, ID3D11Buffer* frameCb, const DirectX::XMFLOAT3& camera,
                    const TerrainLighting::Binding& terrain, std::span<const uint32_t> cells,
                    const DirectX::XMFLOAT4* frustum) noexcept {
    auto& s = *state_;
    if (!context || !rtvs || (rtvCount != 1 && rtvCount != 2) || !rtvs[0] || (rtvCount == 2 && !rtvs[1]) || !dsv || !depthState || !frameCb ||
        !s.refresh(context, camera, cells)) return;
    const auto draw = s.select(context, camera, frustum);
    if (!draw.count) return;
    const UINT stride = sizeof(Vertex), offset = 0;
    context->OMSetRenderTargets(rtvCount, rtvs, dsv);
    context->OMSetDepthStencilState(depthState, 0);
    context->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
    context->RSSetState(s.raster.Get());
    context->RSSetViewports(1, &viewport);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->IASetInputLayout(s.layout.Get());
    context->IASetIndexBuffer(draw.buffer, DXGI_FORMAT_R32_UINT, 0);
    context->IASetVertexBuffers(0, 1, s.vb.GetAddressOf(), &stride, &offset);
    context->VSSetShader(s.vs.Get(), nullptr, 0);
    context->PSSetShader(s.ps.Get(), nullptr, 0);
    context->VSSetConstantBuffers(0, 1, &frameCb);
    context->PSSetConstantBuffers(0, 1, &frameCb);
    context->PSSetShaderResources(10, 1, s.atlas.GetAddressOf());
    ID3D11ShaderResourceView* shadows[]{terrain.current, terrain.previous};
    context->PSSetShaderResources(14, 2, shadows);
    context->PSSetSamplers(0, 1, s.sampler.GetAddressOf());
    context->DrawIndexed(draw.count, 0, 0);
    ID3D11Buffer* empty = nullptr;
    context->IASetVertexBuffers(0, 1, &empty, &offset, &offset);
    context->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);
    context->IASetInputLayout(nullptr);
    ID3D11ShaderResourceView* none[2]{};
    context->PSSetShaderResources(10, 1, none);
    context->PSSetShaderResources(14, 2, none);
    context->OMSetRenderTargets(0, nullptr, nullptr);
}
} // namespace snan::viewer
