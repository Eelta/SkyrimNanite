#include "viewer/D3D11NaniteRenderer.h"
#include <cmath>
#include <cstring>

namespace snan::viewer
{
    using namespace DirectX;

    // Grow the distant side by one cell for the sun only, including diagonal
    // neighbours. Read only the original grid so one update cannot flood-fill
    // the interior. Never pull in bits across a row or from enable conditions.
    static void ExpandSunCells(std::array<std::uint32_t, kCellMaskWords>& dst,
                               const std::uint32_t* cells) noexcept
    {
        constexpr unsigned stride = kCellGridSide / 32u;
        static_assert(kCellGridSide % 32u == 0);
        auto vertical = [&](unsigned w) {
            auto bits = cells[w];
            if (w >= stride) bits |= cells[w - stride];
            if (w + stride < kCellMaskWords) bits |= cells[w + stride];
            return bits;
        };
        for (unsigned w = 0; w < kCellMaskWords; ++w) {
            if (cells[w] == UINT32_MAX) {
                dst[w] = UINT32_MAX;
                continue;
            }
            const auto bits = vertical(w);
            dst[w] = bits | (bits << 1u) | (bits >> 1u);
            if (w % stride) dst[w] |= vertical(w - 1) >> 31u;
            if (w % stride + 1u < stride) dst[w] |= vertical(w + 1) << 31u;
        }
    }

    bool DistantSun::Project(Projection& out, const XMFLOAT3& camera, const XMFLOAT3& sun,
                             const Projection* cached) noexcept
    {
        if (!std::isfinite(camera.x) || !std::isfinite(camera.y) || !std::isfinite(camera.z)) return false;
        const float n = std::sqrt(sun.x * sun.x + sun.y * sun.y + sun.z * sun.z);
        if (!std::isfinite(n) || n < 1e-6f || sun.z <= 0.04f * n) return false;
        const XMFLOAT3 s{sun.x / n, sun.y / n, sun.z / n};
        const auto dot = [](XMFLOAT4 a, XMFLOAT3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; };
        // Measure drift against the last rendered basis, including across
        // caster changes and camera snaps. Only a sun turn rotates the grid.
        const bool hold = cached && -dot(cached->z, s) * (halfDepth * 2.0f) > 0.9999985f;
        if (hold) {
            out = *cached;
        } else {
            // Rotate +Z to the sun without a singular up vector at midday.
            const float k = 1.0f / (1.0f + s.z);
            out.scale = {1.0f / halfWidth, 1.0f / halfWidth, 0.5f / halfDepth, float(resolution)};
            out.x = {(1.0f - s.x * s.x * k) * out.scale.x, -s.x * s.y * k * out.scale.x, -s.x * out.scale.x, 0};
            out.y = {-s.x * s.y * k * out.scale.y, (1.0f - s.y * s.y * k) * out.scale.y, -s.y * out.scale.y, 0};
            out.z = {-s.x * out.scale.z, -s.y * out.scale.z, -s.z * out.scale.z, 0};
        }
        // Snap each axis independently in clip space. A walk along one axis
        // leaves the other offsets alone while they remain inside the guard.
        const auto snap = [&](XMFLOAT4& plane, float offset, float step, float guard) {
            const float center = dot(plane, camera);
            if (!hold || std::abs(center + plane.w - offset) > guard)
                plane.w = offset - std::round(center / step) * step;
        };
        constexpr float stride = 64.0f * texel / halfWidth;
        constexpr float depthStride = 4096.0f / (2.0f * halfDepth);
        snap(out.x, 0, stride, stride);
        snap(out.y, 0, stride, stride);
        snap(out.z, 0.5f, depthStride, 2.0f * depthStride);
        return std::isfinite(out.x.w) && std::isfinite(out.y.w) && std::isfinite(out.z.w);
    }

    bool DistantSun::Allocate(ID3D11Device* device) noexcept
    {
        if (failed) return false;
        if (dsv) return true;
        // D16 in this range has a world depth step of 2 units, significantly
        // below the 24-unit texel. Only 8 MiB when enabled.
        D3D11_TEXTURE2D_DESC t{};
        t.Width = t.Height = resolution;
        t.MipLevels = t.ArraySize = t.SampleDesc.Count = 1;
        t.Format = DXGI_FORMAT_R16_TYPELESS;
        t.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        D3D11_DEPTH_STENCIL_VIEW_DESC d{};
        d.Format = DXGI_FORMAT_D16_UNORM;
        d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        D3D11_SHADER_RESOURCE_VIEW_DESC s{};
        s.Format = DXGI_FORMAT_R16_UNORM;
        s.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        s.Texture2D.MipLevels = 1;
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = sizeof(Constants);
        b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_BUFFER_DESC readback{};
        readback.ByteWidth = 8;
        readback.Usage = D3D11_USAGE_STAGING;
        readback.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        D3D11_RASTERIZER_DESC r{};
        r.FillMode = D3D11_FILL_SOLID;
        r.CullMode = D3D11_CULL_NONE;
        r.DepthClipEnable = true;
        r.SlopeScaledDepthBias = 1.5f;
        r.DepthBiasClamp = 4 * texel / (halfDepth * 2.0f);
        ComPtr<ID3D11Texture2D> depth;
        if (FAILED(device->CreateTexture2D(&t, nullptr, &depth)) ||
            FAILED(device->CreateDepthStencilView(depth.Get(), &d, &dsv)) ||
            FAILED(device->CreateShaderResourceView(depth.Get(), &s, &srv)) ||
            FAILED(device->CreateBuffer(&b, nullptr, &cb)) ||
            FAILED(device->CreateBuffer(&readback, nullptr, &counters)) ||
            FAILED(device->CreateRasterizerState(&r, &raster))) {
            *this = {};
            failed = true;
            return false;
        }
        return true;
    }

    bool D3D11NaniteRenderer::PrepareDistantSun(const ExternalRenderParams* view)
    {
        auto& map = m_distantSun;
        m_frame.hasDistantSun = 0;
        if (!view) return false; // no external main pass (prewarm, viewer or reflection)
        if (!view->distantSunShadows) {
            if (map.dsv || map.failed) map = {};
            m_sunCasterCells = {};
            return false;
        }
        if (!m_sceneCommitted || !m_instanceCount || view->debugMode != DebugMode::Lit ||
            !(view->sunColor.x > 0 || view->sunColor.y > 0 || view->sunColor.z > 0))
            return false;
        DistantSun::Projection next{};
        if (!DistantSun::Project(next, view->cameraWorldPos, view->sunDir, map.hasProjection ? &map.projection : nullptr) ||
            !map.Allocate(m_device.Get())) return false;
        m_frame.hasDistantSun = 1;
        m_frame.distantSun = next;
        const bool wholeMask = m_cellWords == kCellMaskWords;
        const auto casters = view->parentLod ? DistantSun::Casters::Parent
                           : view->groundShadows && wholeMask ? DistantSun::Casters::All
                           : view->shadowOverlap && wholeMask ? DistantSun::Casters::Overlap
                                                              : DistantSun::Casters::Distant;
        if (map.valid && map.casters == casters && std::memcmp(&map.projection, &next, sizeof(next)) == 0) return false;
        map.casters = casters;
        map.projection = next;
        map.hasProjection = true;
        return true;
    }

    void D3D11NaniteRenderer::DrawDistantSun()
    {
        auto* ctx = m_context.Get();
        auto& map = m_distantSun;
        const DistantSun::Constants constants{map.projection, map.casters == DistantSun::Casters::All ? 1u : 0u,
                                              DistantSun::solidError, DistantSun::leafError};
        ctx->UpdateSubresource(map.cb.Get(), 0, nullptr, &constants, 0, 0);
        const UINT zero[4]{};
        // Both buffers are scratch until RunCullPhase. The main draw rebuilds
        // its own queues and indirect arguments after the light pass.
        ctx->ClearUnorderedAccessViewUint(m_indirectArgs.uav.Get(), zero);
        ID3D11UnorderedAccessView* writes[] = {m_candidates.uav.Get(), m_indirectArgs.uav.Get()};
        // Keep the normal mask bound for all other exclusions. If the small
        // extra allocation fails, use the original caster set for this map.
        auto* casterCells = m_cellMask.srv.Get();
        if (map.casters == DistantSun::Casters::All || map.casters == DistantSun::Casters::Overlap) {
            std::array<std::uint32_t, kCellMaskWords> cells;
            if (map.casters == DistantSun::Casters::All) cells.fill(UINT32_MAX);
            else ExpandSunCells(cells, m_cellBits.data());
            if (m_sunCasterCells.srv) {
                ctx->UpdateSubresource(m_sunCasterCells.buffer.Get(), 0, nullptr, cells.data(), 0, 0);
                casterCells = m_sunCasterCells.srv.Get();
            } else if (CreateStructuredBuffer(m_sunCasterCells, 4u, kCellMaskWords, cells.data(), false, nullptr)) {
                casterCells = m_sunCasterCells.srv.Get();
            }
        }
        ID3D11ShaderResourceView* cull[] = {
            m_instances.srv.Get(), m_assets.srv.Get(), m_groups.srv.Get(), m_clusters.srv.Get(),
            m_instanceBounds.srv.Get(), m_cellMask.srv.Get(), casterCells
        };
        ctx->CSSetShaderResources(0, 7, cull);
        ctx->CSSetUnorderedAccessViews(0, 2, writes, nullptr);
        ctx->CSSetConstantBuffers(0, 1, m_frameCb.GetAddressOf());
        ctx->CSSetConstantBuffers(4, 1, map.cb.GetAddressOf());
        for (auto* pass : {m_csSunCount.Get(), m_csSunCull.Get()}) { // how much each detail takes, then the finest that fits
            ctx->CSSetShader(pass, nullptr, 0);
            Dispatch2D((m_instanceCount + 63u) / 64u);
        }
        ctx->CSSetShader(m_csSunArgs.Get(), nullptr, 0);
        ctx->Dispatch(1, 1, 1);
        ++m_dispatchesLastFrame;
        UnbindCompute();
        const D3D11_BOX box{16, 0, 0, 24, 1, 1};
        ctx->CopySubresourceRegion(map.counters.Get(), 0, 0, 0, 0, m_indirectArgs.buffer.Get(), 0, &box);

        ctx->ClearDepthStencilView(map.dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
        ctx->OMSetRenderTargets(0, nullptr, map.dsv.Get());
        ctx->OMSetDepthStencilState(m_dsStandardLessEqual.Get(), 0);
        ctx->OMSetBlendState(m_bsOpaque.Get(), nullptr, 0xffffffffu);
        const D3D11_VIEWPORT vp{0, 0, float(DistantSun::resolution), float(DistantSun::resolution), 0, 1};
        ctx->RSSetViewports(1, &vp);
        ctx->RSSetState(map.raster.Get());
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(m_vsSun.Get(), nullptr, 0);
        ctx->VSSetConstantBuffers(4, 1, map.cb.GetAddressOf());
        ID3D11ShaderResourceView* draw[] = {
            m_instances.srv.Get(), m_candidates.srv.Get(), m_vertices.srv.Get(), m_clusters.srv.Get(),
            m_triangles.srv.Get(), m_materials.srv.Get()
        };
        ctx->VSSetShaderResources(0, 6, draw);
        ID3D11ShaderResourceView* atlas[] = {
            m_diffuseAtlasSrv ? m_diffuseAtlasSrv.Get() : m_fallbackAtlasSrv.Get(),
            m_overflowAtlasSrv ? m_overflowAtlasSrv.Get() : m_fallbackAtlasSrv.Get()
        };
        ctx->PSSetShader(m_psSun.Get(), nullptr, 0);
        ctx->PSSetSamplers(0, 1, m_samplerLinearWrap.GetAddressOf());
        ctx->PSSetShaderResources(10, 2, atlas);
        ctx->DrawInstancedIndirect(m_indirectArgs.buffer.Get(), 0);
        ++m_drawCallsLastFrame;
        ID3D11ShaderResourceView* clear[6]{};
        ctx->VSSetShaderResources(0, 6, clear);
        ctx->PSSetShaderResources(10, 2, clear);
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
        map.valid = true;
        ++map.refreshes;
    }

    bool D3D11NaniteRenderer::ShadeNativeSun(const NativeSunView& view)
    {
        auto& map = m_distantSun;
        if (!map.valid || (map.casters != DistantSun::Casters::All && map.casters != DistantSun::Casters::Parent) ||
            !m_frame.hasDistantSun || !view.target || !view.depth ||
            !m_vsFullscreen || !(view.nativeRange > 0.0f) ||
            (view.ground ? !m_psCoarseGround || !m_bsMultiply : !m_psNativeSun || !m_bsMinRed))
            return false;
        auto* heights = view.ground && m_terrain && m_frame.useAmbientMatrix && m_frame.terrainScaleBias.x > 0.0f
                      ? m_terrain->GrassHeights(m_device.Get()) : nullptr;
        if (view.ground && !heights) return false;
        struct Constants
        {
            XMFLOAT4X4 invViewProj;
            XMFLOAT4 viewport; // origin, inverse size
            XMFLOAT4 eye;      // w = the game's shadow range
            XMFLOAT4 fade;     // x = strength near the horizon
            DistantSun::Projection sun;
            XMFLOAT4 landScaleBias, landSun, landSunColor;
            AmbientRows landAmbient;
            std::int32_t loadedOrigin[2];
            std::uint32_t loadedCells[2];
        } c{};
        static_assert(sizeof(Constants) == 288);
        XMVECTOR det;
        const auto inverse = XMMatrixInverse(&det, XMLoadFloat4x4(&view.viewProj));
        const float d = XMVectorGetX(det);
        if (!std::isfinite(d) || d == 0.0f || view.viewport.Width < 1.0f || view.viewport.Height < 1.0f) return false;
        XMStoreFloat4x4(&c.invViewProj, inverse);
        c.viewport = {view.viewport.TopLeftX, view.viewport.TopLeftY, 1.0f / view.viewport.Width, 1.0f / view.viewport.Height};
        c.eye = {view.eye.x, view.eye.y, view.eye.z, view.nativeRange};
        // The map's depth axis is the unit sun direction, scaled. Same fade as DistantSunLight.
        const float height = -map.projection.z.z / map.projection.scale.z;
        const float t = std::clamp((height - 0.04f) / 0.06f, 0.0f, 1.0f);
        c.fade = {t * t * (3.0f - 2.0f * t), 0.0f, 0.0f, 0.0f};
        if (c.fade.x <= 0.0f) return false;
        c.sun = map.projection;
        if (view.ground) {
            const auto& f = m_frame;
            c.landScaleBias = f.terrainScaleBias;
            c.landSun = {f.sunDir.x, f.sunDir.y, f.sunDir.z, 0.0f};
            c.landSunColor = {f.sunColor.x, f.sunColor.y, f.sunColor.z, 0.0f};
            c.landAmbient = f.ambientMatrix;
            std::memcpy(c.loadedOrigin, view.loadedOrigin, sizeof(c.loadedOrigin));
            std::memcpy(c.loadedCells, view.loadedCells, sizeof(c.loadedCells));
        }
        if (!m_nativeSunCb) {
            const CD3D11_BUFFER_DESC desc(sizeof(c), D3D11_BIND_CONSTANT_BUFFER);
            if (FAILED(m_device->CreateBuffer(&desc, nullptr, &m_nativeSunCb))) return false;
        }
        auto* ctx = m_context.Get();
        ctx->UpdateSubresource(m_nativeSunCb.Get(), 0, nullptr, &c, 0, 0);
        ctx->OMSetRenderTargets(1, &view.target, nullptr);
        ctx->OMSetDepthStencilState(m_dsDisabled.Get(), 0);
        ctx->OMSetBlendState(view.ground ? m_bsMultiply.Get() : m_bsMinRed.Get(), nullptr, 0xFFFFFFFFu);
        ctx->RSSetViewports(1, &view.viewport);
        ctx->RSSetState(m_rsCullNone.Get());
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(m_vsFullscreen.Get(), nullptr, 0);
        ctx->PSSetShader(view.ground ? m_psCoarseGround.Get() : m_psNativeSun.Get(), nullptr, 0);
        ctx->PSSetConstantBuffers(0, 1, m_nativeSunCb.GetAddressOf());
        ID3D11ShaderResourceView* inputs[] = {map.srv.Get(), view.depth, heights};
        ctx->PSSetShaderResources(7, 3, inputs);
        ctx->Draw(3, 0);
        ID3D11ShaderResourceView* empty[3]{};
        ctx->PSSetShaderResources(7, 3, empty);
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
        return true;
    }

    std::uint32_t D3D11NaniteRenderer::ReadbackDistantSunChunks() const
    {
        if (!DistantSunReady() || !m_distantSun.valid) return 0;
        auto* counters = m_distantSun.counters.Get();
        D3D11_MAPPED_SUBRESOURCE read{};
        if (FAILED(m_context->Map(counters, 0, D3D11_MAP_READ, 0, &read))) return UINT32_MAX;
        const auto* values = static_cast<const std::uint32_t*>(read.pData);
        const auto result = values[1] ? UINT32_MAX : values[0];
        m_context->Unmap(counters, 0);
        return result;
    }
}
