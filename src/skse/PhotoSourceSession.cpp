#include "PhotoSourceSession.h"
#include "pipeline/ProfileSources.h"
#include <dxgi1_4.h>
#include <spdlog/spdlog.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace snan::skse::photo {
namespace {
using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;
std::uint64_t budgetBytes(ID3D11Device* device) {
    constexpr std::uint64_t limit = 1536ull << 20, margin = 512ull << 20;
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIAdapter3> monitor;
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) || FAILED(dxgi->GetAdapter(&adapter)) ||
        FAILED(adapter.As(&monitor)) || FAILED(monitor->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
        throw std::runtime_error("Cannot check video memory. Atlas active.");
    if (info.CurrentUsage + margin >= info.Budget)
        throw std::runtime_error("Low video memory. Atlas active.");
    return std::min(limit, info.Budget - info.CurrentUsage - margin);
}
} // namespace

struct SourceSession::Job {
    viewer::PhotoSources textures;
    TextureStatus result{};
    std::atomic_bool done{};
};

void SourceSession::Reset() noexcept {
    if (worker_.joinable()) worker_.request_stop();
    job_.reset();
    cells_.clear();
    conditions_.clear();
    if (survey_) {
        survey_->draw.opaqueDSV.Reset();
        survey_->draw.opaqueDepth.Reset();
    }
    width_ = height_ = 0;
    surveyedNativeDetail_ = false;
    status_ = {};
}
void SourceSession::Shutdown() {
    Reset();
    if (worker_.joinable()) worker_.join();
    survey_.reset();
    sourceShaders_ = {};
}
void SourceSession::Fail(const char* message) noexcept {
    // The message may belong to the job being released.
    TextureStatus failure{TextureState::Failed};
    std::snprintf(failure.error, sizeof(failure.error), "%.108s", message);
    Reset();
    status_ = failure;
    spdlog::warn("[PhotoDDS] {}", status_.error);
}
bool SourceSession::SameView(const viewer::ExternalRenderParams& p, std::span<const std::uint32_t> conditions) const noexcept {
    // Allow slight idle sway. Re-survey after turning to another hillside or
    // crossing a cell. Jitter is deliberately absent from this comparison.
    // Anisotropic leaf filtering can require a finer source mip. A survey
    // covering the larger demand can still serve the regular sample path.
    if ((p.nativeDetail && !surveyedNativeDetail_) ||
        width_ != p.rtWidth || height_ != p.rtHeight || !std::ranges::equal(cells_, p.cellVisibleBitmask) ||
        !std::ranges::equal(conditions_, conditions))
        return false;
    const auto& cam = p.cameraWorldPos;
    if (std::max({std::abs(eye_.x - cam.x), std::abs(eye_.y - cam.y), std::abs(eye_.z - cam.z)}) > 64.f)
        return false;
    for (int y = 0; y < 3; ++y)
        for (int x : {0, 1, 3})
            if (std::abs(projection_.m[y][x] - p.viewProjUnjittered.m[y][x]) > .025f) return false;
    return true;
}

void SourceSession::BeforeDraw(viewer::ExternalRenderParams& p, ID3D11DeviceContext* context, bool requested,
                               const fs::path& shaders, std::span<const std::uint32_t> conditions) noexcept try {
    p.photoTextures = nullptr;
    if (!p.fullGeometry || !context || p.isWaterReflection) {
        if (width_ || status_.state != TextureState::Off) Reset();
        return;
    }
    if (width_ && !SameView(p, conditions)) {
        if (requested) return Fail("View or detail changed. Press Ctrl+Shift+F4 to reload textures.");
        Reset();
    }
    if (!requested) {
        // Allow instant atlas/source A/B at this exact shot, even on a
        // rotating drive. Leaving full geometry releases the GPU resources.
        if (status_.state != TextureState::Ready) {
            if (width_ || status_.state != TextureState::Off) Reset();
        }
        return;
    }
    if (status_.state == TextureState::Failed) return;
    if (job_) {
        if (!job_->done.load(std::memory_order_acquire)) return;
        if (job_->result.state != TextureState::Ready) return Fail(job_->result.error);
        // Only completed jobs can publish shaders. The shader code is the
        // same for every view on this device, unlike the texture resources.
        if (!sourceShaders_[0]) sourceShaders_ = job_->textures.draw.ps;
        status_ = job_->result;
        p.photoTextures = &job_->textures.draw;
        return;
    }
    status_.state = TextureState::Loading;
    if (worker_.joinable()) {
        // Only one source loader may own a large allocation. A second
        // request waits on frames, never on a thread join in the draw hook.
        if (WaitForSingleObject(worker_.native_handle(), 0) != WAIT_OBJECT_0) return;
        worker_.join();
    }
    if (!survey_) {
        ComPtr<ID3D11Device> device;
        context->GetDevice(&device);
        D3D11_FEATURE_DATA_THREADING caps{};
        if ((device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED) ||
            FAILED(device->CheckFeatureSupport(D3D11_FEATURE_THREADING, &caps, sizeof(caps))) ||
            !caps.DriverConcurrentCreates)
            return Fail("Background texture upload unavailable. Atlas active.");
        auto survey = std::make_unique<viewer::PhotoSurvey>();
        survey->Prepare(device.Get(), shaders);
        survey_ = std::move(survey);
    }
    width_ = p.rtWidth;
    height_ = p.rtHeight;
    surveyedNativeDetail_ = p.nativeDetail;
    eye_ = p.cameraWorldPos;
    projection_ = p.viewProjUnjittered;
    cells_.assign(p.cellVisibleBitmask.begin(), p.cellVisibleBitmask.end());
    conditions_.assign(conditions.begin(), conditions.end());
    survey_->Clear(context, p.rtWidth, p.rtHeight);
    p.photoTextures = &survey_->draw;
} catch (const std::exception& e) {
    Fail(e.what());
}

void SourceSession::AfterDraw(const viewer::ExternalRenderParams& p, ID3D11DeviceContext* context,
                              std::shared_ptr<const viewer::PhotoCatalog> catalog, const fs::path& dataDir,
                              const fs::path& cache, unsigned world, const std::vector<std::string>& full,
                              const std::vector<std::string>& light) noexcept try {
    if (!survey_ || p.photoTextures != &survey_->draw) return;
    if (!catalog || !world || !context) return Fail("Missing photo source catalog. Atlas active.");
    const auto demand = survey_->Read(context);
    survey_->draw.opaqueDSV.Reset();
    survey_->draw.opaqueDepth.Reset();
    const auto count = std::ranges::count_if(demand, [](UINT n) { return n != 0; });
    if (!count) return Fail("No visible distant textures in this view. Atlas active.");
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    const auto budget = budgetBytes(device.Get());
    job_ = std::make_shared<Job>();
    job_->textures.draw.ps = sourceShaders_;
    spdlog::info("[PhotoDDS] requesting {} maps at ({:.1f},{:.1f},{:.1f}), budget={} MiB",
                 count, eye_.x, eye_.y, eye_.z, budget >> 20);
    worker_ = std::jthread([job = job_, device, catalog = std::move(catalog), dataDir, cache, full, light,
                            demand, world, budget](std::stop_token stop) {
        const auto start = std::chrono::steady_clock::now();
        auto& result = job->result;
        try {
            const auto sources = pipeline::LoadProfileSources(cache / "world.ssrc");
            if (sources.world != world) throw std::runtime_error("Source world changed");
            const auto data = dataDir.parent_path().parent_path().parent_path();
            pipeline::CheckLiveSources(sources, data, full, light, stop);
            if (stop.stop_requested()) return;
            world::VirtualFileSystem vfs;
            vfs.MountLooseRoot(data);
            for (const auto& file : sources.archives) {
                if (stop.stop_requested()) return;
                const auto name = std::u8string(reinterpret_cast<const char8_t*>(file.path.data()), file.path.size());
                vfs.MountArchive(data / fs::path(name));
            }
            auto& maps = job->textures;
            maps.Build(device.Get(), dataDir / "Shaders", *catalog, demand, vfs, budget, stop);
            if (stop.stop_requested()) return;
            result = {TextureState::Ready, maps.loaded, maps.requested, UINT((maps.payloadBytes + 1048575) >> 20)};
            spdlog::info("[PhotoDDS] loaded={}/{} normals={} fullChains={} banks={} originalMiB={:.1f} "
                         "readMiB={:.1f} residentMiB={:.1f} time={:.2f}s", maps.loaded, maps.requested, maps.normals, maps.fullChains,
                         maps.draw.banks.size(), maps.originalBytes / 1048576., maps.readBytes / 1048576., maps.payloadBytes / 1048576.,
                         std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
        } catch (const std::exception& e) {
            result.state = TextureState::Failed;
            std::snprintf(result.error, sizeof(result.error), "%.90s. Atlas active.", e.what());
        }
        job->done.store(true, std::memory_order_release);
    });
} catch (const std::exception& e) {
    Fail(e.what());
}
} // namespace snan::skse::photo
