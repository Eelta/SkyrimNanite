#pragma once
#include <array>
#include <d3d11_1.h>
#include <wrl/client.h>

namespace snan::skse {
// One private pipeline state per immediate context. Reuse across sequential passes.
class D3D11PassContext {
    friend class D3D11StateGuard;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context_;
    Microsoft::WRL::ComPtr<ID3DDeviceContextState> scratch_;

  public:
    HRESULT Initialize(ID3D11Device* device, ID3D11DeviceContext* context);
};
class D3D11StateGuard {
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> context_;
    Microsoft::WRL::ComPtr<ID3DDeviceContextState> saved_;
    std::array<Microsoft::WRL::ComPtr<ID3D11RenderTargetView>, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> depth_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> depthState_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> blendState_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> rasterizer_;
    std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports_{};
    UINT viewportCount_{D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE};
    float blendFactor_[4]{};
    UINT sampleMask_{0xFFFFFFFFu};
    UINT stencil_{};
    bool hasOutputs_{};

  public:
    explicit D3D11StateGuard(const D3D11PassContext& pass);
    ~D3D11StateGuard();
    explicit operator bool() const {
        return saved_ != nullptr;
    }
    D3D11StateGuard(const D3D11StateGuard&) = delete;
    D3D11StateGuard& operator=(const D3D11StateGuard&) = delete;
};
// For one full-screen draw between the game's own draws. ENB and texture mods remember what the game
// bound from its calls, and the game doesn't repeat a call for a binding it believes is still there.
// Exchanging the whole state behind their back leaves the next object without its texture. This keeps
// to ordinary calls and to what such a draw touches: the output merger, rasterizer, input assembler,
// vertex and pixel shaders, pixel constant buffer 0 and pixel textures 7 to 9.
class D3D11DrawGuard {
    template <class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    Ptr<ID3D11DeviceContext> context_;
    std::array<Ptr<ID3D11RenderTargetView>, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets_;
    Ptr<ID3D11DepthStencilView> depth_;
    Ptr<ID3D11DepthStencilState> depthState_;
    Ptr<ID3D11BlendState> blendState_;
    Ptr<ID3D11RasterizerState> raster_;
    Ptr<ID3D11InputLayout> layout_;
    Ptr<ID3D11VertexShader> vertex_;
    Ptr<ID3D11PixelShader> pixel_;
    Ptr<ID3D11Buffer> constants_;
    std::array<Ptr<ID3D11ShaderResourceView>, 3> textures_;
    std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports_;
    UINT viewportCount_{D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE};
    D3D11_PRIMITIVE_TOPOLOGY topology_{};
    float blend_[4]{};
    UINT mask_{}, stencil_{};

  public:
    explicit D3D11DrawGuard(ID3D11DeviceContext* context);
    ~D3D11DrawGuard();
    // False if the game has something bound that the draw would run into. Then don't draw.
    explicit operator bool() const {
        return context_ != nullptr;
    }
    D3D11DrawGuard(const D3D11DrawGuard&) = delete;
    D3D11DrawGuard& operator=(const D3D11DrawGuard&) = delete;
};
} // namespace snan::skse
