#include "PCH.h"
#include "ActiveCellExperiment.h"
#include "ActiveCellBindings.h"
#include "ActiveCellCensus.h"
#include "ActiveCellCoverage.h"
#include "ActiveCellControl.h"
#include "ActiveCellIdentity.h"
#include "ActiveCellSource.h"
#include "ActiveIndexCache.h"
#include "ActiveTrial.h"
#include "autocook/AutoCook.h"

#include <RE/N/NiSkinPartition.h>
#include <bit>
#include <chrono>
#include <format>
#include <fstream>
#include <unordered_map>

namespace snan::skse::activecell::experiment {
namespace {
template<class T> std::uintptr_t Key(T* value) noexcept {
    return reinterpret_cast<std::uintptr_t>(value);
}

struct Measure {
    using Clock = std::chrono::steady_clock;
    double* ms;
    Clock::time_point start;
    Measure(double& target, bool enabled) noexcept :
        ms(enabled ? &target : nullptr), start(enabled ? Clock::now() : Clock::time_point{}) {}
    ~Measure() {
        if (ms) *ms += std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    }
};

struct Run {
    static IndexCache::Mode CacheMode(Plan p) noexcept {
        if (p.WholeOnly()) return IndexCache::Mode::WholeDraws;
        if (p.LargeCuts()) return IndexCache::Mode::LargeCuts;
        return IndexCache::Mode::Cuts;
    }
    Run(Plan p, IndexCache& shared) : plan(p), cache(shared) { cache.Restart(CacheMode(p)); }
    ~Run() { cache.Reset(); }
    const Plan plan;
    Trial timer;
    Counts counts;
    LiveTotals totals;
    bool Continuous() const noexcept { return plan.id == 0; }

    OwnerIndex owners;
    Filter filter;
    FrameOutputs outputs;
    IndexCache& cache;
    std::unique_ptr<CoverageAudit> verifier;
    SurveyProjection projection;
    std::uint64_t auditFirst{}, auditLimit{};
    unsigned nextSeries{};
    const wchar_t* QueryFile() const noexcept { return plan.Survey() ? L"visibility.csv" : L"coverage.csv"; }
    std::unordered_map<std::uintptr_t, Stability> history;
    ID3D11DeviceContext* immediate{};
    std::uint64_t frame{}, epoch{};
    std::array<float, 6> lastCamera{};
    float width{}, height{};
    bool moving{};
    unsigned controls{};

    std::filesystem::path Path(const wchar_t* ext) const {
        return autocook::UserFolder() / std::format(L"ActiveCell-{}.{}", plan.id, ext);
    }

    bool Marker(const wchar_t* ext) const {
        auto path = Path(ext);
        if (std::filesystem::exists(path)) return false;
        std::ofstream status(path);
        status << plan.id << '\n';
        status.close();
        return bool(status);
    }

    void Report() noexcept {
        const auto& t = totals;
        if (!t.frames) return;
        try {
            spdlog::info("[ActiveLive] end={} world={:08X} cell={},{} frames={} incomplete={} changes={} builds={} "
                         "active={} replaced={} saved={} tris={} cut={} radii={},{},{} refreshed={} detached={} "
                         "rejected={} mismatch={} overflow={} invalidated={} twoK={} fourK={} uploaded={} "
                         "native={} index={} staging={} cpu={}",
                         frame, plan.world, counts.cellX, counts.cellY, t.frames, t.incomplete, t.changed, t.rebuilt,
                         t.active, t.replaced, t.saved, t.original, t.cut, t.rings[0], t.rings[1], t.rings[2],
                         t.refreshed, t.detached, t.rejected, t.mismatched, t.overflow, t.invalidated, t.twoK,
                         t.fourK, t.uploaded, t.maxNative, t.maxIndex, t.maxStage, t.maxMesh);
        } catch (...) {}
        totals = {};
    }

    void BeginArm(RE::TESWorldSpace& world, RE::GridCellArray& grid, std::uint64_t now) {
        frame = now;
        counts = {};
        controls = 0;
        if (verifier) verifier->Poll();
        const auto active = Continuous() || timer.Begin(now);
        if (!Continuous() && !timer.Running()) return;
        const Measure measure{counts.gridMs, !Continuous()};
        moving = false;
        if (auto* eye = RE::Main::WorldRootCamera()) {
            const auto& p = eye->world.translate;
            counts.cameraX = p.x;
            counts.cameraY = p.y;
            counts.cameraZ = p.z;
            const auto& r = eye->world.rotate.entry;
            // NiCamera's basis columns are direction, up and right.
            counts.forwardX = r[0][0];
            counts.forwardY = r[1][0];
            counts.forwardZ = r[2][0];
            const std::array camera{p.x, p.y, p.z, r[0][0], r[1][0], r[2][0]};
            if (lastCamera != camera) {
                ++filter.pose;
                moving = true;
                lastCamera = camera;
            }
        }
        counts.generation = Generation();
        if (epoch != counts.generation) {
            counts.generationChanges = epoch != 0;
            history.clear();
            filter.native.Reset();
            cache.Reset();
            width = height = 0;
            epoch = counts.generation;
        }
        // Include source discovery, validation, copy and upload time only
        // in the active arm. Both arms pay for the same timing queries.
        if (!census::GridSnapshot(owners, world, grid, plan, counts, active) || epoch != Generation()) {
            owners.Invalidate();
            counts.skipped = active;
            return;
        }
        if (!active) return;
        if (counts.rebuilds) {
            filter.native.Reset();
            history.clear();
        }
        cache.Begin(*immediate, frame);
        prior = cache.Counters();
        filter.frame = frame;
        filter.movingFrame = moving && plan.DeferFull() ? frame : 0;
        filter.deferred = filter.bypassed = 0;
        evaluating = &filter;
    }

    void FinishArm() noexcept {
        if (!Continuous() && !timer.Running()) return;
        // The warm cache persists across randomized blocks. Include its
        // residency in both arms, but only charge newly uploaded bytes.
        const auto& q = cache.Counters();
        counts.indexBytes = q.indexBytes;
        counts.nativeBytes = q.nativeBytes;
        counts.stageBytes = q.stagingBytes;
        counts.workingBytes = q.meshBytes;
        if (evaluating) {
            counts.uploaded = q.uploaded;
            counts.retained = unsigned(q.reused - prior.reused);
            counts.identical = unsigned(q.identical - prior.identical);
            counts.rechecked = unsigned(q.rechecked - prior.rechecked);
            counts.pageLimit = unsigned(q.pageLimit - prior.pageLimit);
            counts.overflow += unsigned(q.overflow - priorOverflow);
            priorOverflow = q.overflow;
            counts.invalidated += counts.generation != Generation();
            counts.bypassed = filter.bypassed;
            counts.deferred = filter.deferred;
            evaluating = nullptr;
            counts.outputHits = outputs.hits;
            outputs.Clear();
        }
        if (Continuous()) {
            totals.Add(counts);
            if (totals.frames >= 600) Report();
        } else timer.End(counts);
    }

    std::uint64_t priorOverflow{};
    IndexCache::Stats prior;
    bool Draw(ID3D11DeviceContext& ctx, Scope& draw, unsigned count, unsigned start, int base);
};

// Destroying the last std::async future can wait for the build. Keep
// the cancelled CPU task in one render-thread slot across runs and let
// new draws stay native until it finishes. Release GPU resources at once.
struct Sessions {
    std::optional<IndexCache> cache;
    std::unique_ptr<Run> current;

    std::unique_ptr<Run> Open(Plan p) {
        if (current) return {};
        if (!cache) cache.emplace();
        return std::make_unique<Run>(p, *cache);
    }

    void Reclaim() noexcept {
        if (!current && cache && cache->Released()) cache.reset();
    }
};
thread_local Sessions runs;
thread_local unsigned completed{};

bool Run::Draw(ID3D11DeviceContext& ctx, Scope& draw, unsigned count, unsigned start, int base) {
    if (immediate != &ctx || !draw.pass || !draw.pass->geometry ||
        ++draw.calls != 1 || Generation() != epoch) return false;
    auto* shape = draw.pass->geometry;
    const Measure measure{counts.drawMs, !Continuous()};
    ++counts.inspected;
    const bool survey = plan.Survey();
    if (survey && !verifier) return false;
    const auto* value = owners.lookup.Find(Key(shape->GetUserData()));
    if (value) draw.owner = census::CheckStatic(*draw.pass, *value);
    if (!value || !draw.owner.eligible) {
        if (!survey) filter.native.SkipUntilChange(Key(shape), draw.technique);
        return false;
    }
    ++counts.candidates;
    const auto* rd = shape->GetGeometryRuntimeData().rendererData;
    if (!rd || !rd->vertexBuffer || !rd->indexBuffer) return false;
    const bool fine = (plan.mask & 8) != 0;
    const active::Policy policy{true, (plan.mask & 2) != 0, 0};
    // The engine addresses below are lookup keys only. Avoid any D3D
    // getters if another readback is in flight, or a moving view is
    // predicted to keep the complete native mesh. Forecasts never bind
    // buffers. Only the checked live bindings below can be submitted.
    active::View view;
    // With no partial rerenders a single visible leaf is enough to keep
    // the original. Untimed filtered audits additionally keep up to
    // four unmodified draws per frame as independent positive controls.
    const bool controlsEnabled = verifier && plan.SampleUnchanged();
    const bool control = controlsEnabled && frame >= auditFirst && controls < 4 &&
                         (counts.candidates & 7) == ((frame - auditFirst) / 6 & 7);
    const bool belowThreshold = plan.LargeCuts() && count <= 3 * IndexCache::minTrianglesSaved;
    const bool predict = !survey && !control && (moving || plan.WholeOnly() || belowThreshold);
    const auto* estimate = predict && EstimateView(view, draw, width, height) ? &view : nullptr;
    // Survey every stable qualifying native draw, including unknown meshes.
    // Never read, cluster or upload geometry just to measure passing samples.
    const auto forecast = survey ? IndexCache::Forecast::Inspect :
        cache.Predict(reinterpret_cast<ID3D11Buffer*>(rd->vertexBuffer),
                      reinterpret_cast<ID3D11Buffer*>(rd->indexBuffer), fine, estimate, policy.cones);
    if (forecast != IndexCache::Forecast::Inspect) {
        counts.busy += forecast == IndexCache::Forecast::Busy;
        if (forecast == IndexCache::Forecast::Full) {
            ++counts.predictedFull;
            if (!controlsEnabled)
                filter.native.SkipUntilChange(Key(shape), draw.technique, filter.pose, filter.movingFrame);
        }
        return false;
    }
    Bindings b;
    Geometry geometry;
    if (!ValidateOpaque(b, geometry, view, ctx, draw, count, start, base, outputs, survey ? &projection : nullptr) ||
        rd != shape->GetGeometryRuntimeData().rendererData) return false;
    width = view.width;
    height = view.height;
    ++counts.eligible;
    counts.eligibleTriangles += geometry.triangles;
    Sources sources;
    if (!sources.Read(ctx)) {
        ++counts.rejectedSource;
        if (const auto it = history.find(Key(shape)); it != history.end()) it->second.Invalidate();
        if (!survey) filter.RejectSource(Key(shape), draw.technique);
        return false;
    }
    for (const auto& image : sources.images) {
        const auto size = std::max(image.width, image.height);
        ++counts.fullViews;
        counts.twoK += size >= 2048;
        counts.fourK += size >= 4096;
        counts.maxDimension = std::max(counts.maxDimension, size);
    }
    auto* prop = draw.pass->shaderProperty;
    IdentityStamp identity{value->form, value->base, value->root, value->cell, Key(rd),
        Key(geometry.vertex), Key(geometry.index), Key(prop), Key(prop->material), Key(sources.views[0].Get()),
        Key(sources.views[1].Get()), std::bit_cast<std::uint64_t>(rd->vertexDesc), epoch, draw.technique,
        geometry.triangles, geometry.vertices};
    const auto& t = shape->world;
    for (unsigned i = 0; i < 3; ++i)
        for (unsigned j = 0; j < 3; ++j) identity.transform[3 * i + j] = t.rotate.entry[i][j];
    identity.transform[9] = t.translate.x;
    identity.transform[10] = t.translate.y;
    identity.transform[11] = t.translate.z;
    identity.transform[12] = t.scale;
    if (survey) {
        projection.world = identity.transform;
        projection.vertices = geometry.vertices;
    }
    if (history.size() >= 8192 && !history.contains(Key(shape))) {
        ++counts.overflow;
        return false;
    }
    auto& recent = history[Key(shape)];
    if (!recent.Admit(frame, identity)) {
        if (survey) recent.series = nextSeries == UINT_MAX ? 0u : ++nextSeries;
        ++counts.refreshed;
        return false;
    }
    geometry.fine = fine;
    const auto cut = survey ? Ready{} : cache.Prepare(geometry, view, policy, false);
    if (!survey && !cut && !cut.empty && !(control && cut.full)) {
        if (cut.full && !controlsEnabled)
            filter.native.SkipUntilChange(Key(shape), draw.technique, filter.pose, filter.movingFrame);
        ++counts.fallback;
        return false;
    }
    if (!census::StillAttached(owners.published, *value, shape->GetUserData())) {
        ++counts.detached;
        recent.Invalidate();
        if (!survey) filter.native.SkipUntilChange(Key(shape), draw.technique);
        return false;
    }
    if (verifier && frame < auditFirst) return false;
    const auto omitted = verifier && !survey && !cut.full ? cache.Omitted(geometry, cut) :
                                                         std::span<const std::uint16_t>{};
    ++counts.ready;
    // Last checks before the only draw or a completely culled cut.
    // No allocation or worker dispatch is needed after this guard.
    if (!sources.StillBound(ctx) || epoch != Generation()) {
        ++counts.mismatch;
        recent.Invalidate();
        return false;
    }
    if (verifier) {
        const CoverageAudit::Stamp stamp{frame, value->form, value->base, value->radius, count, plan.id, recent.series};
        const bool ok = survey ? verifier->Observe(stamp, b, projection) : verifier->Record(stamp, b, cut, omitted);
        if (!ok) {
            ++counts.auditMiss;
            return false;
        }
        controls += cut.full;
        ++counts.audited;
        return true; // The audit already made the one native color draw.
    }
    if (!cut.empty) {
        ctx.IASetIndexBuffer(cut.index, DXGI_FORMAT_R16_UINT, 0);
        ctx.DrawIndexed(cut.count, 0, 0);
        ctx.IASetIndexBuffer(b.ib.Get(), b.indexFormat, b.indexOffset);
        for (const auto& image : sources.images) {
            const auto size = std::max(image.width, image.height);
            counts.drawnTwoK += size >= 2048;
            counts.drawnFourK += size >= 4096;
        }
    } else ++counts.saved;
    ++counts.byRadius[value->radius];
    if (value->family == Family::Rock) ++counts.rocks;
    else if (value->family == Family::Prop) ++counts.props;
    else ++counts.architecture;
    ++counts.replaced;
    counts.original += geometry.triangles;
    counts.cut += cut.count / 3;
    return true;
}

Action Requested() {
    const auto folder = autocook::UserFolder();
    if (!folder.is_absolute()) return Action::Hold;
    const auto present = [&](const wchar_t* name) { return std::filesystem::exists(folder / name); };
    return Requests{present(L"ActiveCell.bench"), present(L"ActiveCell.request"),
                    present(L"ActiveCell.run"), present(L"ActiveCell.pause")}.Choose();
}

std::unique_ptr<Run> Start(ID3D11DeviceContext& context, RE::TESWorldSpace& world, std::uint64_t frame) {
    std::ifstream file(autocook::UserFolder() / L"ActiveCell.bench");
    Plan p;
    unsigned route{};
    if (!(file >> p.id >> p.seed >> p.world >> p.x >> p.y >> p.ring >> p.pairs >> p.length >> p.settle >>
          p.warmup >> p.mask >> route) || p.id <= completed || p.world != world.GetFormID()) return {};
    p.route = Route(route);
    file >> std::ws;
    if (!file.eof()) {
        std::string family;
        if (!(file >> family) || !(file >> std::ws).eof()) return {};
        if (family == "rocks") p.rocksOnly = true;
        else if (family == "props") p.propsOnly = true;
        else return {};
    }
    if (!p.Valid()) return {};
    auto run = runs.Open(p);
    if (!run) return {};
    run->immediate = &context;
    if (p.Untimed()) {
        run->verifier = std::make_unique<CoverageAudit>();
        const auto result = run->Path(run->QueryFile());
        auto temp = result;
        temp += L".tmp";
        const auto mode = p.Survey() ? CoverageAudit::Mode::NativeVisibility : CoverageAudit::Mode::CompareCuts;
        if (std::filesystem::exists(result) || std::filesystem::exists(temp) ||
            !run->verifier->Open(context, mode)) return {};
        run->auditFirst = frame + p.warmup;
        run->auditLimit = frame + Schedule(p).Frames() + 120;
    }
    if (std::filesystem::exists(run->Path(L"csv")) || std::filesystem::exists(run->Path(L"aborted")) ||
        !run->timer.Start(context, p, frame) || !run->Marker(L"running")) return {};
    completed = p.id;
    spdlog::info("[ActiveTrial] start id={} frame={} seed={} ring={} rocks={} route={} props={}",
                 p.id, frame, p.seed, p.ring, p.rocksOnly, route, p.propsOnly);
    return run;
}

} // namespace

bool Submit(ID3D11DeviceContext& ctx, Scope& draw, unsigned count, unsigned start, int base) noexcept {
    auto& session = runs.current;
    try {
        return evaluating && session && session->Draw(ctx, draw, count, start, base);
    } catch (...) {
        if (session) ++session->counts.fallback;
        return false;
    }
}

bool Begin(RE::TESWorldSpace& world, RE::GridCellArray& grid, ID3D11DeviceContext* context,
           std::uint64_t frame) noexcept {
    auto& session = runs.current;
    try {
        if (!context || !SubmissionAvailable()) { Cancel(); return false; }
        // Never carry live bindings into another frame after a missed End.
        if (evaluating) { Cancel(); return true; }
        if ((!session || session->Continuous()) && frame % 15 == 0) {
            runs.Reclaim();
            const auto action = Requested();
            if (action != Action::Continuous) {
                Cancel();
                if (action != Action::Trial) return action != Action::Capture;
                session = Start(*context, world, frame);
                if (!session) return true;
            } else if (!session) {
                if (!world.GetFormID() || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return true;
                session = runs.Open(LivePlan(world.GetFormID()));
                if (!session) return true;
                session->immediate = context;
            }
        }
        if (!session) return false;
        if (session->immediate != context || session->plan.world != world.GetFormID()) {
            Cancel();
            return true;
        }
        session->BeginArm(world, grid, frame);
        if (session->Continuous()) return true;
        if (session->timer.Complete()) {
            if (auto& audit = session->verifier) {
                if (!audit->Poll()) {
                    if (frame >= session->auditLimit) Cancel();
                    return true;
                }
                if (!audit->Write(session->Path(session->QueryFile()))) {
                    Cancel();
                    return true;
                }
                const auto& stats = audit->Stats();
                if (session->plan.Survey()) {
                    spdlog::info("[ActiveTrial] visibility id={} submitted={}/{} failed={} visible={} samples={}",
                                 session->plan.id, stats.submitted, stats.attempted, stats.failed,
                                 stats.visible, stats.samples);
                } else {
                    spdlog::info("[ActiveTrial] coverage id={} submitted={}/{} failed={} invalid={} native={} kept={} omitted={}",
                                 session->plan.id, stats.submitted, stats.attempted, stats.failed, stats.invalid,
                                 stats.samples, stats.kept, stats.omitted);
                }
            }
            if (session->timer.Write(session->Path(L"csv"))) {
                spdlog::info("[ActiveTrial] complete id={} frame={}", session->plan.id, frame);
                session.reset();
                runs.Reclaim();
            } else Cancel();
        } else if (!session->timer.Running()) Cancel();
        return true;
    } catch (...) {
        Cancel();
        return true;
    }
}

void End() noexcept {
    if (runs.current) runs.current->FinishArm();
}

void Cancel() noexcept {
    evaluating = nullptr;
    auto previous = std::move(runs.current);
    if (!previous) {
        runs.Reclaim();
        return;
    }
    if (previous->Continuous()) {
        previous->Report();
        const auto frame = previous->frame;
        const auto start = Measure::Clock::now();
        previous.reset();
        runs.Reclaim();
        const auto elapsed = std::chrono::duration<double, std::micro>(Measure::Clock::now() - start).count();
        try {
            spdlog::info("[ActiveReset] frame={} worker={} release_us={:.3f}", frame, runs.cache.has_value(), elapsed);
        } catch (...) {}
        return;
    }
    previous->timer.Reset();
    try { previous->Marker(L"aborted"); } catch (...) {}
}
} // namespace snan::skse::activecell::experiment
