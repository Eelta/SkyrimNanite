#include "PCH.h"
#include "ActiveCellProbe.h"
#include "ActiveCellExperiment.h"
#include "ActiveCellCoverage.h"
#include "ActiveCellBindings.h"
#include "ActiveCellPair.h"
#include "ActiveCellQuality.h"
#include "ActiveCellSurface.h"
#include "ActiveIndexCache.h"
#include "autocook/AutoCook.h"
#include "SafeHook.h"
#include <RE/N/NiSkinPartition.h>
#include <atomic>
#include <bit>
#include <cmath>
#include <utility>

namespace snan::skse::activecell {
namespace {
using RT = RE::RENDER_TARGETS;
constexpr std::uint32_t layout[]{RT::kMAIN, RT::kMOTION_VECTOR, RT::kRAWINDIRECT_DOWNSCALED, RT::kINDIRECT,
                                 RT::kINDIRECT_DOWNSCALED, RT::kRAWINDIRECT, RT::kRAWINDIRECT_PREVIOUS,
                                 RT::kRAWINDIRECT_PREVIOUS_DOWNSCALED};

bool installed{};
std::atomic<std::uint64_t> published{1};
std::atomic<std::uint64_t> attachment{1};
thread_local std::uint64_t observed{};
thread_local unsigned completed{};
thread_local std::unique_ptr<IndexCache> cache;
thread_local unsigned privateRequest{};
thread_local auto privateMode = IndexCache::Mode::Cuts;
struct DepthAttempt {
    PairedDepth depth;
    Geometry geometry;
    Ready cut;
    std::uintptr_t shape{};
    active::View camera;
    bool footprintChecked{};
};
// A successful private experiment authorizes one immediately following
// frame only. Do not carry an engine object or a borrowed IA pointer over.
struct Permit {
    Target target;
    std::uint64_t frame{}, generation{};
    std::uintptr_t shape{};
    unsigned base{}, technique{};
    RE::NiTransform world;
    active::View camera;
    Geometry geometry;
    Ready cut;
    ComPtr<ID3D11Buffer> vertex, index, selected;
    ComPtr<ID3D11Resource> primary;
    BeforeColor before;

    bool Same(const Scope& draw, const Geometry& g, const active::View& view) const noexcept {
        const auto& now = draw.pass->geometry->world;
        return draw.owner.base == base && reinterpret_cast<std::uintptr_t>(draw.pass->geometry) == shape &&
               g == geometry && cut.index == selected.Get() &&
               geometry.vertex == vertex.Get() && geometry.index == index.Get() &&
               now.scale == world.scale && now.translate == world.translate &&
               !std::memcmp(now.rotate.entry, world.rotate.entry, sizeof(world.rotate.entry)) &&
               SameCamera(view, camera);
    }
};
thread_local std::unique_ptr<Permit> nextPermit;
thread_local bool stopPaired{};
struct Sample {
    ID3D11DeviceContext* context{};
    std::uint64_t frame{}, indexed{}, setups{}, generation{};
    unsigned request{}, matched{}, targets{}, valid{}, multiple{}, records{}, boundary{};
    unsigned owners{}, noDraw{}, auxiliary{}, unscoped{}, otherContext{};
    Target target;
    std::unique_ptr<Pair> pair;
    std::unique_ptr<DepthAttempt> prepass;
    std::unique_ptr<Permit> permit;
    bool rechecking{}, sentDepth{}, sentColor{}, inspected{};
    unsigned colors{};
    Quality quality;
    LiveSurface live;
    unsigned depthAttempts{};
    unsigned attempts{}, replaced{}, originalCount{}, cutCount{};
    Opportunities opportunity, staticSite;
};
thread_local Sample* sample{};
thread_local std::unique_ptr<Sample> storage;

template<class T> std::uintptr_t Identity(T* p) noexcept { return reinterpret_cast<std::uintptr_t>(p); }

std::string Texture(ID3D11DeviceContext& ctx, UINT slot) {
    ComPtr<ID3D11ShaderResourceView> view;
    ctx.PSGetShaderResources(slot, 1, &view);
    if (!view) return "-";
    D3D11_SHADER_RESOURCE_VIEW_DESC d{};
    view->GetDesc(&d);
    ComPtr<ID3D11Resource> resource;
    ComPtr<ID3D11Texture2D> tex;
    view->GetResource(&resource);
    if (FAILED(resource.As(&tex)) || d.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) return "other";
    D3D11_TEXTURE2D_DESC t{};
    tex->GetDesc(&t);
    return std::format("{}x{}:{}:{}+{}", t.Width, t.Height, unsigned(d.Format),
                       d.Texture2D.MostDetailedMip, d.Texture2D.MipLevels);
}

void Describe(const Bindings& b, ID3D11DeviceContext& ctx, const Scope& draw, UINT count, UINT start, INT base,
              bool eligible) {
    auto& s = *sample;
    const auto& o = b.outputs;
    const auto& f = o.format;
    const auto& d = b.ds;
    const auto* material = draw.pass->shaderProperty ? draw.pass->shaderProperty->material : nullptr;
    const auto& pos = draw.pass->geometry->world.translate;
    const auto* name = draw.pass->geometry->name.c_str();
    auto* rd = draw.pass->geometry->GetGeometryRuntimeData().rendererData;
    auto* shape = draw.pass->geometry->AsTriShape();
    if (!rd || !shape) return;
    const auto& geo = shape->GetTrishapeRuntimeData();
    D3D11_BUFFER_DESC vb{}, ib{};
    b.vb->GetDesc(&vb);
    b.ib->GetDesc(&ib);
    spdlog::info("[ActiveShape] frame={} request={} seq={} id={:08X} base={:08X} ring={} candidate={} eligible={} "
        "tech={:08X} feature={} lights={} shadow={} xyz={:.2f},{:.2f},{:.2f} "
        "geo={:X} vb={:X} ib={:X} usage={},{} bufferBytes={},{} vertex={} tris={} flags={:X} stride={} sameVB={} sameIB={} "
        "args={},{},{} ia={},{},{},{},{} t0={} t1={} t5={} "
        "rt={},{},{},{},{},{},{},{} depth={} vp={}x{}@{}x{}:{}..{} "
        "depthTest={} func={} write={} stencil={} ref={} readMask={} writeMask={} "
        "front={},{},{},{} back={},{},{},{} cull={} ccw={} valid={} shape='{}' model='{}'",
        s.frame, s.request, s.indexed, draw.owner.ref, draw.owner.base,
        draw.owner.radius, draw.owner.eligible, eligible, draw.technique, material ? unsigned(material->GetFeature()) : ~0u,
        draw.pass->numLights, draw.pass->numShadowLights, pos.x, pos.y, pos.z, Identity(shape),
        Identity(b.vb.Get()), Identity(b.ib.Get()), unsigned(vb.Usage), unsigned(ib.Usage), vb.ByteWidth, ib.ByteWidth,
        geo.vertexCount,
        geo.triangleCount, unsigned(rd->vertexDesc.GetFlags()), rd->vertexDesc.GetSize(),
        Identity(rd->vertexBuffer) == Identity(b.vb.Get()), Identity(rd->indexBuffer) == Identity(b.ib.Get()),
        count, start, base, b.stride,
        b.vertexOffset, unsigned(b.indexFormat), b.indexOffset, unsigned(b.topology),
        Texture(ctx, 0), Texture(ctx, 1), Texture(ctx, 5),
        unsigned(f[0]), unsigned(f[1]), unsigned(f[2]), unsigned(f[3]), unsigned(f[4]), unsigned(f[5]),
        unsigned(f[6]), unsigned(f[7]), unsigned(o.depth), o.viewport.Width, o.viewport.Height, o.width, o.height,
        o.viewport.MinDepth, o.viewport.MaxDepth, d.DepthEnable, unsigned(d.DepthFunc), unsigned(d.DepthWriteMask),
        d.StencilEnable, b.stencil, d.StencilReadMask, d.StencilWriteMask, unsigned(d.FrontFace.StencilFunc),
        unsigned(d.FrontFace.StencilFailOp), unsigned(d.FrontFace.StencilDepthFailOp),
        unsigned(d.FrontFace.StencilPassOp), unsigned(d.BackFace.StencilFunc), unsigned(d.BackFace.StencilFailOp),
        unsigned(d.BackFace.StencilDepthFailOp), unsigned(d.BackFace.StencilPassOp),
        unsigned(b.rs.CullMode), b.rs.FrontCounterClockwise, o.Opaque(), name ? name : "", draw.owner.model);
}

void Auxiliary(ID3D11DeviceContext& ctx, const Scope& draw, UINT count, UINT start, INT base) {
    auto& s = *sample;
    auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
    auto* shape = draw.pass->geometry->AsTriShape();
    if (!renderer || !shape) return;
    auto* rd = shape->GetGeometryRuntimeData().rendererData;
    if (!rd || !rd->indexBuffer || !rd->vertexBuffer) return;
    ComPtr<ID3D11DepthStencilView> dsv;
    ComPtr<ID3D11RenderTargetView> rt;
    ctx.OMGetRenderTargets(1, &rt, &dsv);
    if (!dsv) return;
    ComPtr<ID3D11Resource> depth;
    dsv->GetResource(&depth);
    const auto& primary = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
    const bool main = Identity(depth.Get()) == Identity(primary.texture);
    D3D11_DEPTH_STENCIL_VIEW_DESC view{};
    dsv->GetDesc(&view);
    ComPtr<ID3D11DepthStencilState> state;
    UINT ref{};
    ctx.OMGetDepthStencilState(&state, &ref);
    D3D11_DEPTH_STENCIL_DESC ds = CD3D11_DEPTH_STENCIL_DESC(D3D11_DEFAULT);
    if (state) state->GetDesc(&ds);
    ComPtr<ID3D11Buffer> vb, ib;
    UINT stride{}, vo{}, io{};
    DXGI_FORMAT fmt{};
    ctx.IAGetVertexBuffers(0, 1, &vb, &stride, &vo);
    ctx.IAGetIndexBuffer(&ib, &fmt, &io);
    const bool same = Identity(rd->vertexBuffer) == Identity(vb.Get()) && Identity(rd->indexBuffer) == Identity(ib.Get());
    ++s.auxiliary;
    spdlog::info("[ActiveRoute] frame={} request={} seq={} id={:08X} geo={:X} mode={} tech={:X} "
        "args={},{},{} vb={:X} ib={:X} same={} main={} rt={} depth={} test={} func={} write={} stencil={} ref={}",
        s.frame, s.request, s.indexed, draw.owner.ref, Identity(shape), draw.owner.mode, draw.technique,
        count, start, base, Identity(vb.Get()), Identity(ib.Get()), same, main, rt.Get() != nullptr,
        unsigned(view.Format), ds.DepthEnable,
        unsigned(ds.DepthFunc), unsigned(ds.DepthWriteMask), ds.StencilEnable, ref);
}

std::optional<active::View> ModelView(const RE::NiTransform& world, const D3D11_VIEWPORT& viewport,
                                      SurveyProjection* survey = nullptr) {
    auto* camera = RE::Main::WorldRootCamera();
    auto* shadow = RE::BSGraphics::RendererShadowState::GetSingleton();
    if (!camera || !shadow || !(world.scale >= 0.001f && world.scale < 1000.f)) return {};
    auto& state = shadow->GetRuntimeData();
    const DirectX::XMFLOAT4X4 m = state.cameraData.getEye(0).viewProjMat;
    const auto relative = world.translate - state.posAdjust.getEye(0);
    const auto from = camera->world.translate - world.translate;
    const auto& r = world.rotate.entry;
    active::Point eye{};
    for (unsigned i = 0; i < 3; ++i)
        eye[i] = (from.x * r[0][i] + from.y * r[1][i] + from.z * r[2][i]) / world.scale;
    auto column = [&](unsigned j) {
        active::Plane p{};
        for (unsigned i = 0; i < 3; ++i)
            p[i] = r[0][i] * m.m[0][j] + r[1][i] * m.m[1][j] + r[2][i] * m.m[2][j];
        p[3] = (relative.x * m.m[0][j] + relative.y * m.m[1][j] + relative.z * m.m[2][j] + m.m[3][j]) /
               world.scale;
        return p;
    };
    const auto x = column(0), y = column(1), w = column(3), z = column(2);
    const auto pad = 1.f / world.scale;
    if (survey) {
        survey->x = x;
        survey->y = y;
        survey->w = w;
        survey->z = z;
        survey->eye = eye;
        survey->width = viewport.Width;
        survey->height = viewport.Height;
        survey->pad = pad;
        survey->maxDepth = viewport.MaxDepth;
    }
    return active::Project(x, y, w, eye, viewport.Width, viewport.Height, pad, z, viewport.MaxDepth);
}

bool SafePipeline(ID3D11DeviceContext& ctx) {
    ComPtr<ID3D11GeometryShader> gs;
    ComPtr<ID3D11HullShader> hs;
    ComPtr<ID3D11DomainShader> ds;
    ComPtr<ID3D11Predicate> predicate;
    BOOL value{};
    ctx.GSGetShader(&gs, nullptr, nullptr);
    ctx.HSGetShader(&hs, nullptr, nullptr);
    ctx.DSGetShader(&ds, nullptr, nullptr);
    ctx.GetPredication(&predicate, &value);
    if (gs || hs || ds || predicate) return false;
    ID3D11Buffer* outputs[D3D11_SO_BUFFER_SLOT_COUNT]{};
    ctx.SOGetTargets(D3D11_SO_BUFFER_SLOT_COUNT, outputs);
    bool safe = true;
    for (auto* output : outputs)
        if (output) { output->Release(); safe = false; }
    return safe;
}

struct Replacement {
    ComPtr<ID3D11Buffer> previous;
    Ready cut;
};

std::optional<Geometry> Match(const Bindings& b, const Scope& draw, UINT count, UINT start, INT base,
                              bool depthOnly = false) {
    if (!depthOnly && (!draw.owner.eligible || draw.owner.mode || !draw.pass ||
        !draw.pass->shaderProperty || !draw.pass->shaderProperty->material ||
        !b.outputs.Opaque() || b.outputs.compare != D3D11_COMPARISON_EQUAL ||
        b.ds.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO)) return {};
    if (draw.calls != 1 || !draw.pass || !draw.pass->geometry || start || base ||
        b.outputs.depth != DXGI_FORMAT_D32_FLOAT_S8X24_UINT || b.ds.StencilEnable ||
        b.rs.CullMode != D3D11_CULL_BACK ||
        b.rs.FillMode != D3D11_FILL_SOLID || !b.rs.FrontCounterClockwise || b.rs.DepthBias ||
        b.rs.SlopeScaledDepthBias != 0 || b.vertexOffset || b.indexOffset || b.indexFormat != DXGI_FORMAT_R16_UINT)
        return {};
    auto* shape = draw.pass->geometry->AsTriShape();
    if (!shape) return {};
    auto* data = shape->GetGeometryRuntimeData().rendererData;
    const auto& n = shape->GetTrishapeRuntimeData();
    if (!data || Identity(data->vertexBuffer) != Identity(b.vb.Get()) ||
        Identity(data->indexBuffer) != Identity(b.ib.Get()) || !n.vertexCount || !n.triangleCount ||
        3u * n.triangleCount != count) return {};
    using V = RE::BSGraphics::Vertex;
    const auto& desc = data->vertexDesc;
    const auto format = unsigned(desc.GetFlags());
    if ((format != 0x1b && format != 0x3b) || (std::bit_cast<std::uint64_t>(desc) & 15) * 4 != b.stride) return {};
    return Geometry{b.vb.Get(), b.ib.Get(), n.vertexCount, n.triangleCount, b.stride,
                    desc.GetAttributeOffset(V::VA_TEXCOORD0), desc.GetAttributeOffset(V::VA_NORMAL), false};
}

void PrepareDepth(ID3D11DeviceContext& ctx, const Scope& draw, UINT count, UINT start, INT base,
                  Replacement& swap) {
    auto& s = *sample;
    const auto& target = s.target;
    if (!target.paired || !cache || draw.owner.mode != 12 || draw.technique != 0x2046 ||
        draw.owner.ref != target.form || target.triangles * 3 != count) return;
    Bindings b;
    if (!b.Read(ctx, true)) return;
    if (++s.depthAttempts != 1) {
        if (!s.sentDepth) s.prepass.reset();
        return;
    }
    auto geometry = Match(b, draw, count, start, base, true);
    auto view = ModelView(draw.pass->geometry->world, b.outputs.viewport);
    if (!geometry || !view || !SafePipeline(ctx)) {
        spdlog::info("[ActiveDepth] id={} rejected geometry={} view={} cull={} ccw={} bias={} slope={} depth={} "
                     "viewport={}x{} range={}..{}", target.id, bool(geometry), bool(view), unsigned(b.rs.CullMode),
                     b.rs.FrontCounterClockwise, b.rs.DepthBias, b.rs.SlopeScaledDepthBias, unsigned(b.outputs.depth),
                     b.outputs.viewport.Width, b.outputs.viewport.Height, b.outputs.viewport.MinDepth,
                     b.outputs.viewport.MaxDepth);
        return;
    }
    // An OM UAV would make the extra depth submissions observable.
    ID3D11UnorderedAccessView* uavs[D3D11_PS_CS_UAV_REGISTER_COUNT]{};
    ctx.OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, D3D11_PS_CS_UAV_REGISTER_COUNT, uavs);
    bool writable = false;
    for (auto* uav : uavs)
        if (uav) { uav->Release(); writable = true; }
    if (writable) return;
    geometry->hierarchy = !target.facing;
    if (target.once && s.permit) {
        auto& permit = *s.permit;
        ComPtr<ID3D11Resource> now;
        b.dsv->GetResource(&now);
        const bool same = permit.Same(draw, *geometry, *view) && permit.primary.Get() == now.Get();
        const auto& prior = permit.camera;
        const auto& world = draw.pass->geometry->world;
        spdlog::info("[ActiveConfirm] id={} accepted={} base={} shape={} geometry={} selected={} transform={} "
                     "depth={} camera={} eye={} forward={} z={} maxDepth={} projectionDelta={} size={}",
                     target.id, same, draw.owner.base == permit.base, Identity(draw.pass->geometry) == permit.shape,
                     *geometry == permit.geometry, permit.cut.index == permit.selected.Get(),
                     world.scale == permit.world.scale && world.translate == permit.world.translate &&
                         !std::memcmp(world.rotate.entry, permit.world.rotate.entry, sizeof(world.rotate.entry)),
                     now.Get() == permit.primary.Get(), SameCamera(*view, prior), view->eye == prior.eye,
                     view->forward == prior.forward, view->z == prior.z, view->maxDepth == prior.maxDepth,
                     view->projection - prior.projection, view->width == prior.width && view->height == prior.height);
        if (!same) s.permit.reset();
    }
    // This request is the only consumer of the selected buffer. On a
    // qualified frame no Prepare, upload or re-selection is permitted.
    auto cut = s.permit ? s.permit->cut :
        cache->Prepare(*geometry, *view,
                       {(target.cull & 1) != 0, (target.cull & 2) != 0, target.maxPixels}, true);
    if (!cut) return;
    auto attempt = std::make_unique<DepthAttempt>();
    if (!attempt->depth.Capture(ctx, b, {b.ib.Get(), count, start, base, b.indexOffset}, {cut.index, cut.count})) {
        spdlog::info("[ActiveDepth] id={} private depth unavailable", target.id);
        return;
    }
    if ((target.contour || target.facing) && s.permit) {
        attempt->footprintChecked = attempt->depth.SameCoverage(ctx, target.facing);
        if (!attempt->footprintChecked) s.permit.reset();
    }
    attempt->shape = Identity(draw.pass->geometry);
    attempt->geometry = *geometry;
    attempt->cut = cut;
    attempt->camera = *view;
    s.prepass = std::move(attempt);
    if (target.once && s.permit && !stopPaired) {
        swap.previous = b.ib;
        swap.cut = cut;
    }
}

void Probe(ID3D11DeviceContext& ctx, const Scope& draw, const Bindings& b, UINT count, UINT start, INT base,
           Replacement& swap) {
    auto& s = *sample;
    const auto& target = s.target;
    if (!cache || s.pair || !target.id || (target.specular && Completed(target.id)) || draw.owner.ref != target.form ||
        3u * target.triangles != count) return;
    if (!s.sentColor) ++s.attempts;
    auto geometry = Match(b, draw, count, start, base);
    auto view = ModelView(draw.pass->geometry->world, b.outputs.viewport);
    const bool safe = geometry && view && SafePipeline(ctx);
    if (!s.sentDepth) Describe(b, ctx, draw, count, start, base, safe);
    if (!safe) {
        spdlog::info("[ActivePair] id={} geometry={} view={} rejected", target.id, bool(geometry), bool(view));
        return;
    }
    if (target.paired) {
        const auto& prior = s.prepass;
        if (!prior) return;
        geometry->hierarchy = !target.facing;
        if (Identity(draw.pass->geometry) != prior->shape || *geometry != prior->geometry ||
            view->eye != prior->camera.eye || view->forward != prior->camera.forward ||
            !prior->depth.Compatible(b)) {
            spdlog::info("[ActiveDepth] id={} disjoint shape={} buffers={} eye={} forward={} primary={}", target.id,
                Identity(draw.pass->geometry) == prior->shape, *geometry == prior->geometry, view->eye == prior->camera.eye,
                view->forward == prior->camera.forward, prior->depth.Compatible(b));
            return;
        }
        // Both submissions consume the very same immutable interval of the
        // cached index buffer. Never select again under the color camera.
        const auto& cut = prior->cut;
        // Commit color before any logging, readback or allocation. All
        // validation through this point uses current bindings or the
        // already reserved depth interval for this same-frame geometry.
        if (s.sentDepth && !s.sentColor) {
            if (s.permit && s.permit->technique == draw.technique &&
                s.permit->Same(draw, *geometry, *view) && s.colors == 1) {
                swap.previous = b.ib;
                swap.cut = cut;
                // Recording cannot veto the color submission once the
                // corresponding depth has been committed.
                s.permit->before.Capture(ctx, b);
            }
            return;
        }
        auto result = std::make_unique<Pair>();
        if (!Compare(ctx, b, {b.ib.Get(), count, start, base, b.indexOffset}, {cut.index, cut.count},
                     *result, &prior->depth, s.sentColor ? &s.live : nullptr,
                     s.sentColor && s.permit ? &s.permit->before : nullptr, target.specular)) {
            if (target.specular) {
                // A missing output can persist every frame. Retire this
                // request instead of repeating a blocking read indefinitely.
                completed = target.id;
                spdlog::warn("[ActivePair] id={} frame={} direct specular comparison failed", target.id, s.frame);
            }
            return;
        }
        const auto projection = active::ReversedProjection(*view);
        if (!projection) return;
        result->zScale = projection->scale;
        result->zOffset = projection->offset;
        if (target.once || target.facing) {
            const bool ok = s.quality.Measure(*result) && s.quality.Accept(target.contour, target.facing);
            const bool reduced = target.facing ? !cut.simplified && (cut.outside || cut.backface) : cut.simplified != 0;
            if (s.sentColor) {
                s.inspected = ok;
            } else if (target.once && ok && reduced && cut.count < count && !s.rechecking && !stopPaired) {
                auto p = std::make_unique<Permit>();
                p->target = target;
                p->frame = s.frame;
                p->generation = s.generation;
                p->base = draw.owner.base;
                p->shape = Identity(draw.pass->geometry);
                p->technique = draw.technique;
                p->world = draw.pass->geometry->world;
                p->camera = *view;
                p->geometry = *geometry;
                p->cut = cut;
                p->vertex = b.vb;
                p->index = b.ib;
                p->selected = cut.index;
                p->primary = prior->depth.primary;
                if (p->before.Reserve(ctx, b)) s.permit = std::move(p);
            }
        }
        const auto& a = result->images[0];
        const auto& c = result->images[1];
        spdlog::info("[ActivePaired] id={} frame={} ref={:08X} px={} native={} cut={} clusters={} groups={} "
            "selected={} simplified={} outside={} backface={} prepassXor={} isolatedDepth={} mismatch={},{} "
            "holes={},{} extra={},{} diagnosticDraws=6 contour={} locked={} exactPreflight={} viewportMax={} "
            "facing={} sameSurface={}{}",
            target.id, s.frame, target.form, target.maxPixels, count / 3, cut.count / 3, cut.clusters, cut.groups,
            cut.selected, cut.simplified, cut.outside, cut.backface, result->depth, result->isolatedDepth,
            a.mismatch, c.mismatch, a.holes, c.holes, a.extra, c.extra, target.contour, cut.lockedVertices,
            prior->footprintChecked, view->maxDepth, target.facing, s.quality.sameSurface,
            target.specular ? " specular=true" : "");
        s.pair = std::move(result);
        return;
    }
    geometry->fine = (target.cull & 8) != 0;
    active::DepthPyramid depth;
    active::Policy policy{(target.cull & 1) != 0, (target.cull & 2) != 0};
    if ((target.cull & 4) && cache->Resident(*geometry)) {
        if (!ReadCurrentDepth(ctx, b, depth)) return;
        policy.currentDepth = &depth;
    }
    const auto cut = cache->Prepare(*geometry, *view, policy, true);
    if (!cut) return;
    auto result = std::make_unique<Pair>();
    if (!Compare(ctx, b, {b.ib.Get(), count, start, base, b.indexOffset}, {cut.index, cut.count}, *result)) {
        spdlog::warn("[ActivePair] id={} private comparison unavailable", target.id);
        return;
    }
    bool covered = false;
    for (std::size_t i = 0; i < result->images[0].rgba.size(); i += 8) {
        std::uint16_t red{};
        std::memcpy(&red, result->images[0].rgba.data() + i, 2);
        if (red != 0xfbff) { covered = true; break; }
    }
    const bool exact = covered && result->depth == 0 && result->stencil == 0 && result->visibleDepth == 0 &&
        !result->surfaceMismatch[0] && !result->surfaceMismatch[1] &&
        (result->isolatedDepth == 0 || cut.occluded != 0) &&
        std::ranges::all_of(result->changed, [](unsigned n) { return n == 0; });
    spdlog::info("[ActivePair] id={} frame={} ref={:08X} native={} cut={} clusters={} groups={} selected={} "
        "outside={} backface={} occluded={} covered={} sceneExact={} color={} depth={} stencil={} isolatedDepth={} "
        "visibleDepth={} translated={} surfaceMismatch={},{} diagnosticDraws=4",
        target.id, s.frame, target.form, count / 3, cut.count / 3, cut.clusters, cut.groups, cut.selected,
        cut.outside, cut.backface, cut.occluded, covered, exact, result->changed[0], result->depth, result->stencil,
        result->isolatedDepth, result->visibleDepth, result->translated,
        result->surfaceMismatch[0], result->surfaceMismatch[1]);
    s.pair = std::move(result);
    if (exact) {
        swap.previous = b.ib;
        swap.cut = cut;
    }
}

void Observe(ID3D11DeviceContext& ctx, Scope& draw, UINT count, UINT start, INT base, Replacement& swap) {
    auto& s = *sample;
    if (++draw.calls == 2) ++s.multiple;
    if (!draw.owner.ref || !draw.owner.base || !draw.pass || !count || count % 3) return;
    ++s.matched;
    if (s.target.paired && draw.owner.mode) return PrepareDepth(ctx, draw, count, start, base, swap);
    Bindings bindings;
    if (draw.owner.mode || draw.owner.traceOnly || !bindings.Read(ctx) || !bindings.outputs.Opaque()) {
        if (s.request) Auxiliary(ctx, draw, count, start, base);
        return;
    }
    ++s.targets;
    ++s.valid;
    if (s.target.once && draw.owner.ref == s.target.form && s.target.triangles * 3 == count) ++s.colors;
    if (s.target.id) return Probe(ctx, draw, bindings, count, start, base, swap);
    bool eligible = false;
    if (Match(bindings, draw, count, start, base) && SafePipeline(ctx)) {
        const auto key = bindings.Key(ctx, draw.technique, draw.pass->shaderProperty->material);
        if (key.vs && key.ps && key.layout && key.textures[0] && key.textures[1]) {
            eligible = true;
            s.opportunity.Add(key, s.setups, count / 3);
            s.staticSite.Add(key, s.indexed, count / 3);
        }
    }
    if (s.request && (s.records++ < 4096 || draw.owner.rock))
        Describe(bindings, ctx, draw, count, start, base, eligible);
}

// Keep the capture machinery and its stack frame out of the normal call.
__declspec(noinline) void SubmitCapture(ID3D11DeviceContext* ctx, UINT count, UINT start, INT base) {
    auto& current = Scope::current;
    if (sample && sample->context == ctx && sample->generation == Generation()) {
        ++sample->indexed;
        if (auto* draw = std::exchange(current, nullptr)) {
            Replacement swap;
            try {
                Observe(*ctx, *draw, count, start, base, swap);
            } catch (...) {
                // A diagnostic failure must never consume a native draw.
                if (sample && sample->sentDepth) stopPaired = true;
                sample = nullptr;
            }
            if (sample && swap.cut && swap.previous && sample->generation == Generation()) {
                ctx->IASetIndexBuffer(swap.cut.index, DXGI_FORMAT_R16_UINT, 0);
                ctx->DrawIndexed(swap.cut.count, 0, 0);
                ctx->IASetIndexBuffer(swap.previous.Get(), DXGI_FORMAT_R16_UINT, 0);
                ++sample->replaced;
                sample->originalCount += count;
                sample->cutCount += swap.cut.count;
                if (sample->target.once) {
                    if (draw->owner.mode == 12) {
                        sample->sentDepth = true;
                    } else {
                        sample->sentColor = true;
                        // Verification must never lead to a second live
                        // submission, even when a readback fails.
                        try {
                            Bindings live;
                            if (live.Read(*ctx)) {
                                Replacement unused;
                                Probe(*ctx, *draw, live, count, start, base, unused);
                            }
                        } catch (...) {
                            sample->inspected = false;
                        }
                    }
                }
                current = draw;
                return;
            }
            current = draw;
        } else ++sample->unscoped;
    } else if (sample) ++sample->otherContext;
    ctx->DrawIndexed(count, start, base);
}

void STDMETHODCALLTYPE Submit(ID3D11DeviceContext* ctx, UINT count, UINT start, INT base) {
    auto& current = Scope::current;
    if (current && experiment::evaluating) {
        auto* draw = std::exchange(current, nullptr);
        if (!experiment::Submit(*ctx, *draw, count, start, base)) ctx->DrawIndexed(count, start, base);
        current = draw;
        return;
    }
    if (sample) return SubmitCapture(ctx, count, start, base);
    // Keep the hot native path eligible for a tail call. Dispatch through
    // the current context even when its vtable address has not changed.
    ctx->DrawIndexed(count, start, base);
}
} // namespace

bool SubmissionAvailable() noexcept { return installed; }

bool EstimateView(active::View& view, const Scope& draw, float width, float height) {
    if (!draw.pass || !draw.pass->geometry || !(width > 0 && height > 0)) return false;
    const auto camera = ModelView(draw.pass->geometry->world, {0, 0, width, height, 0, 1});
    if (!camera) return false;
    view = *camera;
    return true;
}

bool ValidateOpaque(Bindings& bindings, Geometry& geometry, active::View& view, ID3D11DeviceContext& ctx,
                    const Scope& draw, unsigned count, unsigned start, int base, FrameOutputs& outputs,
                    SurveyProjection* survey) {
    if (!bindings.Read(ctx, false, &outputs)) return false;
    const auto g = Match(bindings, draw, count, start, base);
    if (!g || !SafePipeline(ctx)) return false;
    const auto camera = ModelView(draw.pass->geometry->world, bindings.outputs.viewport, survey);
    if (!camera) return false;
    geometry = *g;
    view = *camera;
    return true;
}

bool Install() {
    if (installed) return true;
    const auto v = REL::Module::get().version();
    if (!::GetModuleHandleW(L"CommunityShaders.dll") || !REL::Module::IsAE() ||
        !SupportsSubmission(v.major(), v.minor(), v.patch(), v.build(), submitSequence)) return false;
    const REL::Relocation<std::uintptr_t> renderer{REL::ID{submitId}};
    auto bytes = submitSequence;
    const auto address = renderer.address() + submitOffset;
    auto& tramp = SKSE::GetTrampoline();
    if (tramp.free_size() < sizeof(void*) || !safe_hook::IsExecutable(address) ||
        !safe_hook::ReadMem(address, bytes.data(), bytes.size()) || bytes != submitSequence) return false;
    // Installation runs at PostLoad, before the first rendered frame. This
    // replaces two complete instructions, never a shared D3D dispatch slot.
    const auto site = address + bytes.size() - 6;
    tramp.write_call<6>(site, &Submit);
    installed = true;
    return true;
}

bool Bindings::Read(ID3D11DeviceContext& ctx, bool depthOnly, FrameOutputs* frameOutputs) {
    auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
    auto* shadow = RE::BSGraphics::RendererShadowState::GetSingleton();
    if (!renderer || !shadow) return false;
    const auto& slots = shadow->GetRuntimeData().renderTargets;
    const auto& targets = renderer->GetRuntimeData().renderTargets;
    for (std::size_t i = 0; i < rt.size(); ++i)
        if (!depthOnly && unsigned(slots[i]) != layout[i]) return false;
    ID3D11RenderTargetView* actual[8]{};
    ctx.OMGetRenderTargets(8, actual, &dsv);
    for (unsigned i = 0; i < 8; ++i) rt[i].Attach(actual[i]);
    if (!dsv) return false;
    auto& primary = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
    auto* expected = reinterpret_cast<ID3D11Resource*>(primary.texture);
    if (!expected) return false;
    for (unsigned i = 0; i < 8; ++i) {
        if (depthOnly) {
            if (rt[i]) return false;
        } else if (!rt[i] || rt[i].Get() != reinterpret_cast<ID3D11RenderTargetView*>(targets[layout[i]].RTV))
            return false;
    }
    if (depthOnly || !frameOutputs || !frameOutputs->Read(rt, dsv.Get(), expected, outputs)) {
        ComPtr<ID3D11Resource> depth;
        dsv->GetResource(&depth);
        D3D11_DEPTH_STENCIL_VIEW_DESC view{};
        dsv->GetDesc(&view);
        if (depth.Get() != expected || view.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2D || view.Texture2D.MipSlice)
            return false;
        outputs.mainDepth = true;
        outputs.depth = view.Format;
        if (!depthOnly) {
            for (unsigned i = 0; i < 8; ++i) {
                D3D11_RENDER_TARGET_VIEW_DESC desc{};
                rt[i]->GetDesc(&desc);
                if (desc.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || desc.Texture2D.MipSlice) return false;
                outputs.format[i] = desc.Format;
            }
        }
        outputs.sameTargets = !depthOnly;
        ComPtr<ID3D11Texture2D> texture;
        if (FAILED(depth.As(&texture))) return false;
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        outputs.width = desc.Width;
        outputs.height = desc.Height;
        outputs.singleSample = desc.SampleDesc.Count == 1 && desc.ArraySize == 1;
        if (frameOutputs && !depthOnly) frameOutputs->Remember(rt, dsv.Get(), expected, outputs);
    }
    UINT n = 1;
    ctx.RSGetViewports(&n, &outputs.viewport);
    if (n != 1) return false;
    ctx.OMGetDepthStencilState(&dss, &stencil);
    if (dss) dss->GetDesc(&ds);
    else ds = CD3D11_DEPTH_STENCIL_DESC(D3D11_DEFAULT);
    outputs.testDepth = ds.DepthEnable != FALSE;
    outputs.compare = ds.DepthFunc;
    ctx.OMGetBlendState(&blend, blendFactor.data(), &sampleMask);
    D3D11_BLEND_DESC bd = CD3D11_BLEND_DESC(D3D11_DEFAULT);
    if (blend) blend->GetDesc(&bd);
    outputs.writesColor = (sampleMask & 1) && !bd.AlphaToCoverageEnable && !bd.RenderTarget[0].BlendEnable &&
        (bd.RenderTarget[0].RenderTargetWriteMask & 7) == 7;
    ctx.RSGetState(&raster);
    if (raster) raster->GetDesc(&rs);
    else rs = CD3D11_RASTERIZER_DESC(D3D11_DEFAULT);
    ctx.IAGetPrimitiveTopology(&topology);
    ctx.IAGetVertexBuffers(0, 1, &vb, &stride, &vertexOffset);
    ctx.IAGetIndexBuffer(&ib, &indexFormat, &indexOffset);
    return ib && vb && topology == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
}

MaterialKey Bindings::Key(ID3D11DeviceContext& ctx, std::uint32_t technique, const void* material) const {
    MaterialKey k{};
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11InputLayout> input;
    ctx.VSGetShader(&vs, nullptr, nullptr);
    ctx.PSGetShader(&ps, nullptr, nullptr);
    ctx.IAGetInputLayout(&input);
    k.vs = Identity(vs.Get());
    k.ps = Identity(ps.Get());
    k.layout = Identity(input.Get());
    k.material = Identity(material);
    k.technique = technique;
    k.stencil = stencil;
    k.blend = Identity(blend.Get());
    k.depth = Identity(dss.Get());
    k.raster = Identity(raster.Get());
    k.sampleMask = sampleMask;
    k.blendFactor = blendFactor;
    k.vb = Identity(vb.Get());
    k.ib = Identity(ib.Get());
    ID3D11ShaderResourceView* textures[128]{};
    ID3D11SamplerState* samplers[16]{};
    auto collect = [](auto& src, auto& dst) {
        for (unsigned i = 0; i < dst.size(); ++i)
            if (auto* p = std::exchange(src[i], nullptr)) {
                dst[i] = Identity(p);
                p->Release();
            }
    };
    ctx.PSGetShaderResources(0, 128, textures);
    ctx.PSGetSamplers(0, 16, samplers);
    collect(textures, k.textures);
    collect(samplers, k.samplers);
    ctx.VSGetShaderResources(0, 128, textures);
    ctx.VSGetSamplers(0, 16, samplers);
    collect(textures, k.vsTextures);
    collect(samplers, k.vsSamplers);
    return k;
}

Scope::Scope(RE::BSRenderPass* p, Owner o, std::uint32_t t) noexcept :
    pass(p), owner(o), technique(t), previous(std::exchange(current, this)) {
    if (sample) {
        ++sample->setups;
        if (owner.ref) ++sample->owners;
    }
}
Scope::~Scope() {
    current = previous;
    if (sample && owner.ref && !calls) ++sample->noDraw;
}

bool Completed(unsigned id) noexcept { return id <= completed; }
bool Confirm(std::uint64_t frame) noexcept {
    if (!nextPermit) return false;
    if (!stopPaired && nextPermit->frame + 1 == frame && nextPermit->generation == Generation()) return true;
    nextPermit.reset();
    return false;
}
void Invalidate(bool attachments) noexcept {
    if (attachments) attachment.fetch_add(1, std::memory_order_release);
    published.fetch_add(1, std::memory_order_release);
}
std::uint64_t Generation() noexcept { return published.load(std::memory_order_acquire); }
std::uint64_t Attachment() noexcept { return attachment.load(std::memory_order_acquire); }

void Reset() noexcept {
    sample = nullptr;
    storage.reset();
    nextPermit.reset();
    if (cache) cache->Reset();
}

void Synchronize() noexcept {
    const auto latest = Generation();
    if (latest == observed) return;
    Reset();
    observed = latest;
}

void Begin(ID3D11DeviceContext* context, std::uint64_t frame, unsigned request, Target target,
           std::uint64_t generation) {
    if (!installed || !context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE ||
        generation != observed || generation != Generation()) return;
    if (!storage) storage = std::make_unique<Sample>();
    sample = storage.get();
    *sample = {};
    sample->context = context;
    sample->frame = frame;
    sample->generation = generation;
    sample->request = request;
    sample->target = target;
    auto permit = std::move(nextPermit);
    if (permit && !stopPaired && target.once && permit->target == target &&
        permit->frame + 1 == frame && permit->generation == generation) {
        sample->permit = std::move(permit);
        sample->rechecking = true;
    }
    if (target.id) {
        if (!cache) cache = std::make_unique<IndexCache>();
        const auto mode = target.facing ? IndexCache::Mode::Facing :
                          target.contour ? IndexCache::Mode::Contour : IndexCache::Mode::Cuts;
        const auto id = mode == IndexCache::Mode::Cuts ? 0u : target.id;
        if (id != privateRequest || mode != privateMode) {
            cache->Restart(mode);
            privateRequest = id;
            privateMode = mode;
        }
        cache->Begin(*context, frame);
    }
}

void Boundary(bool before) {
    if (!sample) return;
    ++sample->boundary;
    if (!sample->request) return;
    auto* shadow = RE::BSGraphics::RendererShadowState::GetSingleton();
    if (!shadow) return;
    const auto& r = shadow->GetRuntimeData().renderTargets;
    spdlog::info("[ActiveBoundary] frame={} request={} {} indexed={} valid={} slots={},{},{},{},{},{},{},{}",
                 sample->frame, sample->request, before ? "before" : "after", sample->indexed, sample->valid,
                 unsigned(r[0]), unsigned(r[1]), unsigned(r[2]), unsigned(r[3]),
                 unsigned(r[4]), unsigned(r[5]), unsigned(r[6]), unsigned(r[7]));
}

void End() {
    // Retire the frame. Only a qualified request may retain one selection
    // with its COM resources. It cannot retain an engine object.
    auto retired = std::move(storage);
    if (auto* s = std::exchange(sample, nullptr); s && s == retired.get()) {
        const bool evidence = s->request || s->pair;
        bool qualified = false;
        if (s->target.once) {
            const auto& q = s->quality;
            const auto& v = s->live;
            const bool matched = s->generation == Generation() && s->depthAttempts == 1 &&
                s->attempts == 1 && s->colors == 1 && s->prepass && s->pair;
            if (s->sentDepth) {
                stopPaired |= !matched || !s->sentColor || !s->inspected || !v.visible ||
                    v.holes || v.behind || v.changedDepth || v.changedStencil ||
                    std::ranges::any_of(v.mismatch, [](auto n) { return n != 0; });
                completed = s->target.id;
            } else if (matched && s->permit && s->permit->frame == s->frame &&
                       q.Accept(s->target.contour, s->target.facing) && !stopPaired) {
                nextPermit = std::move(s->permit);
                qualified = true;
            }
            spdlog::info("[ActiveOnce] id={} frame={} qualified={} depth={} color={} verified={} "
                "visible={} occluded={} behind={} holes={} mrt={},{},{},{},{},{},{},{} "
                "mask={} rgba={},{},{},{} changedDepth={} changedStencil={} "
                "tight={} shared={} pixels={} error={},{},{} stopped={}",
                s->target.id, s->frame, qualified, s->sentDepth, s->sentColor, s->inspected,
                v.visible, v.occluded, v.behind, v.holes, v.mismatch[0], v.mismatch[1], v.mismatch[2],
                v.mismatch[3], v.mismatch[4], v.mismatch[5], v.mismatch[6], v.mismatch[7],
                v.writeMask, v.rgba[0], v.rgba[1], v.rgba[2], v.rgba[3], v.changedDepth, v.changedStencil,
                q.tight, q.shared, q.pixels, q.tightMae, q.overlapMae, q.unionMae, stopPaired);
            if (s->target.specular)
                spdlog::info("[ActiveSpecular] id={} frame={} combinedError={},{},{}", s->target.id, s->frame,
                             q.tightWithSpecular, q.overlapWithSpecular, q.unionWithSpecular);
        }
        if (s->target.paired)
            spdlog::info("[ActiveDepth] id={} frame={} writers={} ready={} colors={}", s->target.id, s->frame,
                         s->depthAttempts, bool(s->prepass), s->attempts);
        s->prepass.reset();
        if (s->target.id && cache) {
            const auto& q = cache->Counters();
            spdlog::info("[ActiveCache] id={} frame={} attempts={} submitted={} completed={} failed={} overflow={} "
                "retained={} bytes={} staging={} indices={} uploads={} replacements={} nativeTris={} cutTris={} "
                "generation={} resets={} current={}",
                s->target.id, s->frame, s->attempts, q.submitted, q.completed, q.failed, q.overflow, q.nativeBytes,
                q.meshBytes, q.stagingBytes, q.indexBytes, q.uploads, s->replaced, s->originalCount / 3, s->cutCount / 3,
                s->generation, q.resets, s->generation == Generation());
            if (s->pair && !qualified) {
                completed = s->target.id;
                try {
                    if (!s->pair->Write(autocook::UserFolder() / std::format(L"ActiveCell-{}.acpair", completed)))
                        spdlog::warn("[ActivePair] id={} failed to write", completed);
                } catch (const std::exception& e) { spdlog::warn("[ActivePair] id={} {}", completed, e.what()); }
                s->pair.reset();
            }
        }
        const auto& m = s->opportunity;
        spdlog::info("[ActivePass] frame={} request={} indexed={} multiple={} matched={} targets={} valid={} "
                     "boundaries={} eligible={} triangles={} adjacent={} nearby16={} materialAdjacent={} "
                     "materialNearby16={} meshAdjacent={} meshNearby16={} setups={} staticAdjacent={} staticNearby16={} "
                     "owners={} noDraw={} auxiliary={} unscoped={} otherCtx={} replaced={} saved=0",
                     s->frame, s->request, s->indexed, s->multiple, s->matched, s->targets, s->valid,
                     s->boundary, m.eligible, m.triangles, m.adjacent, m.nearby,
                     m.sameMaterialAdjacent, m.sameMaterialNearby, m.sameMeshAdjacent, m.sameMeshNearby, s->setups,
                     s->staticSite.adjacent, s->staticSite.nearby, s->owners, s->noDraw,
                     s->auxiliary, s->unscoped, s->otherContext, s->replaced);
        if (evidence) {
            // A capture can be followed immediately by quit or travel.
            if (auto logger = spdlog::default_logger()) logger->flush();
        }
    }
}
} // namespace snan::skse::activecell
