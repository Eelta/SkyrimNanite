#include "viewer/TerrainLighting.h"
#include <wrl/client.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace snan::viewer {
namespace {
using Sun = std::array<float, 3>;
using Clock = std::chrono::steady_clock;
using Microsoft::WRL::ComPtr;
struct Mask {
    Sun sun;
    std::vector<std::uint16_t> heights;
};

float DeltaSq(const Sun& a, const Sun& b) noexcept {
    const auto x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return x * x + y * y + z * z;
}

// Limit drift to about 60 world units over a 200k-unit line of sight.
// A time jump must discard the old shadow, even if a worker is still busy.
constexpr float updateSq = .0003f * .0003f;
constexpr float discontinuitySq = .006f * .006f;
constexpr float fadeSeconds = .12f;
// The game keeps its sunlight on while the sun touches the horizon, and shadows every loaded cell.
// Sweep from this height then (about 4 degrees), so valleys go dark and only high peaks still glow.
constexpr float lowestSun = .07f;
}

DirectX::XMFLOAT3 HorizonSunlight(DirectX::XMFLOAT3 color, float height) noexcept {
    constexpr float shadowStart = .04f; // DistantSun and DistantSun.hlsli
    if (height >= shadowStart || color.x <= color.y || color.y <= color.z || color.z < 0.f) return color;
    // Only attenuate amber light. This component peaks when green is
    // midway between red and blue and goes to zero at either hue boundary.
    const float amber = 2.f * std::min(color.x - color.y, color.y - color.z);
    const float t = std::clamp(height / shadowStart, 0.f, 1.f);
    const float scale = std::lerp(1.f - amber / color.x, 1.f, t * t * (3.f - 2.f * t));
    return {color.x * scale, color.y * scale, color.z * scale};
}

struct TerrainLighting::State {
    const world::TerrainHeightfield field;
    const world::TerrainHeightfield casters;
    std::mutex mutex;
    std::condition_variable_any changed;
    std::optional<Sun> request;
    std::optional<Mask> completed;
    Sun submitted{}, visible{};
    Clock::time_point start{};
    ComPtr<ID3D11ShaderResourceView> current, previous, grassHeights;
    bool triedGrassHeights{};
    std::jthread worker; // Last member, stopped and joined before any data it uses is destroyed.

    const world::TerrainHeightfield& Horizon() const noexcept {
        return casters.samples.empty() ? field : casters;
    }

    State(world::TerrainHeightfield source, bool synchronous, world::TerrainHeightfield shadows)
        : field(std::move(source)), casters(std::move(shadows)) {
        if (!synchronous) {
            worker = std::jthread([this](std::stop_token stop) {
                while (!stop.stop_requested()) {
                    Mask mask;
                    {
                        std::unique_lock lock(mutex);
                        if (!changed.wait(lock, stop, [this] { return request.has_value(); })) return;
                        mask.sun = *request;
                        request.reset();
                    }
                    try {
                        world::BuildTerrainSunMask(Horizon(), mask.sun, mask.heights);
                    } catch (...) {
                        // The optional shadow must never take down a loaded world.
                        mask.heights.clear();
                    }
                    std::lock_guard lock(mutex);
                    completed = std::move(mask);
                }
            });
        }
    }

    std::optional<Mask> Update(Sun sun) {
        const bool needed = DeltaSq(sun, submitted) >= updateSq;
        if (!worker.joinable()) {
            if (!needed) return {};
            Mask mask{sun, {}};
            world::BuildTerrainSunMask(Horizon(), sun, mask.heights);
            submitted = sun;
            return mask;
        }
        std::unique_lock lock(mutex, std::try_to_lock);
        if (!lock) return {};
        if (needed) {
            submitted = sun;
            request = sun;
            changed.notify_one();
        }
        return std::exchange(completed, std::nullopt);
    }

    ComPtr<ID3D11ShaderResourceView> HeightView(
        ID3D11Device* device, const std::vector<std::uint16_t>& samples) const noexcept {
        if (samples.empty() || samples.size() != size_t(field.width) * field.height) return {};
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = field.width;
        desc.Height = field.height;
        desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.Format = DXGI_FORMAT_R16_UNORM;
        D3D11_SUBRESOURCE_DATA init{samples.data(), desc.Width * 2u, 0};
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11ShaderResourceView> view;
        if (FAILED(device->CreateTexture2D(&desc, &init, &texture)) ||
            FAILED(device->CreateShaderResourceView(texture.Get(), nullptr, &view))) return {};
        return view;
    }

    bool Upload(ID3D11Device* device, const Mask& mask, Clock::time_point now) {
        auto view = HeightView(device, mask.heights);
        if (!view) return false;
        previous = std::move(current);
        if (!worker.joinable() || DeltaSq(mask.sun, visible) > discontinuitySq)
            previous.Reset();
        current = std::move(view);
        visible = mask.sun;
        start = now;
        return true;
    }
};

TerrainLighting::TerrainLighting(world::TerrainHeightfield field, bool synchronous, world::TerrainHeightfield casters)
    : state_(std::make_unique<State>(std::move(field), synchronous, std::move(casters))) {}
TerrainLighting::~TerrainLighting() = default;

ID3D11ShaderResourceView* TerrainLighting::GrassHeights(ID3D11Device* device) noexcept {
    auto& s = *state_;
    if (device && !s.triedGrassHeights) {
        s.triedGrassHeights = true;
        s.grassHeights = s.HeightView(device, s.field.samples);
    }
    return s.grassHeights.Get();
}

TerrainLighting::Binding TerrainLighting::Prepare(ID3D11Device* device, const DirectX::XMFLOAT3& towardSun) noexcept try {
    auto& s = *state_;
    const Sun sun{towardSun.x, towardSun.y, towardSun.z > -.2f ? std::max(towardSun.z, lowestSun) : towardSun.z};
    if (!device || !(sun[2] > 0) || !std::isfinite(DeltaSq(sun, {})) ||
        (sun[0] == 0 && sun[1] == 0)) return {};
    const auto now = Clock::now();
    if (auto result = s.Update(sun); result && DeltaSq(result->sun, sun) <= discontinuitySq) {
        if (!s.Upload(device, *result, now)) {
            s.current.Reset();
            s.previous.Reset();
            return {};
        }
    }
    if (!s.current || DeltaSq(s.visible, sun) > discontinuitySq) return {};
    const float t = std::chrono::duration<float>(now - s.start).count() / fadeSeconds;
    if (t >= 1.f) s.previous.Reset();
    const auto& f = s.field;
    const float sx = 1.f / (float(f.width) * world::TerrainSpacing);
    const float sy = 1.f / (float(f.height) * world::TerrainSpacing);
    return {{sx, sy, (.5f * world::TerrainSpacing - f.originX) * sx,
                     (.5f * world::TerrainSpacing - f.originY) * sy},
            s.previous ? t : 1.f, s.current.Get(), s.previous ? s.previous.Get() : s.current.Get()};
} catch (...) {
    return {};
}
} // namespace snan::viewer
