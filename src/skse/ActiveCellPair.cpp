#include "ActiveCellPair.h"
#include "ActiveCellSurface.h"

#include <d3d11_1.h>
#include <cmath>
#include <cstring>
#include <fstream>
#include <span>

namespace snan::skse::activecell {
namespace {
struct Surface {
    ComPtr<ID3D11Texture2D> source, scratch;

    bool GetSource(ID3D11View& view, const Outputs& o, D3D11_TEXTURE2D_DESC& d) {
        ComPtr<ID3D11Resource> resource;
        view.GetResource(&resource);
        if (!resource || FAILED(resource.As(&source))) return false;
        source->GetDesc(&d);
        return d.Width == o.width && d.Height == o.height && d.SampleDesc.Count == 1 && d.ArraySize == 1;
    }

    bool Prepare(ID3D11Device& device, ID3D11View& view, const Outputs& o, UINT bind,
                 bool viewportOnly = false) {
        D3D11_TEXTURE2D_DESC d{};
        if (!GetSource(view, o, d)) return false;
        // A live depth copy must retain the whole subresource. Isolated
        // depth pairs and their color targets can share the smaller extent.
        if (viewportOnly) {
            d.Width = UINT(std::ceil(o.viewport.Width));
            d.Height = UINT(std::ceil(o.viewport.Height));
        }
        d.MipLevels = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = bind;
        d.CPUAccessFlags = d.MiscFlags = 0;
        return SUCCEEDED(device.CreateTexture2D(&d, nullptr, &scratch));
    }
};

// At most one readback texture per comparison. Consecutive targets with
// identical formats and dimensions share it after each map and unmap.
struct Readback {
    ID3D11Device& device;
    ID3D11DeviceContext& ctx;
    ComPtr<ID3D11Texture2D> stage;

    bool Copy(ID3D11Texture2D* source, const Pair& pair) {
        if (!source) return false;
        D3D11_TEXTURE2D_DESC d{};
        source->GetDesc(&d);
        if (!pair.width || !pair.height || pair.width > d.Width || pair.height > d.Height ||
            d.ArraySize != 1 || d.SampleDesc.Count != 1) return false;
        // Depth-stencil resources must copy the entire subresource. Colors
        // need only the pixels that will be read by the comparison.
        const bool color = (d.BindFlags & D3D11_BIND_DEPTH_STENCIL) == 0;
        const D3D11_BOX region{0, 0, 0, pair.width, pair.height, 1};
        if (color) {
            d.Width = pair.width;
            d.Height = pair.height;
        }
        d.MipLevels = 1;
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = d.MiscFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (stage) {
            D3D11_TEXTURE2D_DESC prior{};
            stage->GetDesc(&prior);
            if (prior.Width != d.Width || prior.Height != d.Height || prior.Format != d.Format)
                stage.Reset();
        }
        if (!stage && FAILED(device.CreateTexture2D(&d, nullptr, &stage))) return false;
        ctx.CopySubresourceRegion(stage.Get(), 0, 0, 0, 0, source, 0, color ? &region : nullptr);
        return true;
    }

    template<class ReadRows>
    bool Visit(const Pair& pair, std::size_t line, ReadRows readRows) {
        if (!stage || !line) return false;
        D3D11_MAPPED_SUBRESOURCE mapping{};
        // This explicit probe is excluded from every timing window.
        if (FAILED(ctx.Map(stage.Get(), 0, D3D11_MAP_READ, 0, &mapping))) return false;
        struct ScopedUnmap {
            ID3D11DeviceContext& context;
            ID3D11Texture2D* resource;
            ~ScopedUnmap() { context.Unmap(resource, 0); }
        } unmap{ctx, stage.Get()};
        if (!mapping.pData || line > mapping.RowPitch) return false;
        const std::size_t pitch = mapping.RowPitch;
        const auto size = (pair.height - 1) * pitch + line;
        return readRows(std::span(static_cast<const std::byte*>(mapping.pData), size), pitch);
    }

    bool Read(ID3D11Texture2D* source, const Pair& pair, unsigned bytes, std::vector<std::byte>& dst) {
        if (!Copy(source, pair)) return false;
        const std::size_t line = std::size_t(pair.width) * bytes;
        dst.resize(line * pair.height);
        return Visit(pair, line, [&](auto rows, std::size_t pitch) {
            for (unsigned row = 0; row < pair.height; ++row)
                std::memcpy(dst.data() + line * row, rows.data() + pitch * row, line);
            return true;
        });
    }
};

// CS can translate both comparisons and clears, including for private
// targets. Detect the clear convention on the actual scratch DSV, verify
// the reverse clear, then check the comparison against live EQUAL samples.
bool ReverseClear(Readback& reader, ID3D11Texture2D* z,
                  ID3D11DepthStencilView* view, bool& translated) {
    Pair pixel;
    pixel.width = pixel.height = 1;
    std::vector<std::byte> data;
    auto read = [&](float requested, float& actual) {
        reader.ctx.ClearDepthStencilView(view, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, requested, 0);
        if (!reader.Read(z, pixel, 8, data)) return false;
        std::memcpy(&actual, data.data(), 4);
        return true;
    };
    float observed{};
    if (!read(0, observed)) return false;
    translated = observed == 1;
    if (translated && !read(1, observed)) return false;
    return observed == 0;
}

struct Restore {
    ID3D11DeviceContext& ctx;
    const Bindings& live;
    ~Restore() {
        ID3D11RenderTargetView* views[8]{};
        for (unsigned i = 0; i < 8; ++i) views[i] = live.rt[i].Get();
        ctx.OMSetRenderTargets(views[0] ? 8u : 0u, views[0] ? views : nullptr, live.dsv.Get());
        ctx.OMSetDepthStencilState(live.dss.Get(), live.stencil);
        ctx.IASetIndexBuffer(live.ib.Get(), live.indexFormat, live.indexOffset);
    }
};

// An opaque MAIN draw can still blend slot 4 independently. A matching
// pair would then include the scene behind the shape in both images.
bool ReplacesDirect(const ComPtr<ID3D11BlendState>& blend) {
    if (!blend) return true;
    const auto replaces = [](const auto& d) {
        const auto& slot = d.RenderTarget[d.IndependentBlendEnable ? 4 : 0];
        return !d.AlphaToCoverageEnable && !slot.BlendEnable && (slot.RenderTargetWriteMask & 7) == 7;
    };
    ComPtr<ID3D11BlendState1> extended;
    const auto hr = blend.As(&extended);
    if (hr == E_NOINTERFACE) {
        D3D11_BLEND_DESC d{};
        blend->GetDesc(&d);
        return replaces(d);
    }
    if (FAILED(hr)) return false;
    D3D11_BLEND_DESC1 d{};
    extended->GetDesc1(&d);
    return replaces(d) && !d.RenderTarget[0].LogicOpEnable &&
           !d.RenderTarget[d.IndependentBlendEnable ? 4 : 0].LogicOpEnable;
}

// 2^15 is exactly representable with exponent 30 in all three channels.
// A shader with no SV_Target4 leaves the clear value behind. Decline a
// genuine collision as well, since a black write must remain measurable.
constexpr float missingDirect[]{32768.f, 32768.f, 32768.f, 0.f};

bool CheckDirect(Pair::Image& image) {
    if (image.specular.size() % 4 || image.rgba.size() != image.specular.size() * 2) return false;
    for (std::size_t i = 0; i < image.specular.size(); i += 4) {
        std::uint16_t red{};
        std::memcpy(&red, image.rgba.data() + i * 2, 2);
        auto* pixel = image.specular.data() + i;
        if (red == 0xfbff) {
            // The marker belongs to the diagnostic. Store black outside
            // the object before counting cross-draw differences.
            std::memset(pixel, 0, 4);
            continue;
        }
        std::uint32_t word{};
        std::memcpy(&word, pixel, 4);
        const auto valid = [](unsigned bits, unsigned shift) {
            return bits != (30u << shift) && bits < (31u << shift);
        };
        if (!valid(word & 2047u, 6) || !valid((word >> 11) & 2047u, 6) || !valid(word >> 22, 5)) return false;
    }
    return true;
}

unsigned Changes(const std::vector<std::byte>& a, const std::vector<std::byte>& b,
                 unsigned stride, unsigned offset, unsigned bytes) {
    if (a.size() != b.size() || !stride || offset + bytes > stride || a.size() % stride) return UINT_MAX;
    if (a == b) return 0;
    unsigned count = 0;
    for (std::size_t i = offset; i < a.size(); i += stride)
        count += std::memcmp(a.data() + i, b.data() + i, bytes) != 0;
    return count;
}
} // namespace

bool BeforeColor::Reserve(ID3D11DeviceContext& ctx, const Bindings& live) {
    ready = false;
    if (!live.outputs.Opaque() || !live.dsv || live.outputs.depth != DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
        live.outputs.format[0] != DXGI_FORMAT_R16G16B16A16_FLOAT ||
        std::uint64_t(live.outputs.width) * live.outputs.height > 10'000'000) return false;
    ComPtr<ID3D11Device> device;
    ctx.GetDevice(&device);
    if (!device) return false;
    for (unsigned i = 0; i < original.size(); ++i) {
        Surface target;
        auto* view = i == 8 ? static_cast<ID3D11View*>(live.dsv.Get()) : live.rt[i].Get();
        if (!view || !target.Prepare(*device.Get(), *view, live.outputs,
                                     i == 8 ? D3D11_BIND_DEPTH_STENCIL : D3D11_BIND_RENDER_TARGET, i != 8)) return false;
        original[i] = std::move(target.scratch);
    }
    return true;
}

void BeforeColor::Capture(ID3D11DeviceContext& ctx, const Bindings& live) noexcept {
    ready = false;
    if (!live.outputs.Opaque()) return;
    const auto& v = live.outputs.viewport;
    const D3D11_BOX region{0, 0, 0, UINT(std::ceil(v.Width)), UINT(std::ceil(v.Height)), 1};
    std::array<ComPtr<ID3D11Texture2D>, 9> source;
    for (unsigned i = 0; i < source.size(); ++i) {
        auto* view = i == 8 ? static_cast<ID3D11View*>(live.dsv.Get()) : live.rt[i].Get();
        if (!original[i] || !view) return;
        ComPtr<ID3D11Resource> resource;
        view->GetResource(&resource);
        if (!resource || FAILED(resource.As(&source[i]))) return;
        D3D11_TEXTURE2D_DESC src{}, dst{};
        original[i]->GetDesc(&dst);
        source[i]->GetDesc(&src);
        const bool depth = i == 8;
        if (src.Width != live.outputs.width || src.Height != live.outputs.height ||
            dst.Width != (depth ? src.Width : region.right) || dst.Height != (depth ? src.Height : region.bottom) ||
            src.Format != dst.Format || src.ArraySize != 1 || src.SampleDesc.Count != 1) return;
    }
    Restore guard{ctx, live};
    ctx.OMSetRenderTargets(0, nullptr, nullptr);
    for (unsigned i = 0; i < source.size(); ++i)
        ctx.CopySubresourceRegion(original[i].Get(), 0, 0, 0, 0, source[i].Get(), 0, i == 8 ? nullptr : &region);
    width = region.right;
    height = region.bottom;
    ready = true;
}

bool PairedDepth::Capture(ID3D11DeviceContext& ctx, const Bindings& live,
                          const Submission& native, const Submission& cut) {
    *this = {};
    const auto& o = live.outputs;
    const auto& v = o.viewport;
    if (!o.mainDepth || !o.singleSample || !live.dsv || !live.ds.DepthEnable || live.ds.StencilEnable ||
        live.ds.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ALL || o.depth != DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
        (live.ds.DepthFunc != D3D11_COMPARISON_LESS_EQUAL && live.ds.DepthFunc != D3D11_COMPARISON_GREATER_EQUAL) ||
        std::ranges::any_of(live.rt, [](const auto& t) { return t.Get() != nullptr; }) ||
        !(v.TopLeftX == 0 && v.TopLeftY == 0 && v.MinDepth == 0 && v.MaxDepth > 0 && v.MaxDepth <= 1 &&
          v.Width >= 1 && v.Width <= float(o.width) && v.Height >= 1 && v.Height <= float(o.height)) ||
        std::uint64_t(o.width) * o.height > 10'000'000 ||
        live.indexFormat != DXGI_FORMAT_R16_UINT || native.buffer != live.ib.Get() ||
        !native.buffer || !cut.buffer || !cut.count || cut.count > native.count) return false;
    ComPtr<ID3D11Device> device;
    ctx.GetDevice(&device);
    if (!device) return false;
    D3D11_DEPTH_STENCIL_VIEW_DESC d{};
    live.dsv->GetDesc(&d);
    if (d.Flags & D3D11_DSV_READ_ONLY_DEPTH) return false;
    d.Flags = 0;
    ComPtr<ID3D11DepthStencilView> target[2];
    for (unsigned i = 0; i < 2; ++i) {
        Surface s;
        if (!s.Prepare(*device.Get(), *live.dsv.Get(), o, D3D11_BIND_DEPTH_STENCIL, true) ||
            FAILED(device->CreateDepthStencilView(s.scratch.Get(), &d, &target[i]))) return false;
        surface[i] = std::move(s.scratch);
    }
    bool translated{};
    {
        Readback reader{*device.Get(), ctx};
        if (!ReverseClear(reader, surface[0].Get(), target[0].Get(), translated)) return false;
    }
    auto ds = live.ds;
    ds.DepthFunc = translated ? D3D11_COMPARISON_LESS_EQUAL : D3D11_COMPARISON_GREATER_EQUAL;
    ComPtr<ID3D11DepthStencilState> write;
    if (FAILED(device->CreateDepthStencilState(&ds, &write))) return false;
    Restore guard{ctx, live};
    for (unsigned i = 0; i < 2; ++i) {
        const auto& draw = i ? cut : native;
        ctx.ClearDepthStencilView(target[i].Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, translated ? 1.f : 0.f, 0);
        ctx.OMSetRenderTargets(0, nullptr, target[i].Get());
        ctx.OMSetDepthStencilState(write.Get(), 0);
        ctx.IASetIndexBuffer(draw.buffer, DXGI_FORMAT_R16_UINT, draw.offset);
        ctx.DrawIndexed(draw.count, draw.start, draw.base);
    }
    live.dsv->GetResource(&primary);
    viewport = v;
    return true;
}

bool PairedDepth::SameCoverage(ID3D11DeviceContext& ctx, bool exactDepth) const {
    if (!primary || !surface[0] || !surface[1]) return false;
    ComPtr<ID3D11Device> device;
    ctx.GetDevice(&device);
    if (!device) return false;
    Readback reader{*device.Get(), ctx};
    Pair size;
    std::vector<std::byte> depths[2];
    for (unsigned i = 0; i < 2; ++i) {
        D3D11_TEXTURE2D_DESC d{};
        surface[i]->GetDesc(&d);
        if (!d.Width || !d.Height || std::uint64_t(d.Width) * d.Height > 10'000'000 ||
            (i && (size.width != d.Width || size.height != d.Height))) return false;
        size.width = d.Width;
        size.height = d.Height;
        if (!reader.Read(surface[i].Get(), size, 8, depths[i])) return false;
    }
    return SameCoverage(depths[0], depths[1], exactDepth);
}

bool PairedDepth::Compatible(const Bindings& color) const {
    if (!primary || !surface[0] || !surface[1] || !color.dsv) return false;
    ComPtr<ID3D11Resource> main;
    color.dsv->GetResource(&main);
    const auto& v = color.outputs.viewport;
    return main.Get() == primary.Get() && v.TopLeftX == viewport.TopLeftX && v.TopLeftY == viewport.TopLeftY &&
           v.Width == viewport.Width && v.Height == viewport.Height &&
           v.MinDepth == viewport.MinDepth && v.MaxDepth == viewport.MaxDepth;
}

bool ReadCurrentDepth(ID3D11DeviceContext& ctx, const Bindings& live, active::DepthPyramid& pyramid) {
    pyramid = {};
    const auto& o = live.outputs;
    if (!o.Opaque() || !live.dsv || o.depth != DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
        std::uint64_t(o.width) * o.height > 10'000'000) return false;
    ComPtr<ID3D11Device> device;
    ctx.GetDevice(&device);
    Surface surface;
    D3D11_TEXTURE2D_DESC desc{};
    if (!device || !surface.GetSource(*live.dsv.Get(), o, desc)) return false;
    Pair area;
    area.width = UINT(std::ceil(o.viewport.Width));
    area.height = UINT(std::ceil(o.viewport.Height));
    Readback reader{*device.Get(), ctx};
    {
        Restore restore{ctx, live};
        ctx.OMSetRenderTargets(0, nullptr, nullptr);
        // Only the copy needs the live depth subresource unbound.
        if (!reader.Copy(surface.source.Get(), area)) return false;
    }
    // Reduce the viewport directly from the staging rows. The last
    // row ends at the last viewport sample, before any trailing padding.
    return reader.Visit(area, std::size_t(area.width) * 8, [&](auto rows, std::size_t pitch) {
        return pyramid.BuildPitched(rows, area.width, area.height, pitch);
    });
}

bool Compare(ID3D11DeviceContext& ctx, const Bindings& live, const Submission& a, const Submission& b, Pair& pair,
             const PairedDepth* prepared, LiveSurface* submitted, const BeforeColor* before, bool retainSpecular) {
    if (retainSpecular && (!prepared || !ReplacesDirect(live.blend))) return false;
    if (submitted && (!prepared || !before || !before->ready)) return false;
    const auto& o = live.outputs;
    if (prepared && !prepared->Compatible(live)) return false;
    if (!o.Opaque() || o.format[0] != DXGI_FORMAT_R16G16B16A16_FLOAT ||
        o.depth != DXGI_FORMAT_D32_FLOAT_S8X24_UINT || live.indexFormat != DXGI_FORMAT_R16_UINT ||
        o.compare != D3D11_COMPARISON_EQUAL || live.ds.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO ||
        live.ds.StencilEnable || !a.buffer || a.buffer != live.ib.Get() || !b.buffer ||
        !a.count || !b.count || b.count > a.count || std::uint64_t(o.width) * o.height > 10'000'000) return false;
    ComPtr<ID3D11Device> device;
    ctx.GetDevice(&device);
    if (!device) return false;
    pair = {};
    pair.width = UINT(std::ceil(o.viewport.Width));
    pair.height = UINT(std::ceil(o.viewport.Height));
    if (submitted && (before->width != pair.width || before->height != pair.height)) return false;
    const D3D11_BOX region{0, 0, 0, pair.width, pair.height, 1};
    // An isolated pair copies its private depth textures in full. Without
    // one, the source is live depth, so all nine targets must stay full size.
    const bool viewportOnly = prepared != nullptr;
    Surface surfaces[9];
    ComPtr<ID3D11RenderTargetView> views[8];
    ID3D11RenderTargetView* raw[8]{};
    for (unsigned i = 0; i < 8; ++i) {
        if (!live.rt[i] || !surfaces[i].Prepare(*device.Get(), *live.rt[i].Get(), o,
                                                 D3D11_BIND_RENDER_TARGET, viewportOnly)) return false;
        D3D11_RENDER_TARGET_VIEW_DESC d{};
        live.rt[i]->GetDesc(&d);
        if (FAILED(device->CreateRenderTargetView(surfaces[i].scratch.Get(), &d, &views[i]))) return false;
        raw[i] = views[i].Get();
    }
    auto& z = surfaces[8];
    if (!live.dsv || !z.Prepare(*device.Get(), *live.dsv.Get(), o, D3D11_BIND_DEPTH_STENCIL, viewportOnly)) return false;
    if (prepared) {
        D3D11_TEXTURE2D_DESC dst{};
        z.scratch->GetDesc(&dst);
        for (const auto& plane : prepared->surface) {
            D3D11_TEXTURE2D_DESC src{};
            plane->GetDesc(&src);
            if (src.Width != dst.Width || src.Height != dst.Height || src.Format != dst.Format ||
                src.ArraySize != 1 || src.MipLevels != 1 || src.SampleDesc.Count != 1) return false;
        }
    }
    ComPtr<ID3D11DepthStencilView> equal, independent;
    D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
    live.dsv->GetDesc(&desc);
    if (FAILED(device->CreateDepthStencilView(z.scratch.Get(), &desc, &equal))) return false;
    desc.Flags = 0;
    if (FAILED(device->CreateDepthStencilView(z.scratch.Get(), &desc, &independent))) return false;
    Readback reader{*device.Get(), ctx};
    if (!ReverseClear(reader, z.scratch.Get(), independent.Get(), pair.translated)) return false;
    ComPtr<ID3D11DepthStencilState> write;
    auto ds = live.ds;
    ds.DepthFunc = pair.translated ? D3D11_COMPARISON_LESS_EQUAL : D3D11_COMPARISON_GREATER_EQUAL;
    ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    if (FAILED(device->CreateDepthStencilState(&ds, &write))) return false;

    Restore guard{ctx, live};
    constexpr unsigned bytes[]{8, 4, 4, 4, 4, 4, 4, 2, 8};
    // FP16 -65504 in RGB makes coverage independent of the EQUAL depth test's
    // disabled writes. Lit black is still a covered pixel.
    constexpr float clear[]{-65504.f, -65504.f, -65504.f, -65504.f};
    std::vector<std::byte> prior[9], next;
    // Retain two existing reads only on explicit request. The other
    // candidate attachments can still share the scratch vector.
    auto plane = [&](unsigned slot, unsigned arm) -> std::vector<std::byte>& {
        if (!slot) return pair.images[arm].rgba;
        if (slot == 4 && retainSpecular) return pair.images[arm].specular;
        return arm ? next : prior[slot];
    };
    std::vector<std::byte> actual;
    std::vector<std::uint8_t> visible;
    if (submitted) {
        // Reuse the private clear's staging texture, then read both
        // full-size live depth snapshots consecutively.
        ctx.OMSetRenderTargets(0, nullptr, nullptr);
        if (!reader.Read(prepared->surface[1].Get(), pair, 8, actual) ||
            !reader.Read(z.source.Get(), pair, 8, next)) return false;
        visible.resize(next.size() / 8);
        if (!submitted->Classify(actual, next, visible) ||
            !reader.Read(before->original[8].Get(), pair, 8, actual) ||
            !submitted->UnchangedDepth(actual, next)) return false;
    }
    for (unsigned pass = 0; pass < 2; ++pass) {
        const Submission& draw = pass ? b : a;
        ctx.OMSetRenderTargets(0, nullptr, nullptr);
        ctx.ClearRenderTargetView(raw[0], clear);
        for (unsigned i = 1; i < 9; ++i) {
            if (i == 4 && retainSpecular) {
                ctx.ClearRenderTargetView(raw[i], missingDirect);
                continue;
            }
            auto* source = i == 8 && prepared ? prepared->surface[pass].Get() :
                           submitted ? before->original[i].Get() : surfaces[i].source.Get();
            ctx.CopySubresourceRegion(surfaces[i].scratch.Get(), 0, 0, 0, 0, source, 0, i == 8 ? nullptr : &region);
        }
        ctx.OMSetRenderTargets(8, raw, equal.Get());
        ctx.OMSetDepthStencilState(live.dss.Get(), live.stencil);
        ctx.IASetIndexBuffer(draw.buffer, DXGI_FORMAT_R16_UINT, draw.offset);
        ctx.DrawIndexed(draw.count, draw.start, draw.base);
        ctx.OMSetRenderTargets(0, nullptr, nullptr);
        for (unsigned i = 0; i < 9; ++i) {
            auto& dst = plane(i, pass);
            if (!reader.Read(surfaces[i].scratch.Get(), pair, bytes[i], dst)) return false;
            if (i == 4 && retainSpecular && !CheckDirect(pair.images[pass])) return false;
            if (prepared && i == 8) {
                auto& data = pair.images[pass].prepass;
                data.resize(dst.size() / 2);
                for (std::size_t k = 0; k < data.size(); k += 4)
                    std::memcpy(data.data() + k, dst.data() + k * 2, 4);
            }
            if (!pass) continue;
            if (submitted && i < 8) {
                std::span<const std::byte> inherited;
                if (!i) {
                    D3D11_BLEND_DESC blend = CD3D11_BLEND_DESC(D3D11_DEFAULT);
                    if (live.blend) live.blend->GetDesc(&blend);
                    submitted->writeMask = blend.RenderTarget[0].RenderTargetWriteMask;
                    // Target zero lives in pair.images, so next is free
                    // for the inherited alpha until we reach target one.
                    if (submitted->writeMask == 7) {
                        if (!reader.Read(before->original[0].Get(), pair, 8, next)) return false;
                        inherited = next;
                    }
                }
                if (!reader.Read(surfaces[i].source.Get(), pair, bytes[i], actual) ||
                    !submitted->Compare(i, bytes[i], visible, dst, actual, inherited)) return false;
            }
            if (i < 8)
                pair.changed[i] = Changes(plane(i, 0), dst, bytes[i], 0, bytes[i]);
            else {
                pair.depth = Changes(prior[i], dst, 8, 0, 4);
                // The other three bytes are padding, never stencil.
                pair.stencil = Changes(prior[i], dst, 8, 4, 1);
            }
        }
        ctx.ClearDepthStencilView(independent.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL,
                                  pair.translated ? 1.f : 0.f, 0);
        ctx.OMSetRenderTargets(8, raw, independent.Get());
        ctx.OMSetDepthStencilState(write.Get(), 0);
        ctx.DrawIndexed(draw.count, draw.start, draw.base);
        ctx.OMSetRenderTargets(0, nullptr, nullptr);
        if (!reader.Read(z.scratch.Get(), pair, 8, next)) return false;
        auto& depth = pair.images[pass].z;
        depth.resize(next.size() / 2);
        for (std::size_t i = 0; i < depth.size(); i += 4) {
            std::memcpy(depth.data() + i, next.data() + i * 2, 4);
            std::uint16_t red{};
            std::memcpy(&red, pair.images[pass].rgba.data() + i * 2, 2);
            if (!prepared && red != 0xfbff && std::memcmp(prior[8].data() + i * 2, depth.data() + i, 4))
                ++pair.surfaceMismatch[pass];
        }
        if (prepared) {
            auto& image = pair.images[pass];
            image.mismatch = Changes(image.prepass, image.z, 4, 0, 4);
            for (std::size_t i = 0; i < depth.size(); i += 4) {
                float z0{};
                std::uint16_t red{};
                std::memcpy(&z0, image.prepass.data() + i, 4);
                std::memcpy(&red, image.rgba.data() + i * 2, 2);
                if (!(z0 >= 0 && z0 <= 1)) return false;
                image.holes += z0 != 0 && red == 0xfbff;
                image.extra += z0 == 0 && red != 0xfbff;
            }
        }
    }
    pair.isolatedDepth = Changes(pair.images[0].z, pair.images[1].z, 4, 0, 4);
    // A removed face can change object-only depth strictly behind an
    // occluder. Never discount a change at or in front of the scene, even
    // at exactly equal depth. Coverage and all eight MRTs must also match.
    if (!prepared && pair.isolatedDepth) {
        for (std::size_t i = 0; i < pair.images[0].z.size(); i += 4) {
            float za{}, zb{}, scene{};
            std::memcpy(&za, pair.images[0].z.data() + i, 4);
            std::memcpy(&zb, pair.images[1].z.data() + i, 4);
            std::memcpy(&scene, prior[8].data() + i * 2, 4);
            if (za != zb && !(za >= 0 && zb >= 0 && za < scene && zb < scene && scene <= 1))
                ++pair.visibleDepth;
        }
    }
    return true;
}

bool Pair::Write(const std::filesystem::path& path) const {
    // ACG2 compares against live depth. ACG4 retains the ACG3 layout
    // and records the complete viewport transform in its depth terms.
    const bool prepared = !images[0].prepass.empty();
    if (prepared != !images[1].prepass.empty()) return false;
    // ACG5 appends one packed direct specular plane to each ACG4 image.
    const bool specular = HasSpecular();
    if (specular) {
        const auto area = std::uint64_t(width) * height;
        if (!prepared || !area || area > 10'000'000) return false;
        for (const auto& image : images)
            if (image.prepass.size() != area * 4 || image.rgba.size() != area * 8 ||
                image.z.size() != area * 4 || image.specular.size() != area * 4) return false;
    }
    const UINT version = specular ? 0x35474341u : (prepared ? 0x34474341u : 0x32474341u);
    std::array<UINT, 15> header{version, width, height};
    std::copy(changed.begin(), changed.end(), header.begin() + 3);
    header[11] = depth;
    header[12] = stencil;
    header[13] = isolatedDepth;
    header[14] = visibleDepth;
    auto temporary = path;
    temporary += L".tmp";
    if (std::filesystem::exists(path) || std::filesystem::exists(temporary)) return false;
    std::ofstream file(temporary, std::ios::binary);
    file.write(reinterpret_cast<const char*>(header.data()), sizeof(header));
    if (prepared) {
        const std::array<float, 2> projection{zScale, zOffset};
        file.write(reinterpret_cast<const char*>(projection.data()), sizeof(projection));
    }
    for (auto& image : images) {
        if (prepared) {
            const std::array<UINT, 3> counts{image.mismatch, image.holes, image.extra};
            file.write(reinterpret_cast<const char*>(counts.data()), sizeof(counts));
            file.write(reinterpret_cast<const char*>(image.prepass.data()), std::streamsize(image.prepass.size()));
        }
        file.write(reinterpret_cast<const char*>(image.rgba.data()), std::streamsize(image.rgba.size()));
        file.write(reinterpret_cast<const char*>(image.z.data()), std::streamsize(image.z.size()));
        if (specular)
            file.write(reinterpret_cast<const char*>(image.specular.data()), std::streamsize(image.specular.size()));
    }
    file.close();
    if (!file) return false;
    std::filesystem::rename(temporary, path);
    return true;
}
} // namespace snan::skse::activecell
