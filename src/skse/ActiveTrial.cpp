#include "ActiveTrial.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <fstream>
#include <iomanip>
#include <random>
#include <wrl/client.h>

namespace snan::skse::activecell {
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
using Milliseconds = std::chrono::duration<double, std::milli>;

bool Plan::Valid() const noexcept {
    return id > 0 && id <= 9999 && world && ring <= 2 && !(rocksOnly && propsOnly) &&
           (mask == 1 || mask == 3 || mask == 11 || WholeOnly() || LargeCuts() || DeferFull()) &&
           (route == Route::Stationary || route == Route::WalkControl || route == Route::WalkActive ||
            route == Route::Coverage || (Survey() && mask == 3)) &&
           pairs >= 2 && pairs <= 48 && pairs % 2 == 0 && length >= 30 && length <= 600 && settle >= 4 && settle <= 120 &&
           warmup >= 30 && warmup <= 3600;
}

Schedule::Schedule(Plan p) : plan(p) {
    if (!plan.Valid()) return;
    if (plan.route != Route::Stationary) {
        treatment.assign(2 * p.pairs, plan.route != Route::WalkControl);
        return;
    }
    std::vector<unsigned> first(p.pairs, 0);
    std::fill_n(first.begin(), p.pairs / 2, 1);
    std::mt19937 rng(p.seed);
    std::shuffle(first.begin(), first.end(), rng);
    for (auto arm : first) {
        treatment.push_back(arm != 0);
        treatment.push_back(arm == 0);
    }
}

unsigned Schedule::Frames() const noexcept {
    const unsigned stride = plan.length + (plan.route == Route::Stationary ? plan.settle : 0);
    return treatment.empty() ? 0u : plan.warmup + unsigned(treatment.size()) * stride;
}

Step Schedule::At(std::uint64_t frame) const noexcept {
    if (frame >= Frames()) return {false, false, true};
    if (frame < plan.warmup) return {plan.route != Route::WalkControl, false, false};
    if (plan.route != Route::Stationary) {
        const unsigned n = unsigned(frame - plan.warmup);
        return {plan.route != Route::WalkControl, true, false, n / plan.length, n % plan.length};
    }
    const unsigned stride = plan.length + plan.settle;
    const unsigned position = unsigned(frame - plan.warmup);
    const unsigned block = position / stride, within = position % stride;
    return {treatment[block], within >= plan.settle, false, block,
            within < plan.settle ? 0u : within - plan.settle};
}

struct Trial::Data {
    static constexpr unsigned invalid = UINT_MAX;
    struct Row {
        std::uint64_t frame{};
        Step step;
        double interval{}, cpu{}, gpu{-1}, local{-1};
        Counts counts;
    };
    struct Slot {
        ComPtr<ID3D11Query> disjoint, begin, end;
        unsigned row{invalid};
    };
    Plan plan;
    Schedule schedule;
    std::uint64_t first{}, next{};
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGIAdapter3> adapter;
    std::array<Slot, 24> ring;
    std::vector<Row> rows;
    Clock::time_point started;
    unsigned writing{invalid}, previous{invalid};
    Slot* timer{};
    bool complete{};
    double local{-1};

    Data(Plan p, std::uint64_t frame) : plan(p), schedule(p), first(frame), next(frame) {
        rows.reserve(p.pairs * 2 * p.length);
    }
    bool Open(ID3D11DeviceContext& c) {
        context = &c;
        if (plan.Untimed()) return true;
        ComPtr<ID3D11Device> device;
        context->GetDevice(&device);
        if (!device) return false;
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> base;
        if (SUCCEEDED(device.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&base)))
            base.As(&adapter);
        const D3D11_QUERY_DESC disjoint{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        const D3D11_QUERY_DESC stamp{D3D11_QUERY_TIMESTAMP, 0};
        for (auto& slot : ring) {
            if (FAILED(device->CreateQuery(&disjoint, &slot.disjoint)) ||
                FAILED(device->CreateQuery(&stamp, &slot.begin)) || FAILED(device->CreateQuery(&stamp, &slot.end)))
                return false;
        }
        return true;
    }

    bool Resolve(Slot& slot) {
        if (slot.row == invalid) return true;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT data{};
        UINT64 a{}, b{};
        auto read = [&](auto& q, auto& result) {
            return context->GetData(q.Get(), &result, UINT(sizeof(result)), D3D11_ASYNC_GETDATA_DONOTFLUSH);
        };
        const auto ready = read(slot.disjoint, data);
        if (ready == S_FALSE) return false;
        if (ready == S_OK && !data.Disjoint && data.Frequency) {
            const auto s = read(slot.begin, a), e = read(slot.end, b);
            if (s == S_FALSE || e == S_FALSE) return false;
            if (s == S_OK && e == S_OK && b > a)
                rows[slot.row].gpu = 1000.0 * double(b - a) / double(data.Frequency);
        }
        slot.row = invalid;
        return true;
    }

    bool Tick(std::uint64_t frame) {
        const auto now = Clock::now();
        if (previous != invalid) {
            rows[previous].interval = Milliseconds(now - started).count();
            previous = invalid;
        }
        ++next;
        const auto offset = frame - first;
        const auto step = schedule.At(offset);
        if (step.drain) {
            bool all = true;
            for (auto& slot : ring) all &= Resolve(slot);
            complete = all || offset >= schedule.Frames() + 120u;
            return false;
        }
        auto& slot = ring[offset % ring.size()];
        const bool available = Resolve(slot);
        if (adapter && (offset % 15 == 0 || (step.measure && !step.sample))) {
            DXGI_QUERY_VIDEO_MEMORY_INFO memory{};
            local = SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory))
                        ? double(memory.CurrentUsage) / 1048576.0 : -1.0;
        }
        if (step.measure) {
            started = now;
            writing = unsigned(rows.size());
            auto& r = rows.emplace_back();
            r.frame = frame;
            r.step = step;
            r.local = local;
            if (available && !plan.Untimed()) {
                timer = &slot;
                context->Begin(slot.disjoint.Get());
                context->End(slot.begin.Get());
            }
        }
        return step.active;
    }
    void Finish(const Counts& counts) noexcept {
        if (writing == invalid) return;
        if (timer) {
            context->End(timer->end.Get());
            context->End(timer->disjoint.Get());
            timer->row = writing;
            timer = nullptr;
        }
        rows[writing].cpu = Milliseconds(Clock::now() - started).count();
        rows[writing].counts = counts;
        previous = writing;
        writing = invalid;
    }
};

Trial::Trial() = default;
Trial::~Trial() { Reset(); }
bool Trial::Start(ID3D11DeviceContext& context, Plan plan, std::uint64_t frame) {
    if (data_ || !plan.Valid() || context.GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return false;
    auto trial = std::make_unique<Data>(plan, frame);
    if (!trial->Open(context)) return false;
    data_ = std::move(trial);
    return true;
}
bool Trial::Begin(std::uint64_t frame) {
    if (!Running()) return false;
    if (data_->next != frame || data_->writing != Data::invalid) { Reset(); return false; }
    return data_->Tick(frame);
}
void Trial::End(const Counts& counts) noexcept {
    if (data_) data_->Finish(counts);
}
void Trial::Reset() noexcept {
    End({});
    data_.reset();
}
bool Trial::Running() const noexcept { return data_ && !data_->complete; }
bool Trial::Complete() const noexcept { return data_ && data_->complete; }
Plan Trial::Config() const noexcept { return data_ ? data_->plan : Plan{}; }

bool Trial::Write(const std::filesystem::path& file) const {
    if (!Complete()) return false;
    const auto& p = data_->plan;
    if (data_->rows.size() != p.pairs * 2 * p.length) return false;
    auto tmp = file;
    tmp += L".tmp";
    if (std::filesystem::exists(file) || std::filesystem::exists(tmp)) return false;
    std::ofstream out(tmp);
    out << "run,seed,world,cx,cy,ring,pairs,length,block,sample,frame,active,frame_ms,cpu_ms,gpu_ms,local_mib,"
           "original,cut,replaced,saved,uploaded,overflow,ready,fallback,index_bytes,stage_bytes,native_bytes,working_bytes,"
           "mask,route,warmup,settle,candidates,eligible,eligible_triangles,refreshed,rejected_source,full_views,"
           "two_k,four_k,max_dimension,skipped,generation_changes,cells,invalidated,mismatch,cell_x,cell_y,"
           "camera_x,camera_y,camera_z,generation,rocks_only,forward_x,forward_y,forward_z,"
           "rocks,architecture,radius0,radius1,radius2,drawn_two_k,drawn_four_k,"
           "rebuilds,bypassed,inspected,retained,detached,grid_ms,draw_ms,busy,predicted_full,audited,audit_miss,"
           "output_hits,identical,rechecked,page_limit,deferred,props_only,props\n";
    out << std::fixed << std::setprecision(6);
    for (const auto& r : data_->rows) {
        const auto& c = r.counts;
        out << p.id << ',' << p.seed << ',' << p.world << ',' << p.x << ',' << p.y << ',' << p.ring << ','
            << p.pairs << ',' << p.length << ',' << r.step.block << ',' << r.step.sample << ',' << r.frame << ','
            << r.step.active << ',' << r.interval << ',' << r.cpu << ',' << r.gpu << ',' << r.local << ','
            << c.original << ',' << c.cut << ',' << c.replaced << ',' << c.saved << ',' << c.uploaded << ','
            << c.overflow << ',' << c.ready << ',' << c.fallback << ',' << c.indexBytes << ',' << c.stageBytes << ','
            << c.nativeBytes << ',' << c.workingBytes << ',' << p.mask << ',' << unsigned(p.route) << ','
            << p.warmup << ',' << p.settle << ',' << c.candidates << ',' << c.eligible << ',' << c.eligibleTriangles
            << ',' << c.refreshed << ',' << c.rejectedSource << ',' << c.fullViews << ',' << c.twoK << ',' << c.fourK
            << ',' << c.maxDimension << ',' << c.skipped << ',' << c.generationChanges << ',' << c.gridCount << ','
            << c.invalidated << ',' << c.mismatch << ',' << c.cellX << ',' << c.cellY << ',' << c.cameraX << ','
            << c.cameraY << ',' << c.cameraZ << ',' << c.generation << ',' << p.rocksOnly << ','
            << c.forwardX << ',' << c.forwardY << ',' << c.forwardZ << ','
            << c.rocks << ',' << c.architecture << ',' << c.byRadius[0] << ',' << c.byRadius[1] << ','
            << c.byRadius[2] << ',' << c.drawnTwoK << ',' << c.drawnFourK << ','
            << c.rebuilds << ',' << c.bypassed << ',' << c.inspected << ',' << c.retained << ','
            << c.detached << ',' << c.gridMs << ',' << c.drawMs << ',' << c.busy << ',' << c.predictedFull << ','
            << c.audited << ',' << c.auditMiss << ',' << c.outputHits << ',' << c.identical << ','
            << c.rechecked << ',' << c.pageLimit << ',' << c.deferred << ',' << p.propsOnly << ',' << c.props << '\n';
    }
    out.close();
    if (!out) return false;
    std::filesystem::rename(tmp, file);
    return true;
}
} // namespace snan::skse::activecell
