#include "ActiveTrial.h"
#include "ActiveCellIdentity.h"
#include "ActiveCellControl.h"
#include "ActiveCellOwners.h"
#include "ActiveCellLookup.h"
#include "ActiveCellExperiment.h"
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <span>
#include <unordered_set>
#include <RE/N/NiSmartPointer.h>
#include <d3d11.h>
#include <wrl/client.h>

namespace {
using namespace snan::skse::activecell;
using Microsoft::WRL::ComPtr;
constexpr Plan example{1, 782, 60, 5, -12, 0, 8, 90, 8, 300};

struct CountedReference {
    unsigned attached{}, detached{};
    void IncRefCount() noexcept { ++attached; }
    void DecRefCount() noexcept { ++detached; }
};
using Reference = RE::NiPointer<CountedReference>;
struct CollisionHash {
    std::size_t operator()(const Reference& ref) const noexcept { return RE::BSCRC32<Reference>{}(ref) & 3; }
};
struct FailingLookup {
    using key_type = Reference;
    using const_iterator = const Reference*;
    const_iterator find(const Reference&) const { throw 1; }
    const_iterator end() const { return nullptr; }
};
}

TEST_CASE("A live cell lookup never acquires or releases a reference", "[active-cell]") {
    std::array<CountedReference, 128> objects{};
    CountedReference absent;
    {
        std::unordered_set<Reference, CollisionHash> refs;
        for (auto& object : objects) refs.emplace(&object);
        REQUIRE(refs.size() == objects.size());
        CHECK(FindCellReference(refs, nullptr) == refs.end());
        CHECK(FindCellReference(refs, &absent) == refs.end());
        CHECK_THROWS(FindCellReference(FailingLookup{}, &absent));
        CHECK(absent.attached == 0);
        CHECK(absent.detached == 0);
        for (auto& object : objects) {
            const auto found = FindCellReference(refs, &object);
            REQUIRE(found != refs.end());
            CHECK(found->get() == &object);
            CHECK(object.attached == 1);
            CHECK(object.detached == 0);
            refs.erase(found);
            CHECK(FindCellReference(refs, &object) == refs.end());
            CHECK(object.attached == 1);
            CHECK(object.detached == 1);
        }
    }
    for (const auto& object : objects) {
        CHECK(object.attached == 1);
        CHECK(object.detached == 1);
    }
}

TEST_CASE("Continuous exterior draws yield to diagnostic requests", "[active-cell]") {
    for (unsigned flags = 0; flags < 16; ++flags) {
        const Requests value{bool(flags & 1), bool(flags & 2), bool(flags & 4), bool(flags & 8)};
        switch (flags & 7) {
        case 0: CHECK(value.Choose() == (value.pause ? Action::Hold : Action::Continuous)); break;
        case 1: CHECK(value.Choose() == Action::Trial); break;
        case 2:
        case 4: CHECK(value.Choose() == Action::Capture); break;
        default: CHECK(value.Choose() == Action::Hold); break;
        }
    }
    const auto live = LivePlan(60);
    CHECK(live.id == 0);
    CHECK(live.world == 60);
    CHECK(live.ring == 0);
    CHECK_FALSE(live.rocksOnly);
    CHECK_FALSE(live.propsOnly);
    CHECK(live.mask == 3);
    CHECK(live.route == Route::WalkActive);
    CHECK_FALSE(live.Valid()); // A live plan cannot start a measured trial.
}

TEST_CASE("Continuous summaries keep native fallback and net savings distinct", "[active-cell]") {
    LiveTotals report;
    Counts frame{};
    frame.skipped = 1;
    frame.generationChanges = 1;
    frame.invalidated = 1;
    report.Add(frame);
    frame = {};
    frame.original = 830;
    frame.cut = 630;
    frame.byRadius[0] = 6;
    frame.byRadius[1] = 3;
    frame.byRadius[2] = 1;
    frame.replaced = 10;
    frame.saved = 1;
    frame.rejectedSource = 5;
    frame.drawnTwoK = 16;
    frame.uploaded = 1u << 20;
    frame.nativeBytes = 100;
    frame.stageBytes = 71;
    report.Add(frame);
    frame.nativeBytes = 0;
    frame.stageBytes = 600;
    frame.indexBytes = 440;
    frame.workingBytes = 3000;
    frame.rebuilds = 1;
    report.Add(frame);
    CHECK(report.frames == 3);
    CHECK(report.incomplete == 1);
    CHECK(report.active == 2);
    CHECK(report.changed == 1);
    CHECK(report.rebuilt == 1);
    CHECK(report.invalidated == 1);
    CHECK(report.replaced == 20);
    CHECK(report.saved == 2);
    CHECK(report.original == 1660);
    CHECK(report.cut == 1260);
    CHECK(report.rings[0] == 12);
    CHECK(report.rings[1] == 6);
    CHECK(report.rings[2] == 2);
    CHECK(report.rejected == 10);
    CHECK(report.twoK == 32);
    CHECK(report.uploaded == (2u << 20));
    CHECK(report.maxNative == 100);
    CHECK(report.maxStage == 600);
    CHECK(report.maxIndex == 440);
    CHECK(report.maxMesh == 3000);
}

TEST_CASE("Only classified, unique static owners survive a grid attachment", "[active-cell]") {
    CHECK(Classify("meshes/landscape/rocks/RockA.NIF") == Family::Rock);
    CHECK(Classify("LandScape\\Cliffs\\C.nif") == Family::Rock);
    CHECK(Classify("ARCHITECTURE/Farmhouse/StoneWall/StoneWall01Ivy.nif") == Family::Architecture);
    CHECK(Classify("landscape/mountains/water.nif") == Family::Unknown);
    CHECK(Classify("architectureextras/tower.nif") == Family::Unknown);
    CHECK(Classify("Actors/RockMonster.nif") == Family::Unknown);
    CHECK(Classify("Clutter/Crates/Crate01.nif") == Family::Unknown);
    CHECK(Classify("Furniture/Tables/Table01.nif") == Family::Unknown);
    CHECK(Classify("Meshes/Clutter/Crates/Crate01.NIF", true) == Family::Prop);
    CHECK(Classify("FuRnItUrE\\Tables\\Table01.nif", true) == Family::Prop);
    CHECK(Classify("Architecture/House.nif", true) == Family::Unknown);
    CHECK(Classify("landscape/rocks/Rock01.nif", true) == Family::Unknown);
    CHECK(Classify("cluttered/box.nif", true) == Family::Unknown);
    CHECK(Classify("clutter/../actors/object.nif", true) == Family::Unknown);
    CHECK(Classify("clutter/mesh.nif.bak", true) == Family::Unknown);
    CHECK(Classify("clutter/", true) == Family::Unknown);
    CHECK(Classify("Furniture/.nif", true) == Family::Unknown);
    CHECK(Classify("Clutter/Box/.hidden.nif", true) == Family::Unknown);
    auto props = example;
    props.propsOnly = true;
    CHECK(props.Valid());
    props.rocksOnly = true;
    CHECK_FALSE(props.Valid());
    StaticOwners<4> table;
    Placement a{112, 29, 1, 31, 412, 2, Family::Rock};
    CHECK_FALSE(table.Add({}));
    CHECK(table.Add(a));
    REQUIRE(table.Find(112));
    CHECK(table.Find(112)->form == 1);
    CHECK_FALSE(table.Add(a));
    CHECK_FALSE(table.Find(112));
    table.Reset();
    for (unsigned i = 0; i < 4; ++i) {
        a.key = 256 + i;
        a.form = i + 1;
        CHECK(table.Add(a));
    }
    a.key = 300;
    CHECK_FALSE(table.Add(a));
    CHECK_FALSE(table.Find(300));
    for (unsigned i = 0; i < 4; ++i) {
        REQUIRE(table.Find(256 + i));
        CHECK(table.Find(256 + i)->form == i + 1);
    }
    table.Reset();
    CHECK_FALSE(table.Find(256));
    a.radius = 3;
    CHECK_FALSE(table.Add(a));
    a.radius = 0;
    a.slot = 25;
    CHECK_FALSE(table.Add(a));
}

TEST_CASE("A replacement cell, load or center invalidates the owner index", "[active-cell]") {
    auto index = std::make_unique<OwnerIndex>();
    GridIdentity id{};
    id.cells[3] = {700, 290, 30, 2};
    id.attachment = 123;
    id.x = -3;
    id.y = 2;
    CHECK_FALSE(index->Matches(id));
    index->published = id;
    index->ready = true;
    REQUIRE(index->Matches(id));
    SECTION("changed cell") { ++id.cells[3].cell; }
    SECTION("new attached data") { ++id.cells[3].loaded; }
    SECTION("different reference radius") { --id.cells[3].radius; }
    SECTION("same cell via reload") { ++id.attachment; }
    SECTION("moved center") { ++id.x; }
    SECTION("incomplete grid") { index->Invalidate(); }
    CHECK_FALSE(index->Matches(id));
}

TEST_CASE("Only native fallbacks can bypass shape inspection", "[active-cell]") {
    NativeHints<4> hints;
    REQUIRE(hints.Lookup(256, 1, 1) == HintDecision::Inspect);
    hints.SkipUntilChange(256, 1, 1);
    CHECK(hints.Lookup(256, 1, 1) == HintDecision::Native);
    CHECK(hints.Lookup(256, 1, 2) == HintDecision::Inspect);
    CHECK(hints.Lookup(256, 2, 1) == HintDecision::Inspect);
    CHECK(hints.Lookup(257, 1, 1) == HintDecision::Inspect);
    hints.SkipUntilChange(257, 1);
    CHECK(hints.Lookup(256, 1, 1) == HintDecision::Native);
    CHECK(hints.Lookup(257, 1, 2) == HintDecision::Native);
    hints.SkipUntilChange(258, 1);
    hints.SkipUntilChange(259, 1);
    hints.SkipUntilChange(260, 1);
    CHECK(hints.Lookup(256, 1, 1) == HintDecision::Inspect);
    CHECK(hints.Lookup(260, 1, 1) == HintDecision::Native);
    CHECK(hints.Lookup(261, 1, 1) == HintDecision::Inspect);
    hints.Reset();
    CHECK(hints.Lookup(257, 1, 2) == HintDecision::Inspect);
}

TEST_CASE("Full-draw forecasts have a bounded staggered retry while moving", "[active-cell]") {
    using Hints = NativeHints<256>;
    static_assert(sizeof(Hints::Hint) == 24);
    Hints hints;
    constexpr unsigned tech = 0x202e;
    constexpr std::uint64_t start = 800;
    bool seen[8]{};
    for (unsigned i = 1; i <= 128; ++i) {
        const auto shape = std::uintptr_t(i) << 4;
        hints.SkipUntilChange(shape, tech, 4, start);
        CHECK(hints.Lookup(shape, tech, 4, start) == HintDecision::Native);
        CHECK(hints.Lookup(shape, tech, 5) == HintDecision::Inspect);
        CHECK(hints.Lookup(shape, tech + 0x100, 5, start + 1) == HintDecision::Inspect);
        unsigned delayed = 0;
        for (unsigned step = 1; step <= 9; ++step) {
            const auto decision = hints.Lookup(shape, tech, 4 + step, start + step);
            if (decision == HintDecision::Deferred) {
                ++delayed;
                CHECK(step == delayed);
            } else {
                CHECK(decision == HintDecision::Inspect);
            }
        }
        REQUIRE(delayed < 8);
        seen[delayed] = true;
        // Starting a new hint for just the current pose removes any delay.
        hints.SkipUntilChange(shape, tech, 5);
        CHECK(hints.Lookup(shape, tech, 6, start + 1) == HintDecision::Inspect);
    }
    for (bool stagger : seen) CHECK(stagger);
    CHECK(Hints::Window(0, 7) == 0);
    CHECK(Hints::Window(UINT32_MAX, 7) != 0);
    CHECK(Hints::Window(std::uint64_t(UINT32_MAX) + 1, 7) == 0);

    auto filter = std::make_unique<experiment::Filter>();
    constexpr std::uintptr_t shape = 0x1000;
    const auto aligned = start + 8 - (StaticOwners<>::Hash(shape) & 7);
    filter->native.SkipUntilChange(shape, tech, filter->pose, aligned);
    ++filter->pose;
    filter->movingFrame = aligned + 7;
    CHECK_FALSE(filter->Candidate(shape, tech));
    CHECK(filter->bypassed == 1);
    CHECK(filter->deferred == 1);
    filter->movingFrame = aligned + 8;
    CHECK(filter->Candidate(shape, tech));
    filter->movingFrame = aligned + 9;
    filter->native.SkipUntilChange(shape, tech, filter->pose, filter->movingFrame);
    ++filter->pose;
    filter->native.Reset();
    CHECK(filter->Candidate(shape, tech));
    CHECK(filter->deferred == 1);
}

TEST_CASE("Restricted sources retry at a fixed pose without changing other native hints", "[active-cell]") {
    using Hints = NativeHints<>;
    static_assert(sizeof(Hints::Hint) == 24);
    static_assert(Hints::Window(UINT32_MAX, 7) < Hints::sourceRetry);
    constexpr unsigned tech = 0x202e;
    constexpr std::uintptr_t shape = 0x1000;
    const auto aligned = 808 - (StaticOwners<>::Hash(shape) & 7);
    auto filter = std::make_unique<experiment::Filter>();
    for (unsigned offset = 0; offset < 8; ++offset) {
        filter->native.Reset();
        filter->frame = aligned + offset;
        REQUIRE(filter->Candidate(shape, tech));
        filter->RejectSource(shape, tech);
        CHECK(filter->Candidate(shape, tech + 0x100));
        CHECK(filter->Candidate(shape + 16, tech));
        for (; filter->frame < aligned + 8; ++filter->frame) {
            CHECK_FALSE(filter->Candidate(shape, tech));
            ++filter->pose;
            CHECK(filter->Candidate(shape, tech));
            --filter->pose;
        }
        CHECK(filter->Candidate(shape, tech));
    }
    CHECK(filter->deferred == 0);
    CHECK(filter->bypassed == 36);
    filter->frame = aligned;
    filter->RejectSource(shape, tech);
    filter->native.Reset();
    CHECK(filter->Candidate(shape, tech));

    unsigned checks = 0;
    for (unsigned t = 0; t != 256; ++t) {
        filter->frame = aligned + 1 + t;
        if (filter->Candidate(shape, tech)) {
            ++checks;
            filter->RejectSource(shape, tech);
        }
    }
    CHECK(checks == 33);
    filter->frame = 0;
    CHECK(filter->Candidate(shape, tech));
    filter->RejectSource(shape, tech);
    CHECK(filter->Candidate(shape, tech));
    filter->frame = std::uint64_t(UINT32_MAX) + 1;
    filter->RejectSource(shape, tech);
    CHECK(filter->Candidate(shape, tech));

    // The usual permanent and moving forecast rules still apply when a
    // new decision replaces a retry for the same address and technique.
    filter->frame = aligned;
    filter->RejectSource(shape, tech);
    filter->native.SkipUntilChange(shape, tech, filter->pose, aligned);
    ++filter->pose;
    filter->movingFrame = aligned + 1;
    CHECK_FALSE(filter->Candidate(shape, tech));
    CHECK(filter->deferred == 1);
    filter->native.SkipUntilChange(shape, tech);
    ++filter->pose;
    filter->frame = filter->movingFrame = aligned + 80;
    CHECK_FALSE(filter->Candidate(shape, tech));
    CHECK(filter->deferred == 1);
}

TEST_CASE("Colliding source retries can only force another inspection", "[active-cell]") {
    NativeHints<4> hints;
    constexpr unsigned tech = 0x202e;
    // StaticOwners ignores the low four bits of a shape key.
    for (std::uintptr_t k = 1; k <= 5; ++k) hints.RetrySource(k, tech, 1, 800);
    CHECK(hints.Lookup(1, tech, 1, 0, 800) == HintDecision::Inspect);
    for (std::uintptr_t k = 2; k <= 5; ++k) {
        CHECK(hints.Lookup(k, tech, 1, 0, 800) == HintDecision::Native);
        CHECK(hints.Lookup(k, tech, 2, 801, 801) == HintDecision::Inspect);
        CHECK(hints.Lookup(k, tech, 1, 808, 808) == HintDecision::Inspect);
    }
}

TEST_CASE("Setup filtering never grants a captured permit to an unrelated shape", "[active-cell]") {
    auto filter = std::make_unique<experiment::Filter>();
    constexpr unsigned tech = 0x202e;
    CHECK_FALSE(filter->Candidate(0, tech));
    CHECK_FALSE(filter->Candidate(0x1000, 0x2046));
    CHECK(filter->Candidate(0x1000, tech));
    filter->native.SkipUntilChange(0x1000, tech, filter->pose);
    CHECK_FALSE(filter->Candidate(0x1000, tech));
    CHECK(filter->Candidate(0x1000, tech + 0x100));
    CHECK(filter->Candidate(0x2000, tech));
    CHECK(filter->bypassed == 1);
    ++filter->pose;
    CHECK(filter->Candidate(0x1000, tech));
    filter->native.SkipUntilChange(0x1000, tech);
    ++filter->pose;
    CHECK_FALSE(filter->Candidate(0x1000, tech));
    filter->native.Reset();
    CHECK(filter->Candidate(0x1000, tech));
    CHECK(filter->bypassed == 2);
}

TEST_CASE("Shape continuity breaks on attachment, transform, mesh, material or reload changes", "[active-cell]") {
    IdentityStamp s{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 0x3b, 1, 123, 3772, 2326};
    s.transform.back() = 1;
    Stability history;
    REQUIRE_FALSE(history.Admit(10, s));
    REQUIRE(history.Admit(11, s));
    SECTION("root replaced") { ++s.root; }
    SECTION("base swapped") { ++s.base; }
    SECTION("moved") { ++s.transform[9]; }
    SECTION("vertex alias") { ++s.vertex; }
    SECTION("index alias") { ++s.index; }
    SECTION("property change") { ++s.property; }
    SECTION("material change") { ++s.material; }
    SECTION("alternate texture") { ++s.diffuse; }
    SECTION("normal texture") { ++s.normal; }
    SECTION("reloaded") { ++s.epoch; }
    SECTION("disabled by parent") { history.Invalidate(); }
    SECTION("reappears") {
        CHECK_FALSE(history.Admit(14, s));
        CHECK(history.Admit(15, s));
        CHECK_FALSE(history.Admit(15, s));
        CHECK_FALSE(history.Admit(16, s));
        return;
    }
    CHECK_FALSE(history.Admit(12, s));
    CHECK(history.Admit(13, s));
    s.transform.back() = 0;
    CHECK_FALSE(history.Admit(14, s));
    CHECK_FALSE(history.Admit(15, s));
}

TEST_CASE("Active-cell benchmark randomizes within balanced pairs and excludes only prespecified frames",
          "[active-cell]") {
    Schedule s(example);
    REQUIRE(example.Valid());
    CHECK(s.Frames() == 300 + 16 * 98);
    for (unsigned i = 0; i < example.warmup; ++i) {
        const auto step = s.At(i);
        REQUIRE(step.active);
        REQUIRE_FALSE(step.measure);
        REQUIRE_FALSE(step.drain);
    }
    unsigned firstB = 0, n = 0;
    for (unsigned block = 0; block < 16; ++block) {
        const auto begin = example.warmup + block * 98;
        const bool active = s.At(begin).active;
        if (!(block % 2)) {
            firstB += active;
            CHECK(s.At(begin + 98).active != active);
        }
        for (unsigned within = 0; within < 98; ++within) {
            const auto step = s.At(begin + within);
            REQUIRE(step.active == active);
            REQUIRE(step.block == block);
            REQUIRE(step.measure == (within >= 8));
            if (!step.measure) continue;
            ++n;
            REQUIRE(step.sample == within - 8);
        }
    }
    CHECK(firstB == 4);
    CHECK(n == 16 * 90);
    CHECK(s.At(s.Frames()).drain);
    CHECK_FALSE(s.At(s.Frames()).active);
    auto malformed = example;
    malformed.pairs = 7;
    CHECK_FALSE(malformed.Valid());
    CHECK(Schedule(malformed).At(0).drain);
}

TEST_CASE("A missed frame cancels the timing window instead of merging unknown conditions", "[active-cell]") {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                       D3D11_SDK_VERSION, &dev, nullptr, &ctx)));
    Trial trial;
    REQUIRE(trial.Start(*ctx.Get(), example, 100));
    REQUIRE(trial.Begin(100));
    trial.End({});
    CHECK_FALSE(trial.Begin(102));
    CHECK_FALSE(trial.Running());
    CHECK_FALSE(trial.Complete());
    Plan p{1, 7, 60, 0, 0, 0, 2, 32, 4, 30};
    REQUIRE(trial.Start(*ctx.Get(), p, 0));
    Schedule s(p);
    for (unsigned i = 0; i < s.Frames() + 125 && trial.Running(); ++i) {
        CHECK(trial.Begin(i) == s.At(i).active);
        trial.End({});
        if (!(i % 8)) ctx->Flush();
    }
    CHECK(trial.Complete());
    trial.Reset();
    CHECK_FALSE(trial.Complete());
}

TEST_CASE("A walking route keeps every interval and never changes arm in motion", "[active-cell]") {
    for (auto route : {Route::WalkControl, Route::WalkActive, Route::Coverage}) {
        auto walk = example;
        walk.route = route;
        Schedule schedule(walk);
        REQUIRE(schedule.Frames() == walk.warmup + 2 * walk.pairs * walk.length);
        for (unsigned i = 0; i < schedule.Frames(); ++i) {
            const auto step = schedule.At(i);
            REQUIRE(step.active == (route != Route::WalkControl));
            REQUIRE(step.measure == (i >= walk.warmup));
            REQUIRE_FALSE(step.drain);
            if (step.measure)
                REQUIRE(step.block * walk.length + step.sample == i - walk.warmup);
        }
        CHECK(schedule.At(schedule.Frames()).drain);
        // Synchronous Hi-Z readback must never enter the timed path.
        walk.mask = 15;
        CHECK_FALSE(walk.Valid());
        walk.mask = 19;
        CHECK(walk.Valid());
        CHECK(walk.WholeOnly());
        CHECK_FALSE(walk.LargeCuts());
        CHECK(walk.SampleUnchanged() == (route == Route::Coverage));
        for (unsigned mask : {35u, 43u}) {
            walk.mask = mask;
            CHECK(walk.Valid());
            CHECK(walk.LargeCuts());
            CHECK_FALSE(walk.WholeOnly());
            CHECK(walk.SampleUnchanged() == (route == Route::Coverage));
        }
        walk.mask = 67;
        CHECK(walk.Valid());
        CHECK(walk.DeferFull());
        CHECK_FALSE(walk.WholeOnly());
        CHECK_FALSE(walk.LargeCuts());
        CHECK_FALSE(walk.SampleUnchanged());
        for (unsigned mask : {51u, 65u, 75u, 83u, 99u}) {
            walk.mask = mask;
            CHECK_FALSE(walk.Valid());
        }
        walk.mask = 3;
        CHECK_FALSE(walk.DeferFull());
        CHECK_FALSE(walk.SampleUnchanged());
        CHECK_FALSE(walk.WholeOnly());
        walk.route = Route::Visibility;
        REQUIRE(walk.Valid());
        CHECK(walk.Untimed());
        CHECK(walk.Survey());
        CHECK_FALSE(walk.SampleUnchanged());
        const Schedule visibility(walk);
        REQUIRE(visibility.Frames() == walk.warmup + 2 * walk.pairs * walk.length);
        CHECK(visibility.At(walk.warmup).active);
        CHECK(visibility.At(walk.warmup).measure);
        CHECK(visibility.At(visibility.Frames()).drain);
        for (unsigned mask : {1u, 11u, 19u, 35u, 43u, 67u}) {
            walk.mask = mask;
            CHECK_FALSE(walk.Valid());
        }
        walk.mask = 3;
        walk.route = Route(5);
        CHECK_FALSE(walk.Valid());
    }
}
