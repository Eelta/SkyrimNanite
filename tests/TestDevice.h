#pragma once

#include "viewer/StandaloneD3D11.h"
#include <catch2/catch_test_macros.hpp>
#include <string>

// Devices for tests. See StandaloneD3D11.h for the switches and D3D11TestMain.cpp for the defaults.
namespace snan::test
{
    inline bool HardwareTests() { return viewer::TestSwitch(L"SNAN_TEST_D3D11_HW"); }

    // Returns the flags of the new device. The debug flag is gone if that layer is off or not installed.
    // Only a PC without the requested adapter skips. Every Windows has the software device, so there a failure is real.
    inline UINT MakeDevice(Microsoft::WRL::ComPtr<ID3D11Device>& device, Microsoft::WRL::ComPtr<ID3D11DeviceContext>& context,
        UINT flags = D3D11_CREATE_DEVICE_DEBUG)
    {
        const HRESULT hr = viewer::CreateStandaloneDevice(flags, device.ReleaseAndGetAddressOf(), context.ReleaseAndGetAddressOf());
        REQUIRE(hr != DXGI_ERROR_NOT_FOUND); // SNAN_ADAPTER names an adapter this PC does not have.
        if (FAILED(hr) && HardwareTests()) SKIP("No hardware D3D11 adapter");
        REQUIRE(SUCCEEDED(hr));
        return flags;
    }

    // For a renderer that makes its own device.
    inline void CheckInitialized(bool initialized, const std::string& error)
    {
        if (initialized) return;
        if (HardwareTests() && error.contains("D3D11CreateDevice")) SKIP("No hardware D3D11 adapter: " << error);
        FAIL("Renderer initialization failed: " << error);
    }

    inline bool IsSoftware(ID3D11Device* device)
    {
        Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC desc{};
        REQUIRE(SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))));
        REQUIRE(SUCCEEDED(dxgi->GetAdapter(&adapter)));
        REQUIRE(SUCCEEDED(adapter->GetDesc(&desc)));
        return desc.VendorId == 0x1414 && desc.DeviceId == 0x8c; // Microsoft Basic Render Driver
    }
}
