#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

struct ID3D11DeviceContext;

namespace snan::skse::activecell {
enum class Route : unsigned { Stationary, WalkControl, WalkActive, Coverage, Visibility };
struct Plan {
    unsigned id{}, seed{}, world{};
    int x{}, y{};
    unsigned ring{}, pairs{}, length{}, settle{}, warmup{};
    unsigned mask{3};
    Route route{};
    bool rocksOnly{}, propsOnly{};
    bool Survey() const noexcept { return route == Route::Visibility; }
    bool Untimed() const noexcept { return Survey() || route == Route::Coverage; }
    bool DeferFull() const noexcept { return mask == 67; }
    bool WholeOnly() const noexcept { return mask == 19; }
    bool LargeCuts() const noexcept { return mask == 35 || mask == 43; }
    bool SampleUnchanged() const noexcept { return route == Route::Coverage && (WholeOnly() || LargeCuts()); }
    bool Valid() const noexcept;
};
struct Counts {
    unsigned original{}, cut{}, replaced{}, saved{}, uploaded{}, overflow{}, ready{}, fallback{};
    unsigned indexBytes{}, stageBytes{}, nativeBytes{}, workingBytes{};
    unsigned candidates{}, eligible{}, eligibleTriangles{}, refreshed{}, rejectedSource{};
    unsigned fullViews{}, twoK{}, fourK{}, maxDimension{}, skipped{}, generationChanges{};
    unsigned rocks{}, architecture{}, props{}, byRadius[3]{}, drawnTwoK{}, drawnFourK{};
    unsigned gridCount{}, invalidated{}, mismatch{};
    unsigned rebuilds{}, bypassed{}, inspected{}, retained{}, detached{};
    unsigned busy{}, predictedFull{}, deferred{};
    unsigned audited{}, auditMiss{};
    unsigned outputHits{}, identical{}, rechecked{}, pageLimit{};
    double gridMs{}, drawMs{};
    int cellX{}, cellY{};
    float cameraX{}, cameraY{}, cameraZ{};
    float forwardX{}, forwardY{}, forwardZ{};
    std::uint64_t generation{};
};
struct Step {
    bool active{}, measure{}, drain{};
    unsigned block{}, sample{};
};
class Schedule {
    Plan plan;
    std::vector<bool> treatment;
public:
    explicit Schedule(Plan p);
    Step At(std::uint64_t frame) const noexcept;
    unsigned Frames() const noexcept;
};

// Each frame receives the interval to the following renderer Begin and
// Begin-to-Close wall time. Timestamps bracket the corresponding GPU work.
// No synchronous query waits or per-frame file writes.
class Trial {
public:
    Trial();
    ~Trial();
    Trial(const Trial&) = delete;
    Trial& operator=(const Trial&) = delete;
    bool Start(ID3D11DeviceContext& context, Plan plan, std::uint64_t frame);
    bool Begin(std::uint64_t frame);
    void End(const Counts& counts) noexcept;
    bool Running() const noexcept;
    bool Complete() const noexcept;
    Plan Config() const noexcept;
    bool Write(const std::filesystem::path& file) const;
    void Reset() noexcept;
private:
    struct Data;
    std::unique_ptr<Data> data_;
};
} // namespace snan::skse::activecell
