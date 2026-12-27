#pragma once
// Resolves private surfaces into the installed Community Shaders opaque G-buffer.
// Compile against the installed headers at startup. No host shaders are distributed.
#include <d3d11.h>
#include <wrl/client.h>
#include <array>
#include <cstddef>
#include <DirectXMath.h>

namespace snan::viewer
{
    // Captured in the middle of the host's opaque pass, before any state guard replaces its bindings.
    struct NativeLightingInputs
    {
        template <class T> using ComPtr = Microsoft::WRL::ComPtr<T>;
        std::array<ID3D11RenderTargetView*, 8> targets{};
        std::array<ComPtr<ID3D11ShaderResourceView>, 128> textures;
        std::array<ComPtr<ID3D11Buffer>, 14> constants;

        void Capture(ID3D11DeviceContext& context);
    };

    struct NativeResolveConstants
    {
        DirectX::XMFLOAT4X4 invViewProjRel, skyViewProjRel;
        std::array<DirectX::XMFLOAT4, 3> ambient;
        float viewportOrigin[2], viewportSize[2];
        float sourceScale[2], minDepth, maxDepth;
        DirectX::XMFLOAT3 sunDirection;
        float emissionScale;
        DirectX::XMFLOAT3 sunColor;
        float specularScale;
        float grassBrightnessScale;
        float pad[3];
    };
    static_assert(offsetof(NativeResolveConstants, grassBrightnessScale) == 240);
    static_assert(sizeof(NativeResolveConstants) == 256);
}
