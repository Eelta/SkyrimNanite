#include "viewer/D3D11NaniteRenderer.h"
#include <algorithm>
#include <bit>
#include <cmath>

namespace snan::viewer {
using namespace DirectX;

namespace {
struct alignas(16) Transition {
    XMFLOAT4X4 inverse, previous;
    XMFLOAT3 adjustment;
    float fade;
    XMFLOAT3 delta;
    float depthA;
    XMFLOAT2 size;
    float depthB, unused;
    std::uint32_t changed[kCellMaskWords];
};
static_assert(sizeof(Transition) == 176 + 8192);
}

// Runs only on validated full-resolution main passes, after all depth
// decisions and before FX. A single colour + signed distance snapshot is
// sufficient for both directions. Freeze it during the fade so a sequence
// of reprojections cannot blur textures or leave a trail behind a silhouette.
void D3D11NaniteRenderer::TransitionCells(const ExternalRenderParams& p, float depthA, float depthB)
{
    auto& h = m_cellHistory;
    if (h.width != p.rtWidth || h.height != p.rtHeight) {
        h = {};
        h.width = p.rtWidth;
        h.height = p.rtHeight;
        D3D11_TEXTURE2D_DESC t{};
        t.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        t.Width = h.width;
        t.Height = h.height;
        t.ArraySize = t.MipLevels = t.SampleDesc.Count = 1;
        t.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> history;
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = sizeof(Transition);
        b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_BLEND_DESC blend{};
        auto& target = blend.RenderTarget[0];
        target.BlendEnable = TRUE;
        target.SrcBlend = D3D11_BLEND_SRC_ALPHA;
        target.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        target.BlendOp = target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        target.SrcBlendAlpha = D3D11_BLEND_ZERO;
        target.DestBlendAlpha = D3D11_BLEND_ONE;
        target.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN |
                                       D3D11_COLOR_WRITE_ENABLE_BLUE;
        if (FAILED(m_device->CreateTexture2D(&t, nullptr, &history)) ||
            FAILED(m_device->CreateRenderTargetView(history.Get(), nullptr, &h.rtv)) ||
            FAILED(m_device->CreateShaderResourceView(history.Get(), nullptr, &h.srv)) ||
            FAILED(m_device->CreateBuffer(&b, nullptr, &h.constants)) ||
            FAILED(m_device->CreateBlendState(&blend, &h.blend))) {
            // Do not keep retrying every frame under memory pressure.
            h.rtv.Reset();
            h.srv.Reset();
            return;
        }
        const D3D11_QUERY_DESC desc{D3D11_QUERY_OCCLUSION, 0};
        if (FAILED(m_device->CreateQuery(&desc, &h.coverage))) h.coverage.Reset();
    }
    if (!h.srv) return;

    // Single-sample main targets. Count fragments surviving PSBlend's
    // discards on the first frame, even if none passed. Never wait for a
    // result or interfere with rendering when queries are unavailable.
    h.result.reset();
    if (h.pending.frame) {
        const auto hr = m_context->GetData(h.coverage.Get(), &h.pending.pixels, sizeof(h.pending.pixels),
                                           D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hr == S_OK) h.result = h.pending;
        if (hr != S_FALSE) h.pending = {};
        if (FAILED(hr)) h.coverage.Reset();
    }

    const double now = p.mainFrameSeconds;
    Transition cb{};
    cb.size = {float(h.width), float(h.height)};
    cb.depthA = depthA;
    cb.depthB = depthB;
    const float dt = float(now - h.captured);
    const auto eye = XMLoadFloat3(&p.cameraWorldPos);
    const float travel = XMVectorGetX(XMVector3Length(eye - XMLoadFloat3(&h.eye)));
    const auto& a = p.viewProj;
    const auto& b = h.viewProj;
    const float forward = a._14 * b._14 + a._24 * b._24 + a._34 * b._34;
    constexpr float duration = 0.32f;
    unsigned changes = 0;
    if (h.frame && h.frame + 1 == p.mainFrameNumber && dt >= 0 && dt < duration &&
        travel < 1024.f && forward > 0.94f) {
        for (unsigned i = 0; i < kCellMaskWords; ++i) {
            cb.changed[i] = h.visible[i] ^ p.cellVisibleBitmask[i];
            changes += std::popcount(cb.changed[i]);
        }
        // A late tree can change owners well after the grid bit settled.
        // Compare against the same frozen snapshot as the colour history.
        // The pixel shader still requires an actual owner and depth match.
        if (h.objectHandoff != m_objectHandoff) {
            auto mark = [&](const ObjectPlacement& obj) {
                auto& word = cb.changed[obj.cell >> 5];
                const auto bit = 1u << (obj.cell & 31);
                if (!(word & bit)) ++changes;
                word |= bit;
            };
            for (const auto& obj : h.objectHandoff) mark(obj);
            for (const auto& obj : m_objectHandoff) mark(obj);
        }
    }
    h.frame = p.mainFrameNumber;
    // An ordinary diagonal move of the 5x5 grid changes at most 18 cells.
    const bool fade = changes && changes <= 18;
    if (fade) {
        const float u = dt / duration;
        cb.fade = 1.f - u * u * (3.f - 2.f * u);
        cb.previous = h.viewProj;
        cb.adjustment = p.posAdjust;
        XMStoreFloat3(&cb.delta, XMLoadFloat3(&p.posAdjust) - XMLoadFloat3(&h.adjustment));
        XMStoreFloat4x4(&cb.inverse, XMMatrixInverse(nullptr, XMLoadFloat4x4(&p.viewProj)));
        ID3D11RenderTargetView* targets[] = {p.mainRTV, p.mainCopyRTV, m_distantColorRtv.Get()};
        m_context->OMSetRenderTargets(3, targets, nullptr);
        m_context->OMSetBlendState(h.blend.Get(), nullptr, ~0u);
    } else {
        h.captured = now;
        h.eye = p.cameraWorldPos;
        h.adjustment = p.posAdjust;
        h.viewProj = p.viewProj;
        std::copy_n(p.cellVisibleBitmask.begin(), kCellMaskWords, h.visible.begin());
        h.objectHandoff = m_objectHandoff;
        m_context->OMSetRenderTargets(1, h.rtv.GetAddressOf(), nullptr);
    }
    m_context->UpdateSubresource(h.constants.Get(), 0, nullptr, &cb, 0, 0);
    m_context->PSSetConstantBuffers(0, 1, h.constants.GetAddressOf());
    ID3D11ShaderResourceView* sources[] = {p.skyrimDepthSRV, m_ownedSrv.Get(), fade ? h.srv.Get() : p.mainColorSRV,
                                          m_distantNormalSrv.Get()};
    m_context->PSSetShaderResources(0, 4, sources);
    m_context->PSSetShader(fade ? m_psCellBlend.Get() : m_psCellHistory.Get(), nullptr, 0);
    const bool measure = fade && !h.fading && h.coverage && !h.pending.frame;
    if (measure) m_context->Begin(h.coverage.Get());
    m_context->Draw(3, 0);
    if (measure) {
        m_context->End(h.coverage.Get());
        h.pending = {p.mainFrameNumber, 0, changes};
    }
    h.fading = fade;
    ID3D11ShaderResourceView* none[4]{};
    m_context->PSSetShaderResources(0, 4, none);
    m_context->OMSetRenderTargets(0, nullptr, nullptr);
    m_context->OMSetBlendState(m_bsOpaque.Get(), nullptr, ~0u);
}
} // namespace snan::viewer
