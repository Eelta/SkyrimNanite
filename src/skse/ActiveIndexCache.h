#pragma once

#include "core/StaticMeshCut.h"
#include <d3d11.h>
#include <memory>

namespace snan::skse::activecell {
struct Geometry {
    ID3D11Buffer *vertex{}, *index{};
    unsigned vertices{}, triangles{}, stride{}, uv{}, normal{};
    bool hierarchy{}, fine{};
    bool operator==(const Geometry&) const = default;
};

struct Ready {
    ID3D11Buffer* index{};
    unsigned count{}, clusters{}, groups{}, selected{}, outside{}, backface{}, simplified{}, occluded{};
    // Only true after a complete, exact leaf selection. Missing data,
    // a failed upload and any invalid cut are ordinary native fallbacks.
    // Full means retain the entire native submission, including a
    // partial cut rejected by a savings threshold.
    bool empty{}, full{};
    unsigned lockedVertices{};
    explicit operator bool() const noexcept { return index && count; }
};

// Render-thread ownership. No D3D or game pointers are sent to a worker.
class IndexCache {
public:
    struct Limits {
        unsigned entries{512}, keepFrames{360};
        unsigned nativeBytes{96u << 20}, meshBytes{64u << 20}, indexBytes{16u << 20};
        unsigned perFrame{1u << 20};
    };
    struct Stats {
        unsigned entries{}, nativeBytes{}, meshBytes{}, indexBytes{}, stagingBytes{}, uploaded{};
        std::uint64_t submitted{}, completed{}, failed{}, waiting{}, evicted{}, overflow{}, uploads{}, resets{}, reused{};
        std::uint64_t identical{}, rechecked{}, pageLimit{};
    };

    enum class Mode { Cuts, WholeDraws, LargeCuts, Contour, Facing };
    static constexpr unsigned minTrianglesSaved = 1024;
    using Builder = decltype(&active::Build);
    IndexCache();
    explicit IndexCache(Limits limits, Mode mode = Mode::Cuts, Builder build = active::Build);
    ~IndexCache();
    IndexCache(const IndexCache&) = delete;
    IndexCache& operator=(const IndexCache&) = delete;
    // Called once per frame. Polls one previous readback or CPU build without
    // waiting. A reset makes all older work ineligible, including pending jobs.
    void Begin(ID3D11DeviceContext& ctx, std::uint64_t frame);
    void Reset() noexcept;
    // Start a cold session in the same single-worker slot. A previous
    // build may still be finishing with private byte vectors only.
    void Restart(Mode mode) noexcept;
    // Poll only after Reset. True means destruction cannot join a worker.
    bool Released() noexcept;
    // A prediction can only decline work. Every possible reduction still
    // goes through live state validation and Prepare with the exact view.
    enum class Forecast { Inspect, Busy, Full };
    Forecast Predict(ID3D11Buffer* vertex, ID3D11Buffer* index, bool fine,
                     const active::View* estimate, bool cones);
    Ready Prepare(const Geometry& geometry, const active::View& view, active::Policy policy, bool includeFull);
    // Diagnostic only. Call immediately after Prepare, then consume the
    // borrowed span before another cache operation can reuse its scratch.
    std::span<const std::uint16_t> Omitted(const Geometry& geometry, const Ready& ready);
    bool Resident(const Geometry& geometry) const;
    const Stats& Counters() const noexcept;

private:
    struct Data;
    std::unique_ptr<Data> data_;
};
} // namespace snan::skse::activecell
