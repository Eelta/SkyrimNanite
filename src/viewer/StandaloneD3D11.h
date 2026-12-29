#pragma once

#include "tools/StandaloneAdapter.h"
#include <d3d11.h>
#include <wrl/client.h>
#include <filesystem>

namespace snan::viewer
{
    // Shared by the test executable, viewer --warp, and statically linked renderer.
    // Set once at process startup. The SKSE renderer uses the game's device.
    inline bool standaloneWarpOnly = false;

    inline bool TestSwitch(const wchar_t* name)
    {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(name, value, ARRAYSIZE(value)) == 1 && value[0] == L'1';
    }

    // Test suites make dozens of devices. As debug devices on the display adapter
    // they exhausted the NVIDIA driver and stopped the PC (0x116), so tests get
    // software devices (WARP) without the debug layer. Every test program sets
    // standaloneWarpOnly and SNAN_TEST_D3D11_WARP=1 unless built with
    // SNAN_HARDWARE_TESTS=ON and SNAN_TEST_D3D11_HW=1.
    // With neither switch set, the viewer and tools choose as before.
    struct StandaloneChoice
    {
        bool software = false;
        UINT flags = 0;
    };
    inline StandaloneChoice ChooseStandaloneDevice(UINT flags)
    {
        const bool hardware = TestSwitch(L"SNAN_TEST_D3D11_HW");
        const bool software = !hardware && TestSwitch(L"SNAN_TEST_D3D11_WARP");
        if ((hardware || software) && !TestSwitch(L"SNAN_TEST_D3D11_DEBUG"))
            flags &= ~static_cast<UINT>(D3D11_CREATE_DEVICE_DEBUG);
        return { software, flags };
    }

    // Optional process-local selection for multi-GPU test machines. Never fall
    // back to the default adapter if the requested hardware is missing.
    inline HRESULT CreateStandaloneDevice(UINT& flags, ID3D11Device** device, ID3D11DeviceContext** context)
    {
        auto choice = ChooseStandaloneDevice(flags);
        if (standaloneWarpOnly) {
            choice.software = true;
            if (!TestSwitch(L"SNAN_TEST_D3D11_DEBUG"))
                choice.flags &= ~static_cast<UINT>(D3D11_CREATE_DEVICE_DEBUG);
        }
        flags = choice.flags;
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        if (!choice.software) {
            const auto selection = tools::SelectStandaloneAdapter(adapter);
            if (FAILED(selection))
                return selection;
        }
        const auto driver = choice.software ? D3D_DRIVER_TYPE_WARP :
            adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;
        const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        auto create = [&](UINT start) {
            return D3D11CreateDevice(adapter.Get(), driver, nullptr, flags, levels + start, 2 - start,
                D3D11_SDK_VERSION, device, nullptr, context);
        };
        const HRESULT hr = create(0);
        return hr == E_INVALIDARG ? create(1) : hr;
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
