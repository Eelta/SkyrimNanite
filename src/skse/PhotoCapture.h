#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>

namespace snan::viewer { struct ExternalRenderParams; }
namespace snan::world { struct ParentCatalog; }
namespace snan::skse { struct SkyrimFrameSnapshot; }

namespace snan::skse::photo {
// One synchronous main render callback. An aborted draw never publishes a
// spot.json marker, and no screenshot or readback is taken in the destructor.
class SpotCapture {
  public:
    SpotCapture() = default;
    ~SpotCapture() noexcept;
    SpotCapture(const SpotCapture&) = delete;
    SpotCapture& operator=(const SpotCapture&) = delete;

    void Begin(const std::filesystem::path& logDir, const SkyrimFrameSnapshot& frame,
               const viewer::ExternalRenderParams& params, bool full, bool finer,
               const world::ParentCatalog* parents = nullptr, std::span<const std::uint32_t> visibility = {});
    void Finish(const SkyrimFrameSnapshot& frame, const viewer::ExternalRenderParams& params);
    [[nodiscard]] std::string Name() const { return name_; }

  private:
    std::filesystem::path directory_;
    std::string name_, metadata_;
    const SkyrimFrameSnapshot* source_{};
    std::uint64_t frame_{};
    std::uint32_t world_{}, width_{}, height_{};
    unsigned written_{};
    bool savedVisibility_{};
};
} // namespace snan::skse::photo
