#include "rhi_internal.h"
#include "uber_canvas_bytecode.h"
#include <cstring>

namespace qv::rhi::detail {

bool UberCanvasPass::Initialize(ID3D11Device* device) noexcept {
    Shutdown();
    if (!device) return false;

    if (FAILED(device->CreateVertexShader(
            shaders::kUberCanvasVsBytecode,
            sizeof(shaders::kUberCanvasVsBytecode),
            nullptr, vs_.Put()))) {
        return false;
    }

    if (FAILED(device->CreatePixelShader(
            shaders::kUberCanvasPsBytecode,
            sizeof(shaders::kUberCanvasPsBytecode),
            nullptr, ps_.Put()))) {
        return false;
    }

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(UberCanvasUniforms);
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&cbd, nullptr, cbuffer_.Put()))) {
        return false;
    }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device->CreateSamplerState(&sd, samp_point_.Put()))) {
        return false;
    }

    sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    if (FAILED(device->CreateSamplerState(&sd, samp_linear_.Put()))) {
        return false;
    }

    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = FALSE;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device->CreateBlendState(&bd, blend_copy_.Put()))) {
        return false;
    }

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    if (FAILED(device->CreateRasterizerState(&rd, rast_no_cull_.Put()))) {
        return false;
    }

    return true;
}

void UberCanvasPass::Shutdown() noexcept {
    rast_no_cull_.Reset();
    blend_copy_.Reset();
    samp_linear_.Reset();
    samp_point_.Reset();
    cbuffer_.Reset();
    ps_.Reset();
    vs_.Reset();
}

void UberCanvasPass::Draw(ID3D11DeviceContext* ctx,
                          const TextureEntry* primary,
                          const UberCanvasUniforms& u) noexcept {
    if (!ctx || !vs_ || !ps_ || !cbuffer_) return;

    UberCanvasUniforms uniforms = u;
    if (!primary) {
        uniforms.image_size[0] = 0.0f;
        uniforms.image_size[1] = 0.0f;
    } else if (primary->is_premultiplied) {
        uniforms.flags |= UBER_FLAG_INPUT_PREMULTIPLIED;
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(ctx->Map(cbuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        std::memcpy(mapped.pData, &uniforms, sizeof(uniforms));
        ctx->Unmap(cbuffer_.Get(), 0);
    }

    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->RSSetState(rast_no_cull_.Get());

    const float blend_factor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ctx->OMSetBlendState(blend_copy_.Get(), blend_factor, 0xFFFFFFFFu);

    ctx->VSSetShader(vs_.Get(), nullptr, 0);
    ctx->PSSetShader(ps_.Get(), nullptr, 0);

    ID3D11Buffer* cbs[1] = {cbuffer_.Get()};
    ctx->PSSetConstantBuffers(0, 1, cbs);

    ID3D11SamplerState* samps[2] = {samp_point_.Get(), samp_linear_.Get()};
    ctx->PSSetSamplers(0, 2, samps);

    ID3D11ShaderResourceView* srvs[3] = {nullptr, nullptr, nullptr};
    if (primary) {
        for (uint32_t i = 0; i < primary->plane_count && i < 3u; ++i) {
            srvs[i] = primary->srvs[i].Get();
        }
    }
    ctx->PSSetShaderResources(0, 3, srvs);

    ctx->Draw(3, 0);

    ID3D11ShaderResourceView* null_srvs[3] = {nullptr, nullptr, nullptr};
    ctx->PSSetShaderResources(0, 3, null_srvs);
}

} // namespace qv::rhi::detail
