#pragma once

#include <Windows.h>
#include <dxgi.h>
#include <wrl/client.h>

namespace snan::tools
{
    // Tools on hybrid PCs must bake and render on the requested hardware. An
    // empty choice preserves D3D11's default hardware adapter. The SKSE plugin
    // receives its device from the game and never makes this choice.
    inline HRESULT SelectStandaloneAdapter(Microsoft::WRL::ComPtr<IDXGIAdapter1>& choice)
    {
        choice.Reset();
        wchar_t name[128]{};
        const DWORD length = GetEnvironmentVariableW(L"SNAN_ADAPTER", name, ARRAYSIZE(name));
        if (!length)
            return S_OK;
        if (length >= ARRAYSIZE(name))
            return DXGI_ERROR_NOT_FOUND;
        Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
        HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        if (FAILED(hr))
            return hr;
        for (UINT i = 0;; ++i) {
            Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
            hr = factory->EnumAdapters1(i, &adapter);
            if (FAILED(hr))
                return hr;
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
                CompareStringOrdinal(name, -1, desc.Description, -1, TRUE) == CSTR_EQUAL) {
                choice = adapter;
                return S_OK;
            }
        }
    }
}
