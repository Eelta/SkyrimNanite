#pragma once
#include "world/TerrainShadow.h"
#include <DirectXMath.h>
#include <d3d11.h>
#include <memory>

namespace snan::viewer {
// At sunset the engine can hold the sun on the horizon while the weather
// still supplies strongly coloured direct light. Fade that excess below
// the distant shadow map's minimum elevation. Keep the tint and leave
// neutral light and blue moonlight alone.
DirectX::XMFLOAT3 HorizonSunlight(DirectX::XMFLOAT3 color, float height) noexcept;

// One worker per uploaded world. A background thread receives a normalized sun
// direction and returns CPU height data. Only the rendering thread uses D3D.
class TerrainLighting {
public:
    TerrainLighting(world::TerrainHeightfield field, bool synchronous, world::TerrainHeightfield casters = {});
    ~TerrainLighting();
    TerrainLighting(const TerrainLighting&) = delete;
    TerrainLighting& operator=(const TerrainLighting&) = delete;

    struct Binding {
        DirectX::XMFLOAT4 scaleBias{};
        float blend{};
        ID3D11ShaderResourceView* current{};
        ID3D11ShaderResourceView* previous{};
    };
    // A zero binding leaves the engine lighting intact. Offline replay can
    // request synchronous generation so even the first recorded frame is valid.
    Binding Prepare(ID3D11Device* device, const DirectX::XMFLOAT3& towardSun) noexcept;

    // Resident, unshadowed LAND heights, lazily exposed only to the grass pass.
    ID3D11ShaderResourceView* GrassHeights(ID3D11Device* device) noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
};
} // namespace snan::viewer
