#pragma once

#include "ActiveTrial.h"
#include <algorithm>
#include <cstdint>

namespace snan::skse::activecell {
// A command is polled only by the opt-in exterior path. Conflicting
// requests must not start a trial, a capture or normal substitutions.
enum class Action { Hold, Continuous, Trial, Capture };
struct Requests {
    bool bench{}, survey{}, pair{}, pause{};
    constexpr Action Choose() const noexcept {
        if (unsigned(bench) + unsigned(survey) + unsigned(pair) > 1) return Action::Hold;
        if (bench) return Action::Trial;
        if (survey || pair) return Action::Capture;
        return pause ? Action::Hold : Action::Continuous;
    }
};

inline constexpr Plan LivePlan(std::uint32_t world) noexcept {
    Plan plan;
    plan.world = world;
    plan.route = Route::WalkActive;
    return plan;
}

// No timestamp queries, per-frame storage, probability estimates or
// saved pointers. Each report describes only completed live frames.
struct LiveTotals {
    std::uint64_t frames{}, incomplete{}, changed{}, rebuilt{}, active{};
    std::uint64_t replaced{}, saved{}, original{}, cut{}, rings[3]{};
    std::uint64_t refreshed{}, detached{}, rejected{}, mismatched{}, overflow{};
    std::uint64_t twoK{}, fourK{}, uploaded{}, invalidated{};
    unsigned maxNative{}, maxIndex{}, maxStage{}, maxMesh{};

    void Add(const Counts& c) noexcept {
        ++frames;
        incomplete += c.skipped;
        changed += c.generationChanges;
        rebuilt += c.rebuilds;
        active += c.replaced != 0;
        replaced += c.replaced;
        saved += c.saved;
        original += c.original;
        cut += c.cut;
        for (unsigned i = 0; i < 3; ++i) rings[i] += c.byRadius[i];
        refreshed += c.refreshed;
        detached += c.detached;
        rejected += c.rejectedSource;
        mismatched += c.mismatch;
        overflow += c.overflow;
        invalidated += c.invalidated;
        twoK += c.drawnTwoK;
        fourK += c.drawnFourK;
        uploaded += c.uploaded;
        maxNative = std::max(maxNative, c.nativeBytes);
        maxIndex = std::max(maxIndex, c.indexBytes);
        maxStage = std::max(maxStage, c.stageBytes);
        maxMesh = std::max(maxMesh, c.workingBytes);
    }
};
} // namespace snan::skse::activecell
