#pragma once

#include "RuntimeBackend.h"

namespace snan::skse {
// Record only the identities of the verified pass. No COM reference or
// scene data survives a frame. A resize, skipped pass, or load invalidates
// the prediction that the engine will supply image-space fog this frame.
struct ImageFogHistory {
    std::uint64_t frame{};
    std::uint32_t world{};
    std::uintptr_t color{}, depth{}, postZ{};
    float width{}, height{};
    bool nativeReverse{};

    static ImageFogHistory Candidate(const SkyrimFrameSnapshot& f, bool dry, bool validFog,
                                     bool nativeReverse = false) noexcept {
        const auto& v = f.viewport;
        // The D24 repair reads a full-sized backdrop. CS uses its own image
        // pass directly, which can cover just the current DRS viewport.
        const bool validSize = nativeReverse ?
            v.Width > 0 && v.Height > 0 && v.Width <= float(f.rtWidth) && v.Height <= float(f.rtHeight) :
            v.Width == float(f.rtWidth) && v.Height == float(f.rtHeight);
        if (!dry || !validFog || f.isWaterReflectionPass || !f.settings.enabled || !f.settings.matchImageFog ||
            !f.settings.repairWaterHorizon || !f.settings.syncMainCopies || f.settings.debugMode != 0 ||
            !f.mainRTV || !f.mainDSV || !f.depthSRV || !f.postZCopyDSV || !f.worldspaceFormId ||
            !f.rtWidth || !f.rtHeight || v.TopLeftX != 0 || v.TopLeftY != 0 || v.MinDepth != 0 || v.MaxDepth != 1 ||
            !validSize)
            return {};
        return {f.frameNumber, f.worldspaceFormId, reinterpret_cast<std::uintptr_t>(f.mainRTV),
                reinterpret_cast<std::uintptr_t>(f.mainDSV), reinterpret_cast<std::uintptr_t>(f.postZCopyDSV),
                v.Width, v.Height, nativeReverse};
    }

    bool Follows(const ImageFogHistory& verified) const noexcept {
        return world && world == verified.world && frame > verified.frame && frame - verified.frame == 1 &&
               color == verified.color && depth == verified.depth && postZ == verified.postZ &&
               width == verified.width && height == verified.height && nativeReverse == verified.nativeReverse;
    }
};
} // namespace snan::skse
