#pragma once

#include "core/StaticMeshCut.h"
#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>

struct ID3D11DeviceContext;

namespace snan::skse::activecell {
struct Bindings;
struct Ready;

// Values passed to active::Project before normalizing its planes. Record
// renderer and shape state only. No shader data or resource identities.
struct SurveyProjection {
    active::Plane x{}, y{}, w{}, z{};
    active::Point eye{};
    float width{}, height{}, pad{}, maxDepth{};
    std::array<float, 13> world{};
    unsigned vertices{};
};

// Untimed diagnostic only. Up to two extra draws suppress all color writes
// and use a read-only EQUAL test. The original draw still runs exactly once.
class CoverageAudit {
public:
    enum class Mode { CompareCuts, NativeVisibility };
    struct Stamp {
        std::uint64_t frame{};
        unsigned reference{}, base{}, radius{}, nativeIndices{}, run{}, series{};
    };
    struct Totals {
        unsigned attempted{}, submitted{}, completed{}, failed{}, invalid{}, visible{}, empty{};
        std::uint64_t samples{}, kept{}, omitted{};
    };

    CoverageAudit();
    ~CoverageAudit();
    CoverageAudit(const CoverageAudit&) = delete;
    CoverageAudit& operator=(const CoverageAudit&) = delete;

    bool Open(ID3D11DeviceContext& context, Mode mode = Mode::CompareCuts);
    // A visibility survey brackets only the native call. Its results never
    // enter the decision to substitute a later draw.
    bool Observe(Stamp stamp, const Bindings& bindings, const SurveyProjection& projection) noexcept;
    // False leaves the native call to the caller. Never returns false after
    // making the real draw. Omitted must be the exact native complement.
    // A full positive control repeats the native buffer with writes masked.
    bool Record(Stamp stamp, const Bindings& bindings, const Ready& cut,
                std::span<const std::uint16_t> omitted) noexcept;
    bool Poll() noexcept;
    const Totals& Stats() const noexcept;
    bool Write(const std::filesystem::path& file) const;

private:
    struct Data;
    std::unique_ptr<Data> data_;
};
} // namespace snan::skse::activecell
