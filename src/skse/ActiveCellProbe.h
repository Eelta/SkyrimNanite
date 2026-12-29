#pragma once

#include <cstdint>
#include <string_view>

struct ID3D11DeviceContext;
namespace RE { class BSRenderPass; }

namespace snan::skse::activecell {
struct Target {
    unsigned id{}, form{}, triangles{}, cull{};
    bool paired{};
    float maxPixels{};
    bool once{}, contour{}, facing{}, specular{};

    bool SetPairedMode(std::string_view action) noexcept {
        paired = once = contour = facing = specular = false;
        constexpr std::string_view suffix = "+specular";
        const bool retain = action.ends_with(suffix);
        if (retain) action.remove_suffix(suffix.size());
        const bool lock = action == "contour" || action == "contourOnce";
        const bool leaves = action == "facing" || action == "facingOnce";
        if ((!lock && !leaves && action != "depth" && action != "once") ||
            (lock && maxPixels == 0) || (leaves && (cull != 3 || maxPixels != 0)) ||
            cull > 3 || !(maxPixels >= 0 && maxPixels <= 4096)) return false;
        paired = true;
        specular = retain;
        contour = lock;
        facing = leaves;
        once = action == "once" || action == "contourOnce" || action == "facingOnce";
        return true;
    }

    bool operator==(const Target&) const = default;
};

struct Owner {
    // Form IDs only. A draw has no borrowed game reference to release.
    unsigned ref{}, base{};
    unsigned radius{};
    bool rock{}, eligible{};
    unsigned mode{}; // Non-normal owners are logged only for depth pairing.
    bool traceOnly{};
    std::string_view model{}; // Owned by this frame's census.
};

// Valid only during an observed SetupAndDrawPass on the render thread.
// A recursive or unrelated setup must hide the enclosing scope.
class Scope {
public:
    Scope(RE::BSRenderPass* pass, Owner owner, std::uint32_t technique) noexcept;
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
    ~Scope();
    static bool Active() noexcept { return current != nullptr; }
    inline static thread_local Scope* current{};

    RE::BSRenderPass* pass;
    Owner owner;
    std::uint32_t technique;
    unsigned calls{};
private:
    Scope* previous;
};

bool Install();
// Cell and loading callbacks can arrive off the renderer thread. They
// publish invalidation only. The render thread owns all resource release.
void Invalidate(bool attachments = true) noexcept;
std::uint64_t Generation() noexcept;
std::uint64_t Attachment() noexcept;
void Synchronize() noexcept;
void Reset() noexcept;
bool Completed(unsigned id) noexcept;
bool Confirm(std::uint64_t frame) noexcept;
void Begin(ID3D11DeviceContext* context, std::uint64_t frame, unsigned request, Target target,
           std::uint64_t generation);
void Boundary(bool before);
void End();
} // namespace snan::skse::activecell
