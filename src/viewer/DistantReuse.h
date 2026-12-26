#pragma once
// Draws the distant grass of one of nine vertical sections per frame and moves the grass of the other
// eight to the current camera by depth. Every section is stored as it was drawn, never from an already
// moved picture. Grass near the camera, uncovered edges and any frame after a visible change are drawn
// fresh. Everything else in the view is drawn in full before this and hides the moved grass as usual.
#include "viewer/D3D11NaniteRenderer.h"
#include <d3dcompiler.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <utility>
#include <vector>

namespace snan::viewer {
class DistantReuse {
    using Matrix = DirectX::XMFLOAT4X4;
    using Point = DirectX::XMFLOAT3;
    template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;

    struct Pose { Matrix view; Point origin; };
    struct Band {
        UINT left, right, begin, end, offset;
        Pose source{};
        Matrix toSource{};
        UINT safeLeft{}, safeRight{}, outLeft{}, outRight{};
        float cost{};
    };
    struct Constants {
        Matrix toSource;
        float width, height;
        int offset, begin, end;
        float freshDepth, sceneScale, sceneOffset;
    };
    static_assert(sizeof(Constants) == 96);
    Ptr<ID3D11RenderTargetView> storage[3];
    Ptr<ID3D11ShaderResourceView> atlas[3];
    Ptr<ID3D11PixelShader> store, restore, exact;
    Ptr<ID3D11Buffer> buffer;
    Ptr<ID3D11DepthStencilState> writeDepth;
    std::vector<Band> bands;
    static constexpr UINT count = 9, pad = 24, angularPercent = 70;
    static constexpr float freshRange = 6144.f;
    UINT width, height, frame{}, current{}, top{}, bottom{};
    float projection, freshDepth{1.f};
    bool seed{}, lockedView{}, changed{true};
    std::array<std::pair<std::uint64_t, UINT>, 32> drawn{}; // Which section a renderer frame drew, for the timings.
    Pose camera{};

    static void Check(HRESULT hr) {
        if (FAILED(hr)) throw std::runtime_error("Reuse resource or state failure");
    }

    static constexpr char shader[] = R"hlsl(
cbuffer Params : register(b0) {
    row_major float4x4 ToSource;
    float2 Size;
    int Offset;
    int Begin;
    int End;
    float FreshDepth;
    float2 SceneToPrivate; // Zero without a usable game depth.
};
Texture2D<float4> Color : register(t0);
Texture2D<float4> Normal : register(t1);
Texture2D<float> Depth : register(t2);
Texture2D<float> SceneDepth : register(t3);

struct Record { float4 c:SV_Target0; float4 n:SV_Target1; float z:SV_Target2; };
Record Store(float4 position : SV_Position) {
    int3 at = int3(int2(position.xy) - int2(Offset, 0), 0);
    Record o;
    o.c = Color.Load(at);
    o.n = Normal.Load(at);
    o.z = o.c.a == 0 ? Depth.Load(at) : 0; // ShadeGrass writes alpha 0, every other surface 1.
    return o;
}
struct Surface { float4 c:SV_Target0; float4 n:SV_Target1; float z:SV_Depth; };
// A camera with identical origin, projection and jitter needs no depth
// search or filtering. Never select this path just because velocity is low.
Surface Exact(float4 position : SV_Position) {
    int3 at = int3(int2(position.xy) + int2(Offset, 0), 0);
    Surface o;
    o.z = Depth.Load(at);
    if (o.z <= 0 || o.z > FreshDepth) discard;
    o.c = Color.Load(at);
    o.n = Normal.Load(at);
    return o;
}
float2 ToPixels(float4 q) {
    return (q.xy / q.w * float2(.5, -.5) + .5) * Size;
}
float Ground(int2 pixel) {
    pixel = clamp(pixel, 0, int2(Size) - 1);
    return SceneToPrivate.x != 0 ? max(0, SceneDepth.Load(int3(pixel, 0)) * SceneToPrivate.x + SceneToPrivate.y) : 0;
}
Surface Restore(float4 position : SV_Position) {
    const float2 ndc = position.xy / Size * float2(2, -2) + float2(-1, 1);
    const float4 a = mul(float4(ndc, 0, 1), ToSource);
    const float4 b = ToSource[2];
    // Grass is sparse, so what is stored around it says nothing about the distance. The ground behind
    // this pixel does. Then follow the depth of what was found, and keep the nearest match.
    const float ground = Ground(int2(position.xy));
    if (ground > FreshDepth) discard;
    float z = ground;
    float best = 0;
    int3 from = 0;
    [unroll] for (uint i = 0; i < 3; ++i) {
        const float4 q = a + b * z;
        const float2 px = ToPixels(q);
        if (q.w <= 0 || px.x < Begin || px.x >= End || px.y < 0 || px.y >= Size.y) break;
        const int3 at = int3(int2(px) + int2(Offset, 0), 0);
        const float old = Depth.Load(at);
        if (old <= 0) break;
        z = (old * a.w - a.z) / (b.z - old * b.w); // old = (a.z + b.z * z) / (a.w + b.w * z)
        const float2 miss = abs(ToPixels(a + b * z) - px);
        if (max(miss.x, miss.y) < 1 && z > best) {
            best = z;
            from = at;
        }
    }
    if (best <= 0 || best > FreshDepth) discard;
    // Seen at a low angle, the ground gets much closer from one pixel to the next one below it. Grass that
    // showed above the ground half a pixel from here must not sink into it.
    if (best < ground && best >= .5 * (ground + Ground(int2(position.xy) - int2(0, 1)))) best = ground * 1.0005;
    // One actual sample. Blending neighbours again in every frame would blur the grass.
    Surface o;
    o.c = Color.Load(from);
    o.n = Normal.Load(from);
    o.z = best;
    return o;
}
)hlsl";

public:
    std::uint64_t views{}, refreshes{}; // All frames, and those drawn in full.
    UINT rebalances{};

    [[nodiscard]] bool Fits(UINT w, UINT h, float projY) const {
        return w == width && h == height && std::abs(projY - projection) < 1e-3f * projection;
    }
    // What is drawn has changed: loaded cells, swapped objects, the world. Draw the next frame in full.
    void Invalidate() { changed = true; }
    [[nodiscard]] std::array<UINT, count + 1> Edges() const {
        std::array<UINT, count + 1> x{};
        for (UINT i = 0; i < count; ++i) x[i] = bands[i].left;
        x[count] = width;
        return x;
    }
    [[nodiscard]] static constexpr UINT Age() { return count; }

    DistantReuse(ID3D11Device* dev, UINT w, UINT h, float projY) : width(w), height(h), projection(projY) {
        if (!h || w < 4 * count * pad || w + 2 * count * pad > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || !(projY > 0))
            throw std::runtime_error("The view is too small or too wide");
        const auto focal = projY * height * .5f;
        const auto half = std::atan(width * .5f / focal);
        const auto edge = [&](UINT i) {
            const float theta = half * (2.f * i / count - 1.f);
            const float angular = width * .5f + focal * std::tan(theta);
            const float linear = float(width) * i / count;
            // Geometry tracks the angle, while shaded samples track pixels.
            return UINT(std::lround(linear + .01f * angularPercent * (angular - linear)));
        };
        for (UINT i = 0; i < count; ++i) {
            const UINT l = edge(i), r = edge(i+1);
            if (r <= l || r > w || (!i && l) || (i + 1 == count && r != w))
                throw std::runtime_error("Invalid section boundary");
            bands.push_back({l, r, l > pad ? l - pad : 0u, std::min(w, r + pad), (2 * i + 1) * pad});
        }

        const DXGI_FORMAT formats[]{DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R32_FLOAT};
        for (UINT i = 0; i < 3; ++i) {
            D3D11_TEXTURE2D_DESC d{};
            d.Width = w + 2 * count * pad;
            d.Height = h;
            d.ArraySize = d.SampleDesc.Count = d.MipLevels = 1;
            d.Format = formats[i];
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            Ptr<ID3D11Texture2D> t;
            Check(dev->CreateTexture2D(&d, nullptr, &t));
            Check(dev->CreateRenderTargetView(t.Get(), nullptr, &storage[i]));
            Check(dev->CreateShaderResourceView(t.Get(), nullptr, &atlas[i]));
        }
        const auto compile = [&](const char* name, Ptr<ID3D11PixelShader>& out) {
            Ptr<ID3DBlob> code, errors;
            const HRESULT hr = D3DCompile(shader, sizeof(shader) - 1, "DistantReuse", nullptr, nullptr,
                                          name, "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
            if (FAILED(hr) && errors) throw std::runtime_error(static_cast<const char*>(errors->GetBufferPointer()));
            Check(hr);
            Check(dev->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &out));
        };
        compile("Store", store);
        compile("Restore", restore);
        compile("Exact", exact);
        D3D11_BUFFER_DESC d{};
        d.ByteWidth = sizeof(Constants);
        d.Usage = D3D11_USAGE_DYNAMIC;
        d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        Check(dev->CreateBuffer(&d, nullptr, &buffer));
        D3D11_DEPTH_STENCIL_DESC ds{};
        ds.DepthEnable = TRUE;
        ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        ds.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
        Check(dev->CreateDepthStencilState(&ds, &writeDepth));
    }

    // Moves the section edges so that each one costs about the same. The timings arrive a few frames late.
    void Observe(const GpuPassTimings& t) {
        const auto& at = drawn[t.frameIndex % drawn.size()];
        if (!t.valid || at.first != t.frameIndex || at.second >= count || bands[at.second].cost > 0.f) return;
        const auto cost = t.grassMs;
        if (!(cost > 0 && cost < 100.)) return;
        bands[at.second].cost = float(cost);
        float minCost = 100.f;
        for (const auto& b : bands) minCost = std::min(minCost, b.cost);
        if (minCost <= 0.f) return; // Not all of them measured yet.
        float prefix[33]{};
        for (UINT i = 0; i < count; ++i) prefix[i+1] = prefix[i] + bands[i].cost - .65f * minCost;
        // Bound how much a boundary can move per sweep. Each overlap is
        // stored at its own offset, so old sources can shrink in place.
        const UINT step = std::max(1u, width / (4 * count));
        const UINT floorWidth = std::max(2u * step, 2u * pad + 2u);
        if (width < floorWidth * count) return;
        UINT edges[33]{};
        edges[count] = width;
        for (UINT i = 1, j = 0; i < count; ++i) {
            const float target = prefix[count] * float(i) / count;
            while (j+1 < count && prefix[j+1] < target) ++j;
            const float fraction = (target - prefix[j]) / (prefix[j+1] - prefix[j]);
            const float goal = bands[j].left + (bands[j].right - bands[j].left) * fraction;
            const UINT old = bands[i].left;
            const UINT next = UINT(std::lround(.64f * old + .36f * goal));
            const UINT low = std::max(edges[i-1] + floorWidth, old - std::min(step, old));
            const UINT high = std::min(width - (count-i)*floorWidth, old + step);
            if (low > high) return;
            edges[i] = std::clamp(next, low, high);
        }
        for (UINT i = 0; i < count; ++i) {
            bands[i].left = edges[i];
            bands[i].right = edges[i+1];
            bands[i].cost = 0.f;
        }
        ++rebalances;
    }

    void Refit(UINT i) {
        Band& b = bands[i];
        b.begin = b.left - std::min(b.left, pad);
        b.end = std::min(width, b.right + pad);
        if (i) bands[i-1].end = std::min(bands[i-1].end, b.begin + 2 * pad);
        if (i+1 < bands.size()) bands[i+1].begin = std::max(bands[i+1].begin, b.end - std::min(b.end, 2 * pad));
    }

    // Find an inner rectangle that projects into this source band at infinity
    // and at the nominal beginning of distant coverage. This bounds the
    // footprint, not disocclusions within it. The camera can still reveal
    // previously hidden surfaces. Invalidate() handles changed cells.
    bool Fit(Band& b, float nearZ) {
        using namespace DirectX;
        const auto fromSource = XMMatrixInverse(nullptr, XMLoadFloat4x4(&b.toSource));
        float lo = 0, hi = float(width), t = 0, d = float(height);
        for (float z : {0.f, nearZ / freshRange}) {
            for (UINT x : {b.begin, b.end}) for (float y : {-1.f, 1.f}) {
                const auto clip = XMVector4Transform(XMVectorSet(2.f * x / width - 1.f, y, z, 1.f), fromSource);
                const float w = XMVectorGetW(clip);
                if (!(w > .6f)) return false;
                const float u = (1.f + XMVectorGetX(clip) / w) * .5f * width;
                const float v = (1.f - XMVectorGetY(clip) / w) * .5f * height;
                if (x == b.begin) lo = std::max(lo, u);
                else hi = std::min(hi, u);
                if (y > 0) t = std::max(t, v);
                else d = std::min(d, v);
            }
        }
        // A band may have moved past the side of the viewport during a
        // turn. It needs no pixels until the camera can see it again.
        // FitSeams still demands gap-free coverage of the visible interior.
        if (lo >= width || hi <= 0.f) {
            b.safeLeft = b.safeRight = hi <= 0.f ? 0u : width;
            return true;
        }
        if (lo + 1 >= hi || t + 1 >= d) return false;
        b.safeLeft = UINT(std::ceil(lo - .01f));
        b.safeRight = UINT(std::floor(hi + .01f));
        top = std::max(top, UINT(std::ceil(t - .01f)));
        bottom = std::min(bottom, UINT(std::floor(d + .01f)));
        return true;
    }

    bool FitSeams() {
        if (top >= bottom) return false;
        // Walk outward from the fresh band. It may cover one or more
        // adjacent old bands completely during a turn. If an old pair no
        // longer overlaps, redraw from that gap through the exposed edge.
        auto& fresh = bands[current];
        fresh.outLeft = current ? std::min(fresh.left, bands[current-1].safeRight) : 0u;
        fresh.outRight = current+1 < bands.size() ? std::max(fresh.right, bands[current+1].safeLeft) : width;
        UINT cut = fresh.outLeft;
        bool exposed = false;
        for (UINT i = current; i > 0; ) {
            auto& b = bands[--i];
            b.outRight = cut;
            if (!exposed && b.safeRight < cut) { exposed = true; }
            if (!exposed) {
                const UINT l = i ? std::max(b.safeLeft, bands[i-1].safeRight) : b.safeLeft;
                cut = std::min(cut, (l + b.safeLeft) / 2u);
            }
            b.outLeft = cut;
        }
        cut = fresh.outRight;
        exposed = false;
        for (UINT i = current+1; i < bands.size(); ++i) {
            auto& b = bands[i];
            b.outLeft = cut;
            if (!exposed && b.safeLeft > cut) { exposed = true; }
            if (!exposed) {
                const UINT r = i+1 < bands.size() ? std::min(b.safeRight, bands[i+1].safeLeft) : b.safeRight;
                cut = std::max(cut, (r + b.safeRight) / 2u);
            }
            b.outRight = cut;
        }
        for (const auto& b : bands) if (&b != &fresh && b.outLeft != b.outRight &&
            (b.outLeft < b.safeLeft || b.outRight > b.safeRight || b.outRight < b.outLeft)) return false;
        return true;
    }

    void Begin(std::uint64_t index, const Matrix& relative, const Point& origin, NaniteFrameConstants& f) {
        using namespace DirectX;
        camera = {relative, origin};
        seed = std::exchange(changed, false);
        lockedView = !seed;
        ++frame;
        ++views;
        top = 0;
        bottom = height;
        if (!seed) current = frame % count;
        if (!seed && rebalances) Refit(current);
        const auto inv = XMMatrixInverse(nullptr, XMLoadFloat4x4(&relative));
        if (!seed) for (auto& b : bands) {
            b.outLeft = b.left;
            b.outRight = b.right;
            if (&b == &bands[current]) continue;
            const auto& src = b.source;
            const auto delta = XMVectorSubtract(XMLoadFloat3(&origin), XMLoadFloat3(&src.origin));
            const bool same = XMVector3Equal(delta, XMVectorZero()) && !std::memcmp(&relative, &src.view, sizeof(Matrix));
            lockedView &= same;
            const auto transform = same ? XMMatrixIdentity() :
                inv * XMMatrixTranslationFromVector(delta) * XMLoadFloat4x4(&src.view);
            XMStoreFloat4x4(&b.toSource, transform);
            // Refuse large changes of pose. Check the padded horizontal support
            // at both ends of the band. Vertical exposures are measured separately.
            if (XMVectorGetX(XMVector3LengthSq(delta)) > 384.f * 384.f) seed = true;
            if (!seed && !Fit(b, f.zNear)) {
                // In a fast turn an outer section can be so far out of view that it cannot be projected.
                // Use none of it: FitSeams draws from the next section to the edge.
                if (&b == &bands.front() || &b == &bands.back()) b.safeLeft = b.safeRight = &b == &bands.front() ? 0u : width;
                else seed = true;
            }
            if (seed) break;
        }
        if (!seed && !FitSeams()) seed = true;
        drawn[index % drawn.size()] = {index, seed ? count : current};
        if (seed) {
            if (rebalances) for (UINT i = 0; i < bands.size(); ++i) Refit(i);
            for (auto& b : bands) b.cost = 0.f;
            ++refreshes;
            return;
        }
        const auto& b = bands[current];
        const auto vp = XMMatrixTranspose(XMLoadFloat4x4(&f.viewProj));
        const float left = 2.f * std::min(b.begin, b.outLeft) / width - 1.f;
        const float right = 2.f * std::max(b.end, b.outRight) / width - 1.f;
        XMStoreFloat4(&f.frustumPlanes[0], XMPlaneNormalize(XMVectorSubtract(vp.r[0], XMVectorScale(vp.r[3], left))));
        XMStoreFloat4(&f.frustumPlanes[1], XMPlaneNormalize(XMVectorSubtract(XMVectorScale(vp.r[3], right), vp.r[0])));
        const UINT l = bands.front().outLeft, r = bands.back().outRight;
        f.geometryOptions |= 32u;
        // Keep any bounding sphere that can reach the foreground.
        // Reverse-Z compositing leaves those freshly drawn samples intact.
        f.windowGlow.w = freshRange;
        freshDepth = (f.zNear / (f.zNear - f.zFar)) * (1.f - f.zFar / freshRange);
        f.clipPlane = {l ? 2.f * l / width - 1.f : -4.f, r < width ? 2.f * r / width - 1.f : 4.f,
                       bottom < height ? 1.f - 2.f * bottom / height : -4.f, top ? 1.f - 2.f * top / height : 4.f};
    }

    void Resolve(ID3D11DeviceContext* ctx, ID3D11VertexShader* vs, ID3D11RasterizerState* rs,
                 ID3D11ShaderResourceView* color, ID3D11ShaderResourceView* normal, ID3D11ShaderResourceView* depth,
                 ID3D11ShaderResourceView* sceneDepth, float sceneScale, float sceneOffset, ID3D11RenderTargetView* colorOut, ID3D11RenderTargetView* normalOut, ID3D11DepthStencilView* depthOut) {
        const auto draw = [&](const Band& b, UINT x, UINT w, UINT y, UINT h) {
            Constants c{b.toSource, float(width), float(height), int(b.offset), int(b.begin), int(b.end),
                        freshDepth, sceneDepth ? sceneScale : 0.f, sceneOffset};
            D3D11_MAPPED_SUBRESOURCE map{};
            Check(ctx->Map(buffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &map));
            std::memcpy(map.pData, &c, sizeof(c));
            ctx->Unmap(buffer.Get(), 0);
            D3D11_VIEWPORT vp{float(x), float(y), float(w), float(h), 0.f, 1.f};
            ctx->RSSetViewports(1, &vp);
            ctx->Draw(3, 0);
        };
        ID3D11RenderTargetView* dst[]{storage[0].Get(), storage[1].Get(), storage[2].Get()};
        ID3D11ShaderResourceView* privateIn[]{color, normal, depth};
        ID3D11ShaderResourceView* none[4]{};
        ctx->OMSetRenderTargets(3, dst, nullptr);
        ctx->OMSetDepthStencilState(nullptr, 0);
        ctx->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
        ctx->RSSetState(rs);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(store.Get(), nullptr, 0);
        ctx->PSSetConstantBuffers(0, 1, buffer.GetAddressOf());
        ctx->PSSetShaderResources(0, 3, privateIn);
        for (UINT i = 0; i < bands.size(); ++i) if (seed || i == current) {
            auto& b = bands[i];
            draw(b, b.begin + b.offset, b.end - b.begin, 0, height);
            b.source = camera;
        }
        ctx->PSSetShaderResources(0, 3, none);
        if (!seed) {
            ID3D11RenderTargetView* privateOut[]{colorOut, normalOut};
            ID3D11ShaderResourceView* src[]{atlas[0].Get(), atlas[1].Get(), atlas[2].Get(), sceneDepth};
            ctx->OMSetRenderTargets(2, privateOut, depthOut);
            ctx->OMSetDepthStencilState(writeDepth.Get(), 0);
            ctx->PSSetShader(lockedView ? exact.Get() : restore.Get(), nullptr, 0);
            ctx->PSSetShaderResources(0, 4, src);
            for (UINT i = 0; i < bands.size(); ++i) if (i != current) {
                const auto& b = bands[i];
                if (b.outLeft == b.outRight) continue;
                draw(b, b.outLeft, b.outRight - b.outLeft, top, bottom - top);
            }
            ctx->PSSetShaderResources(0, 4, none);
        }
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
    }
};
} // namespace snan::viewer
