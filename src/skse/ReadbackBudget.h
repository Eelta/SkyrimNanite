#pragma once
#include <chrono>
#include <d3d11.h>
#include <thread>

namespace snan::skse {
// Optional staging copies must be decoded now or left to the native renderer.
// Share the budget across a whole shadow rebuild or trace, never per mesh.
class ReadbackBudget {
    using Clock = std::chrono::steady_clock;
    Clock::duration remaining_ = std::chrono::milliseconds(500);

  public:
    template<class Context, class Now = decltype(&Clock::now)>
    bool Map(Context* context, ID3D11Resource* staging, D3D11_MAPPED_SUBRESOURCE& mapped,
             Now now = Clock::now) {
        if (remaining_ <= Clock::duration::zero()) return false;
        auto poll = [&] { return context->Map(staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped); };
        auto result = poll();
        if (result != DXGI_ERROR_WAS_STILL_DRAWING) return SUCCEEDED(result);
        const auto start = now();
        context->Flush();
        while (now() - start < remaining_) {
            std::this_thread::yield();
            result = poll();
            if (result != DXGI_ERROR_WAS_STILL_DRAWING) break;
        }
        remaining_ -= now() - start;
        return SUCCEEDED(result);
    }
};
} // namespace snan::skse
