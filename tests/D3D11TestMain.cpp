// Entry point of every test program that can make a D3D11 device. It applies the switches in StandaloneD3D11.h
// before the first test, so a program started by hand is as safe as one started by CTest.
#include "viewer/StandaloneD3D11.h"
#include <catch2/catch_session.hpp>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cwchar>

namespace
{
    // Read once at the start. No test can open the way to the display driver later.
    bool allowHardware = false, allowDebug = false;
    std::atomic<unsigned> softwareDevices, hardwareDevices, debugDevices, refused;

    void Set(const wchar_t* name, const wchar_t* value)
    {
        if (!value && !GetEnvironmentVariableW(name, nullptr, 0)) return;
        if (SetEnvironmentVariableW(name, value)) return;
        std::fwprintf(stderr, L"Cannot set %ls. No tests run.\n", name);
        std::exit(1);
    }
}

// Replaces the import from d3d11.lib for all code linked into this program, including the texture baker and tests
// that call D3D11 themselves. What the switches do not allow fails here with the error of a PC that has no such device.
HRESULT WINAPI D3D11CreateDevice(IDXGIAdapter* adapter, D3D_DRIVER_TYPE type, HMODULE software, UINT flags,
    const D3D_FEATURE_LEVEL* levels, UINT levelCount, UINT sdk, ID3D11Device** device, D3D_FEATURE_LEVEL* level,
    ID3D11DeviceContext** context)
{
    const bool warp = type == D3D_DRIVER_TYPE_WARP, debug = (flags & D3D11_CREATE_DEVICE_DEBUG) != 0;
    if ((!warp && !allowHardware) || (debug && !allowDebug)) {
        ++refused;
        std::fprintf(stderr, "[d3d11] Refused a %s device%s. Set SNAN_TEST_D3D11_%s=1 to allow it.\n",
            warp ? "software" : "hardware", debug ? " with the debug layer" : "", !warp && !allowHardware ? "HW" : "DEBUG");
        return !warp && !allowHardware ? DXGI_ERROR_UNSUPPORTED : DXGI_ERROR_SDK_COMPONENT_MISSING;
    }
    static const auto create = [] {
        const auto library = LoadLibraryExW(L"d3d11.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return library ? reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(library, "D3D11CreateDevice")) : nullptr;
    }();
    if (!create) return E_NOINTERFACE;
    const HRESULT hr = create(adapter, type, software, flags, levels, levelCount, sdk, device, level, context);
    if (SUCCEEDED(hr)) {
        ++(warp ? softwareDevices : hardwareDevices);
        debugDevices += debug;
    }
    return hr;
}

int main(int argc, char* argv[])
{
#ifdef SNAN_HARDWARE_TESTS
    allowHardware = snan::viewer::TestSwitch(L"SNAN_TEST_D3D11_HW");
#else
    allowHardware = false;
#endif
    allowDebug = snan::viewer::TestSwitch(L"SNAN_TEST_D3D11_DEBUG");
    snan::viewer::standaloneWarpOnly = !allowHardware;
    // CTest sets the software switch for every suite. An explicit request for hardware wins.
    Set(L"SNAN_TEST_D3D11_WARP", allowHardware ? nullptr : L"1");
    if (!allowHardware) {
        // The texture baker has its own switch, which refuses a named adapter.
        Set(L"SNAN_ADAPTER", nullptr);
        Set(L"SNAN_ATLAS_WARP", L"1");
    } else if (allowDebug) {
        std::fputs("[d3d11] Many debug devices on the display adapter have crashed the NVIDIA driver (0x116).\n", stderr);
    }
    const int result = Catch::Session().run(argc, argv);
    if (softwareDevices + hardwareDevices + refused)
        std::fprintf(stderr, "[d3d11] Devices made: %u software, %u hardware, %u of them with the debug layer. Refused: %u.\n",
            softwareDevices.load(), hardwareDevices.load(), debugDevices.load(), refused.load());
    return result;
}
