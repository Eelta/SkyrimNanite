#include "ActiveIndexCache.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <future>
#include <unordered_map>
#include <wrl/client.h>

namespace snan::skse::activecell {
namespace {
using Microsoft::WRL::ComPtr;
using Mesh = active::Mesh;
struct Key {
    ID3D11Buffer *vertex{}, *index{};
    bool hierarchy{}, fine{};
    bool operator==(const Key&) const = default;
};
struct Hash {
    std::size_t operator()(Key k) const {
        return std::hash<void*>{}(k.vertex) ^ std::rotl(std::hash<void*>{}(k.index), 17) ^
               unsigned(k.hierarchy) ^ (unsigned(k.fine) << 1);
    }
};
// Two placements sharing a native VB and IB can need different leaves.
// A full-size or empty cut must not evict the last submitted cut.
struct IndexPage {
    ComPtr<ID3D11Buffer> result;
    std::vector<std::uint8_t> visible;
    std::uint64_t used{};
    struct Selection {
        active::View view{};
        unsigned kept{}, outside{}, backface{};
        bool cones{}, expanded{};
    } selection;
};
struct Entry {
    Geometry geometry;
    ComPtr<ID3D11Buffer> vertex, index;
    std::vector<IndexPage> pages;
    std::uint64_t used{};
    unsigned native{}, bytes{}, allocated{};
    std::optional<Mesh> mesh;
    active::Cut cut;
};
struct Pending {
    Key key;
    std::uint64_t frame{};
    std::future<std::optional<Mesh>> build;
    unsigned vertices{}, indices{};
    bool cancelled{};
    std::unique_ptr<active::View> facingSeed;
};

bool ValidBuffer(ID3D11Buffer& buffer, ID3D11Device& device, unsigned bind, unsigned required, unsigned& size) {
    D3D11_BUFFER_DESC d{};
    buffer.GetDesc(&d);
    if ((d.BindFlags & bind) == 0 || (d.Usage != D3D11_USAGE_IMMUTABLE && d.Usage != D3D11_USAGE_DEFAULT) ||
        d.CPUAccessFlags || d.ByteWidth < required || d.ByteWidth > 4u * 1024 * 1024) return false;
    ComPtr<ID3D11Device> owner;
    buffer.GetDevice(&owner);
    size = d.ByteWidth;
    return owner.Get() == &device;
}

bool CreateStage(ID3D11Device& device, unsigned bytes, ComPtr<ID3D11Buffer>& buffer) {
    D3D11_BUFFER_DESC d{};
    if (buffer) {
        buffer->GetDesc(&d);
        if (d.ByteWidth >= bytes) return true;
    }
    d.ByteWidth = std::bit_ceil(bytes);
    d.Usage = D3D11_USAGE_STAGING;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    return SUCCEEDED(device.CreateBuffer(&d, nullptr, buffer.ReleaseAndGetAddressOf()));
}
unsigned Capacity(ID3D11Buffer* b) {
    if (!b) return 0;
    D3D11_BUFFER_DESC d{};
    b->GetDesc(&d);
    return d.ByteWidth;
}
struct Read {
    ID3D11DeviceContext& ctx;
    ID3D11Buffer* buffer;
    D3D11_MAPPED_SUBRESOURCE data{};
    HRESULT status;
    Read(ID3D11DeviceContext& c, ID3D11Buffer* b) : ctx(c), buffer(b),
        status(ctx.Map(b, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &data)) {}
    ~Read() { if (SUCCEEDED(status)) ctx.Unmap(buffer, 0); }
    std::vector<std::byte> Copy(unsigned length) const {
        auto* p = static_cast<const std::byte*>(data.pData);
        return {p, p + length};
    }
};
} // namespace

struct IndexCache::Data {
    Limits limits;
    Mode mode;
    const Builder builder;
    std::optional<active::Point> contourEye;
    Stats stats;
    ID3D11DeviceContext* ctx{};
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11Buffer> vertexStage, indexStage;
    std::uint64_t frame{};
    std::unordered_map<Key, Entry, Hash> entries;
    std::optional<Pending> pending;
    std::vector<std::uint16_t> scratch;

    Data(Limits l, Mode m, Builder b) : limits(l), mode(m), builder(b ? b : active::Build) {}

    // A nonempty cut has to keep at least one triangle. No result
    // buffer can be useful for smaller meshes under this policy.
    bool NeedsPages(const Geometry& g) const noexcept {
        return mode == Mode::Cuts || mode == Mode::Contour || mode == Mode::Facing ||
               (mode == Mode::LargeCuts && g.triangles > minTrianglesSaved);
    }

    void Start(const Geometry& g, const active::View& view) {
        if (pending) return;
        if (entries.size() >= limits.entries) { ++stats.overflow; return; }
        unsigned vb{}, ib{};
        const auto vertices = g.vertices * g.stride, indices = g.triangles * 6;
        if (!ValidBuffer(*g.vertex, *device.Get(), D3D11_BIND_VERTEX_BUFFER, vertices, vb) ||
            !ValidBuffer(*g.index, *device.Get(), D3D11_BIND_INDEX_BUFFER, indices, ib)) {
            ++stats.failed;
            return;
        }
        if (vb + ib > limits.nativeBytes - stats.nativeBytes ||
            (NeedsPages(g) && indices > limits.indexBytes - stats.indexBytes)) {
            ++stats.overflow;
            return;
        }
        const bool ready = CreateStage(*device.Get(), vertices, vertexStage) &&
                           CreateStage(*device.Get(), indices, indexStage);
        stats.stagingBytes = Capacity(vertexStage.Get()) + Capacity(indexStage.Get());
        if (!ready) { ++stats.failed; return; }
        const Key key{g.vertex, g.index, g.hierarchy, g.fine};
        auto seed = mode == Mode::Facing ? std::make_unique<active::View>(view) : nullptr;
        auto& e = entries[key];
        e.geometry = g;
        e.vertex = g.vertex;
        e.index = g.index;
        e.used = frame;
        e.native = vb + ib;
        stats.nativeBytes += e.native;
        ++stats.entries;
        ++stats.submitted;
        D3D11_BOX box{0, 0, 0, vertices, 1, 1};
        ctx->CopySubresourceRegion(vertexStage.Get(), 0, 0, 0, 0, g.vertex, 0, &box);
        box.right = indices;
        ctx->CopySubresourceRegion(indexStage.Get(), 0, 0, 0, 0, g.index, 0, &box);
        pending.emplace();
        pending->key = key;
        pending->frame = frame;
        pending->facingSeed = std::move(seed);
        pending->vertices = vertices;
        pending->indices = indices;
    }

    static std::size_t PageTags(const Mesh& mesh) {
        return mesh.clusters.size() + sizeof(IndexPage::Selection);
    }

    // Called on the render thread before emitting indices or allocating
    // a buffer. No other entry can take this space before AddPage.
    bool CheckSpace(const Mesh& mesh, std::size_t bytes, bool page) {
        if (page) bytes += PageTags(mesh);
        if (bytes > limits.meshBytes - stats.meshBytes ||
            (page && mesh.original * 2 > limits.indexBytes - stats.indexBytes)) {
            ++stats.overflow;
            return false;
        }
        return true;
    }

    bool AddPage(Entry& e, const Mesh& mesh) {
        const auto indexBytes = mesh.original * 2;
        const auto tags = unsigned(PageTags(mesh));
        D3D11_BUFFER_DESC d{};
        d.ByteWidth = indexBytes;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_INDEX_BUFFER;
        IndexPage page;
        if (FAILED(device->CreateBuffer(&d, nullptr, &page.result))) { ++stats.failed; return false; }
        // Selection is stored inline. Only the per-leaf flags belong in
        // this allocation, otherwise each page reserves it a second time.
        page.visible.reserve(mesh.clusters.size());
        e.pages.push_back(std::move(page));
        e.allocated += indexBytes;
        e.bytes += tags;
        stats.indexBytes += indexBytes;
        stats.meshBytes += tags;
        return true;
    }

    void Publish(Entry& e, Mesh&& mesh) {
        const auto bytes = mesh.Bytes() + mesh.clusters.size() + mesh.groups.size();
        const bool pages = NeedsPages(e.geometry);
        if (!CheckSpace(mesh, bytes, pages)) return;
        if (pages && !AddPage(e, mesh)) return;
        e.bytes += unsigned(bytes);
        stats.meshBytes += unsigned(bytes);
        e.mesh.emplace(std::move(mesh));
        // Publication is the first opportunity to use a completed job.
        // Even a zero-frame retention policy allows this frame's draws.
        e.used = frame;
        ++stats.completed;
    }

    IndexPage* ReuseSelection(Entry& entry, const Mesh& mesh, const active::View& view, bool cones) {
        // A static pose often repeats with a different jitter. Reuse a
        // page only when every input to the geometric tests is identical
        // or every omitted cluster passes the current tests again.
        for (auto& p : entry.pages) {
            auto& s = p.selection;
            // A larger moving cut cannot become a permanent static hit.
            if (s.expanded && (p.used != frame || s.view != view)) continue;
            if (!s.kept || s.cones != cones || s.view.eye != view.eye || s.view.forward != view.forward ||
                s.view.pad != view.pad || p.visible.size() != mesh.leaves) continue;
            if (s.view == view) {
                ++stats.identical;
            } else {
                const auto hidden = active::RecheckOmissions(mesh, view, cones, p.visible, s.kept);
                if (!hidden) continue;
                s.view = view;
                s.outside = hidden->outside;
                s.backface = hidden->backface;
                ++stats.rechecked;
            }
            auto& cut = entry.cut;
            cut.changed = cut.visible != p.visible;
            if (cut.changed) cut.visible = p.visible;
            cut.count = s.kept;
            cut.outside = s.outside;
            cut.backface = s.backface;
            cut.selected = mesh.leaves - s.outside - s.backface;
            cut.simplified = cut.occluded = 0;
            p.used = frame;
            ++stats.reused;
            return &p;
        }
        return nullptr;
    }

    IndexPage* SelectPage(Entry& entry, const Mesh& mesh, active::Cut& cut,
                          const active::View* current, bool cones) {
        auto* page = &entry.pages.front();
        for (auto& p : entry.pages) {
            if (p.visible == cut.visible) {
                ++stats.reused;
                p.used = frame;
                return &p;
            }
            if (p.used < page->used) page = &p;
        }
        const auto bytes = cut.count * 2;
        if (bytes > limits.perFrame - stats.uploaded || bytes > mesh.original * 2) {
            ++stats.overflow;
            return nullptr;
        }
        // Only consider an unambiguous, single prior placement. Keep
        // normal budget rejection and all exact page hits ahead of this.
        if (current && mode == Mode::Cuts && entry.pages.size() == 1 && frame && page->used == frame - 1) {
            const auto& s = page->selection;
            if (s.kept > cut.count && s.cones == cones && (s.view.eye != current->eye || s.view.forward != current->forward)) {
                if (auto hidden = active::ReuseLargerCut(mesh, *current, cones, cut, page->visible, s.kept)) {
                    cut.visible = page->visible;
                    cut.count = s.kept;
                    cut.outside = hidden->outside;
                    cut.backface = hidden->backface;
                    cut.selected = mesh.leaves - cut.outside - cut.backface;
                    page->used = frame;
                    ++stats.reused;
                    return page;
                }
            }
        }
        // All pages used this frame must survive subsequent placements.
        // Check the remaining budget before writing indices. Wait for
        // successful emission before creating another buffer.
        const bool additional = !page->visible.empty() && page->used == frame;
        if (additional) {
            if (entry.pages.size() >= 16) { ++stats.overflow; ++stats.pageLimit; return nullptr; }
            if (!CheckSpace(mesh, 0, true)) return nullptr;
        }
        scratch.resize(cut.count);
        if (!active::Emit(mesh, cut, scratch)) return nullptr;
        if (additional) {
            if (!AddPage(entry, mesh)) return nullptr;
            page = &entry.pages.back();
        }
        const D3D11_BOX box{0, 0, 0, bytes, 1, 1};
        ctx->UpdateSubresource(page->result.Get(), 0, &box, scratch.data(), 0, 0);
        page->selection = {};
        page->visible = cut.visible;
        page->used = frame;
        stats.uploaded += bytes;
        ++stats.uploads;
        return page;
    }

    void DiscardCancelled() noexcept {
        if (!pending || !pending->cancelled) return;
        auto& job = pending->build;
        if (!job.valid() || job.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
            pending.reset();
    }

    void Poll() {
        DiscardCancelled();
        if (!pending || pending->cancelled) return;
        auto& p = *pending;
        if (p.build.valid()) {
            if (p.build.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
            auto mesh = p.build.get();
            auto found = entries.find(p.key);
            if (mesh && found != entries.end()) Publish(found->second, std::move(*mesh));
            else ++stats.failed;
            pending.reset();
            return;
        }
        if (frame <= p.frame) return;
        if (frame - p.frame > 180) { ++stats.failed; pending.reset(); return; }
        Read vb(*ctx, vertexStage.Get()), ib(*ctx, indexStage.Get());
        if (vb.status == DXGI_ERROR_WAS_STILL_DRAWING || ib.status == DXGI_ERROR_WAS_STILL_DRAWING) return;
        auto it = entries.find(p.key);
        if (FAILED(vb.status) || FAILED(ib.status) || it == entries.end()) {
            ++stats.failed;
            pending.reset();
            return;
        }
        const auto& g = it->second.geometry;
        p.build = std::async(std::launch::async, [v = vb.Copy(p.vertices), i = ib.Copy(p.indices),
                                                 stride = g.stride, uv = g.uv, normal = g.normal,
                                                 hierarchy = g.hierarchy, fine = g.fine, build = builder,
                                                 eye = contourEye, seed = std::move(p.facingSeed)] {
            const active::Source source{v, i, stride, uv, normal, fine, eye};
            return seed ? active::BuildFacing(source, *seed) : build(source, hierarchy);
        });
    }

    void Evict() {
        // Bound release work even when many objects leave the grid together.
        unsigned released = 0;
        for (auto it = entries.begin(); it != entries.end() && released < 4;) {
            const auto& e = it->second;
            if ((pending && pending->key == it->first) || frame - e.used <= limits.keepFrames) { ++it; continue; }
            stats.nativeBytes -= e.native;
            stats.indexBytes -= e.allocated;
            stats.meshBytes -= e.bytes;
            --stats.entries;
            ++stats.evicted;
            ++released;
            it = entries.erase(it);
        }
    }
};

IndexCache::IndexCache() : IndexCache(Limits{}) {}
IndexCache::IndexCache(Limits limits, Mode mode, Builder build) :
    data_(std::make_unique<Data>(limits, mode, build)) {}
IndexCache::~IndexCache() = default;

void IndexCache::Reset() noexcept {
    auto& d = *data_;
    if (d.ctx) ++d.stats.resets;
    if (d.pending) {
        // The worker owns only byte vectors. Drop even the lookup addresses
        // before releasing the entries' strong COM references.
        d.pending->cancelled = true;
        d.pending->key = {};
        d.DiscardCancelled();
    }
    d.contourEye.reset();
    d.ctx = nullptr;
    d.device.Reset();
    d.entries.clear();
    d.vertexStage.Reset();
    d.indexStage.Reset();
    d.stats.entries = d.stats.stagingBytes = d.stats.uploaded = 0;
    d.stats.nativeBytes = d.stats.indexBytes = d.stats.meshBytes = 0;
}

void IndexCache::Restart(Mode mode) noexcept {
    Reset();
    data_->mode = mode;
    data_->frame = 0;
    data_->stats = {};
}

bool IndexCache::Released() noexcept {
    data_->DiscardCancelled();
    return !data_->ctx && !data_->pending;
}

void IndexCache::Begin(ID3D11DeviceContext& ctx, std::uint64_t frame) {
    auto& d = *data_;
    if (d.ctx != &ctx || d.frame > frame) Reset();
    if (!d.device) {
        if (ctx.GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return;
        ctx.GetDevice(&d.device);
        if (!d.device) return;
        d.ctx = &ctx;
    }
    if (d.frame != frame) d.stats.uploaded = 0;
    d.frame = frame;
    try { d.Poll(); }
    catch (...) {
        ++d.stats.failed;
        d.pending.reset();
    }
    d.Evict();
}

IndexCache::Forecast IndexCache::Predict(ID3D11Buffer* vertex, ID3D11Buffer* index, bool fine,
                                          const active::View* estimate, bool cones) {
    auto& d = *data_;
    if (!vertex || !index || !d.ctx || d.mode == Mode::Facing) return Forecast::Busy;
    auto it = d.entries.find({vertex, index, false, fine});
    if (it == d.entries.end()) return d.pending ? Forecast::Busy : Forecast::Inspect;
    auto& e = it->second;
    const bool pages = d.NeedsPages(e.geometry);
    if (!e.mesh || (pages && e.pages.empty())) return Forecast::Busy;
    if (!estimate) return Forecast::Inspect;
    e.used = d.frame;
    if (!pages)
        return active::AnyLeafVisible(*e.mesh, *estimate, cones) ? Forecast::Full : Forecast::Inspect;
    // Counting hidden indices slowed the large mesh in the CPU replay.
    // Keep the first-hidden-leaf shortcut above the tested range.
    const bool filtered = d.mode == Mode::LargeCuts && e.geometry.triangles <= 4 * minTrianglesSaved;
    const bool keep = filtered ? active::BelowCutThreshold(*e.mesh, *estimate, cones, 3 * minTrianglesSaved) :
                                 active::AllLeavesVisible(*e.mesh, *estimate, cones);
    return keep ? Forecast::Full : Forecast::Inspect;
}

Ready IndexCache::Prepare(const Geometry& g, const active::View& view, active::Policy policy, bool includeFull) {
    auto& d = *data_;
    if (!d.ctx || !g.vertex || !g.index || g.vertex == g.index || !g.vertices || g.vertices > UINT16_MAX ||
        !g.triangles || g.triangles > UINT16_MAX || g.stride < 16 || g.stride > 60 || g.stride % 4) return {};
    if (d.mode == Mode::Contour) {
        // Never seed, reuse or export a camera-specific simplification
        // through continuous rendering, a measured arm or an exact cut.
        if (!includeFull || !g.hierarchy || g.fine || policy.currentDepth ||
            !(policy.maxPixels > 0 && std::isfinite(policy.maxPixels)) ||
            !std::ranges::all_of(view.eye, [](float x) { return std::abs(x) < 1e7f; }) ||
            (d.contourEye && *d.contourEye != view.eye)) return {};
        d.contourEye = view.eye;
    } else if (d.mode == Mode::Facing) {
        // No exposure to automatic rendering, whole-draw rejection or
        // timing. The full private result is required for comparison.
        if (!includeFull || g.hierarchy || g.fine || policy.currentDepth || !policy.frustum ||
            !policy.cones || policy.maxPixels != 0 || !active::ReversedProjection(view)) return {};
    } else if (d.mode != Mode::Cuts &&
               (includeFull || g.hierarchy || !policy.frustum || policy.currentDepth || policy.maxPixels != 0)) return {};
    const Key key{g.vertex, g.index, g.hierarchy, g.fine};
    auto it = d.entries.find(key);
    if (it == d.entries.end()) {
        d.Start(g, view);
        ++d.stats.waiting;
        return {};
    }
    auto& e = it->second;
    if (e.geometry != g) return {};
    const bool pages = d.NeedsPages(g);
    // Pending jobs are protected by Evict. After a failure the original
    // request ages out even when every frame asks for this geometry.
    if (!e.mesh || (pages && e.pages.empty())) { ++d.stats.waiting; return {}; }
    e.used = d.frame;
    const auto& mesh = *e.mesh;
    auto& cut = e.cut;
    const bool exact = !includeFull && !g.hierarchy && !policy.currentDepth && policy.frustum &&
                       policy.maxPixels == 0 && mesh.leaves && mesh.leaves == mesh.clusters.size() &&
                       view.projection > 0 && view.pad > 0;
    if (exact && pages)
        if (auto* page = d.ReuseSelection(e, mesh, view, policy.cones))
            return {page->result.Get(), cut.count, mesh.leaves, unsigned(mesh.groups.size()),
                    cut.selected, cut.outside, cut.backface};
    const bool valid = active::Select(mesh, view, policy, cut);
    if (!valid && !includeFull && !cut.count && !g.hierarchy && !policy.currentDepth &&
        policy.frustum && policy.maxPixels == 0 && mesh.leaves && mesh.leaves == mesh.clusters.size() &&
        cut.outside + cut.backface == mesh.leaves && !cut.selected && !cut.occluded && !cut.simplified) {
        auto finite = [](const auto& row) {
            return std::ranges::all_of(row, [](float v) { return std::isfinite(v); });
        };
        if (finite(view.eye) && finite(view.forward) && finite(view.z) && std::ranges::all_of(view.sides, finite) &&
            view.width > 0 && view.height > 0 && view.pad > 0 && std::isfinite(view.projection) &&
            std::isfinite(view.altitudeScale) && std::isfinite(view.pad))
            return {nullptr, 0, mesh.leaves, unsigned(mesh.groups.size()), 0, cut.outside, cut.backface, 0, 0, true};
    }
    if (!valid) return {};
    // Only the exact empty-cut path above can skip a draw. Reject small
    // partial reductions before emitting, binding or uploading indices.
    if (!pages || (!includeFull && cut.count == mesh.original) ||
        (d.mode == Mode::LargeCuts && mesh.original - cut.count < 3 * minTrianglesSaved))
        return {.full = true};
    const auto fresh = cut.count;
    auto* page = d.SelectPage(e, mesh, cut, exact ? &view : nullptr, policy.cones);
    if (!page) return {};
    if (exact)
        page->selection = {view, cut.count, cut.outside, cut.backface, policy.cones, cut.count != fresh};
    else
        page->selection = {};
    return {page->result.Get(), cut.count, unsigned(mesh.clusters.size()), unsigned(mesh.groups.size()),
            cut.selected, cut.outside, cut.backface, cut.simplified, cut.occluded, false, false, mesh.lockedVertices};
}

std::span<const std::uint16_t> IndexCache::Omitted(const Geometry& g, const Ready& ready) {
    auto& d = *data_;
    if (d.mode == Mode::Facing || g.hierarchy || ready.full || ready.simplified || ready.occluded ||
        (ready.empty ? (ready.index || ready.count) : !ready)) return {};
    const auto it = d.entries.find({g.vertex, g.index, false, g.fine});
    if (it == d.entries.end() || it->second.geometry != g || !it->second.mesh) return {};
    const auto& e = it->second;
    const auto& mesh = *e.mesh;
    const auto& cut = e.cut;
    if (e.used != d.frame || !mesh.leaves || mesh.leaves != mesh.clusters.size() ||
        mesh.leaves != ready.clusters || mesh.leaves != cut.visible.size() ||
        mesh.original != mesh.indices.size() || mesh.original != g.triangles * 3 ||
        cut.count != ready.count || cut.count >= mesh.original || cut.count % 3 ||
        cut.outside != ready.outside || cut.backface != ready.backface || cut.selected != ready.selected ||
        cut.outside + cut.backface + cut.selected != mesh.leaves || cut.simplified || cut.occluded) return {};
    if (ready.empty) {
        if (cut.selected) return {};
    } else if (std::ranges::none_of(e.pages, [&](const IndexPage& page) {
        return page.result.Get() == ready.index && page.visible == cut.visible;
    })) return {};

    d.scratch.resize(mesh.original - cut.count);
    if (!active::EmitOmitted(mesh, cut, d.scratch)) return {};
    return d.scratch;
}

bool IndexCache::Resident(const Geometry& g) const {
    const auto& entries = data_->entries;
    auto it = entries.find({g.vertex, g.index, g.hierarchy, g.fine});
    return it != entries.end() && it->second.geometry == g && it->second.mesh &&
           (!data_->NeedsPages(g) || !it->second.pages.empty());
}

const IndexCache::Stats& IndexCache::Counters() const noexcept { return data_->stats; }
} // namespace snan::skse::activecell
