#include "D3D11StateGuard.h"

namespace snan::skse {
HRESULT D3D11PassContext::Initialize(ID3D11Device* device, ID3D11DeviceContext* context) {
    scratch_.Reset();
    context_.Reset();
    if (!device || !context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
        return E_INVALIDARG;
    Microsoft::WRL::ComPtr<ID3D11Device1> device1;
    HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&device1));
    if (FAILED(hr))
        return hr;
    hr = context->QueryInterface(IID_PPV_ARGS(&context_));
    if (FAILED(hr))
        return hr;
    const auto level = device->GetFeatureLevel();
    return device1->CreateDeviceContextState(0, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr,
                                             &scratch_);
}
D3D11StateGuard::D3D11StateGuard(const D3D11PassContext& pass) : context_(pass.context_) {
    // The runtime swaps all pipeline slots together, including shader class instances,
    // constant-buffer ranges, stream-output offsets, OM UAVs and hull/domain state.
    if (!context_ || !pass.scratch_) return;
    std::array<ID3D11UnorderedAccessView*, D3D11_PS_CS_UAV_REGISTER_COUNT> outputs{};
    context_->OMGetRenderTargetsAndUnorderedAccessViews(static_cast<UINT>(targets_.size()), targets_[0].GetAddressOf(), &depth_,
                                                        0, static_cast<UINT>(outputs.size()), outputs.data());
    for (auto* view : outputs)
        if (view) {
            hasOutputs_ = true;
            view->Release();
        }
    context_->OMGetDepthStencilState(&depthState_, &stencil_);
    context_->OMGetBlendState(&blendState_, blendFactor_, &sampleMask_);
    context_->RSGetState(&rasterizer_);
    context_->RSGetViewports(&viewportCount_, viewports_.data());
    if (viewportCount_ > viewports_.size()) viewportCount_ = static_cast<UINT>(viewports_.size());
    context_->SwapDeviceContextState(pass.scratch_.Get(), &saved_);
}
D3D11StateGuard::~D3D11StateGuard() {
    if (saved_) {
        context_->ClearState(); // drop backend bindings before parking the scratch state
        context_->SwapDeviceContextState(saved_.Get(), nullptr);
        // The swap is exact, but a renderer that intercepts these calls (for example Community
        // Shaders' ReverseZ hooks tracking depth-stencil, rasterizer, and viewport state across
        // OMSetRenderTargets) still remembers what our pass set last. Replay them (and blend state).
        if (!hasOutputs_)
            context_->OMSetRenderTargets(static_cast<UINT>(targets_.size()), targets_[0].GetAddressOf(), depth_.Get());
        context_->OMSetDepthStencilState(depthState_.Get(), stencil_);
        context_->OMSetBlendState(blendState_.Get(), blendFactor_, sampleMask_);
        context_->RSSetState(rasterizer_.Get());
        context_->RSSetViewports(viewportCount_, viewports_.data());
    }
}
D3D11DrawGuard::D3D11DrawGuard(ID3D11DeviceContext* context) {
    if (!context) return;
    Ptr<ID3D11GeometryShader> geometry;
    Ptr<ID3D11HullShader> hull;
    context->GSGetShader(&geometry, nullptr, nullptr);
    context->HSGetShader(&hull, nullptr, nullptr);
    if (geometry || hull) return;
    std::array<ID3D11UnorderedAccessView*, D3D11_PS_CS_UAV_REGISTER_COUNT> outputs{};
    context->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, static_cast<UINT>(outputs.size()), outputs.data());
    bool busy = false;
    for (auto* view : outputs)
        if (view) busy = true, view->Release();
    if (busy) return;
    context_ = context;
    context->OMGetRenderTargets(static_cast<UINT>(targets_.size()), targets_[0].GetAddressOf(), &depth_);
    context->OMGetDepthStencilState(&depthState_, &stencil_);
    context->OMGetBlendState(&blendState_, blend_, &mask_);
    context->RSGetState(&raster_);
    context->RSGetViewports(&viewportCount_, viewports_.data());
    context->IAGetInputLayout(&layout_);
    context->IAGetPrimitiveTopology(&topology_);
    context->VSGetShader(&vertex_, nullptr, nullptr);
    context->PSGetShader(&pixel_, nullptr, nullptr);
    context->PSGetConstantBuffers(0, 1, &constants_);
    context->PSGetShaderResources(7, static_cast<UINT>(textures_.size()), textures_[0].GetAddressOf());
}
D3D11DrawGuard::~D3D11DrawGuard() {
    if (!context_) return;
    context_->OMSetRenderTargets(static_cast<UINT>(targets_.size()), targets_[0].GetAddressOf(), depth_.Get());
    context_->OMSetDepthStencilState(depthState_.Get(), stencil_);
    context_->OMSetBlendState(blendState_.Get(), blend_, mask_);
    context_->RSSetState(raster_.Get());
    context_->RSSetViewports(viewportCount_, viewports_.data());
    context_->IASetInputLayout(layout_.Get());
    context_->IASetPrimitiveTopology(topology_);
    context_->VSSetShader(vertex_.Get(), nullptr, 0);
    context_->PSSetShader(pixel_.Get(), nullptr, 0);
    context_->PSSetConstantBuffers(0, 1, constants_.GetAddressOf());
    context_->PSSetShaderResources(7, static_cast<UINT>(textures_.size()), textures_[0].GetAddressOf());
}
} // namespace snan::skse
