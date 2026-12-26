#pragma once

#include "tools/StandaloneAdapter.h"
#include <d3d11.h>
#include <wrl/client.h>
#include <filesystem>

namespace snan::viewer
{
    // Optional process-local selection for multi-GPU test machines. Never fall
    // back to the default adapter if the requested hardware is missing.
    inline HRESULT CreateStandaloneDevice(UINT& flags, ID3D11Device** device, ID3D11DeviceContext** context)
    {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        const auto selection = tools::SelectStandaloneAdapter(adapter);
        if (FAILED(selection))
            return selection;
        const auto driver = adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;
        const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        auto create = [&](UINT start) {
            return D3D11CreateDevice(adapter.Get(), driver, nullptr, flags, levels + start, 2 - start,
                D3D11_SDK_VERSION, device, nullptr, context);
        };
        auto tryLevels = [&] {
            const HRESULT hr = create(0);
            return hr == E_INVALIDARG ? create(1) : hr;
        };
        HRESULT hr = tryLevels();
        if (FAILED(hr) && (flags & D3D11_CREATE_DEVICE_DEBUG)) {
            flags &= ~static_cast<UINT>(D3D11_CREATE_DEVICE_DEBUG);
            hr = tryLevels();
        }
        return hr;
    }

    // Standalone benchmarks can travel with a matching Shaders directory. The
    // game supplies its own path to InitializeExternal and never uses this lookup.
    inline std::filesystem::path StandaloneShaders(const std::filesystem::path& source)
    {
        wchar_t executable[32768];
        const DWORD length = GetModuleFileNameW(nullptr, executable, ARRAYSIZE(executable));
        if (length && length < ARRAYSIZE(executable)) {
            const auto shaders = std::filesystem::path(executable).parent_path() / L"Shaders";
            std::error_code ec;
            if (std::filesystem::is_directory(shaders, ec))
                return shaders;
        }
        return source;
    }
}
