#include "rhi_internal.h"
#include "premultiply_alpha_bytecode.h"

namespace qv::rhi::detail {

bool TexturePremultiplyPass::EnsureInitialized(ID3D11Device* device) noexcept {
    if (vs_ && ps_ && blend_copy_ && rast_no_cull_) {
        return true;
    }
    Reset();
    if (!device) return false;

    if (FAILED(device->CreateVertexShader(
            shaders::kPremultiplyAlphaVsBytecode,
            sizeof(shaders::kPremultiplyAlphaVsBytecode),
            nullptr, vs_.Put())) ||
        FAILED(device->CreatePixelShader(
            shaders::kPremultiplyAlphaPsBytecode,
            sizeof(shaders::kPremultiplyAlphaPsBytecode),
            nullptr, ps_.Put()))) {
        Reset();
        return false;
    }

    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = FALSE;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device->CreateBlendState(&bd, blend_copy_.Put()))) {
        Reset();
        return false;
    }

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    if (FAILED(device->CreateRasterizerState(&rd, rast_no_cull_.Put()))) {
        Reset();
        return false;
    }

    return true;
}

void TexturePremultiplyPass::Reset() noexcept {
    rast_no_cull_.Reset();
    blend_copy_.Reset();
    ps_.Reset();
    vs_.Reset();
}

bool TexturePremultiplyPass::Run(ID3D11Device* device, ID3D11DeviceContext* ctx,
                                 uint32_t w, uint32_t h, DXGI_FORMAT fmt,
                                 const void* pixels, uint32_t stride,
                                 ComRef<ID3D11Texture2D>& out_tex,
                                 ComRef<ID3D11ShaderResourceView>& out_srv) noexcept {
    if (!device || !ctx || !pixels || w == 0u || h == 0u || stride == 0u) {
        return false;
    }

    UINT fmt_support = 0u;
    if (FAILED(device->CheckFormatSupport(fmt, &fmt_support)) ||
        (fmt_support & D3D11_FORMAT_SUPPORT_TEXTURE2D) == 0u ||
        (fmt_support & D3D11_FORMAT_SUPPORT_RENDER_TARGET) == 0u ||
        (fmt_support & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE) == 0u) {
        return false;
    }

    if (!EnsureInitialized(device)) {
        return false;
    }

    // 1. Upload straight-alpha source directly to a transient immutable texture (zero CPU copy).
    D3D11_TEXTURE2D_DESC src_td{};
    src_td.Width = w;
    src_td.Height = h;
    src_td.MipLevels = 1u;
    src_td.ArraySize = 1u;
    src_td.Format = fmt;
    src_td.SampleDesc.Count = 1u;
    src_td.Usage = D3D11_USAGE_IMMUTABLE;
    src_td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = pixels;
    init.SysMemPitch = stride;

    ComRef<ID3D11Texture2D> src_tex;
    ComRef<ID3D11ShaderResourceView> src_srv;
    if (FAILED(device->CreateTexture2D(&src_td, &init, src_tex.Put()))) {
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
    srv_desc.Format = fmt;
    srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv_desc.Texture2D.MostDetailedMip = 0u;
    srv_desc.Texture2D.MipLevels = 1u;
    if (FAILED(device->CreateShaderResourceView(src_tex.Get(), &srv_desc, src_srv.Put()))) {
        return false;
    }

    // 2. Allocate persistent DEFAULT premultiplied target texture + SRV + transient RTV.
    D3D11_TEXTURE2D_DESC dst_td = src_td;
    dst_td.Usage = D3D11_USAGE_DEFAULT;
    dst_td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

    ComRef<ID3D11Texture2D> dst_tex;
    ComRef<ID3D11ShaderResourceView> dst_srv;
    ComRef<ID3D11RenderTargetView> dst_rtv;
    if (FAILED(device->CreateTexture2D(&dst_td, nullptr, dst_tex.Put())) ||
        FAILED(device->CreateShaderResourceView(dst_tex.Get(), &srv_desc, dst_srv.Put())) ||
        FAILED(device->CreateRenderTargetView(dst_tex.Get(), nullptr, dst_rtv.Put()))) {
        return false;
    }

    // 3. Execute single fullscreen premultiply pass.
    ID3D11ShaderResourceView* null_srv = nullptr;
    ctx->PSSetShaderResources(0u, 1u, &null_srv);

    ID3D11RenderTargetView* rtv = dst_rtv.Get();
    ctx->OMSetRenderTargets(1u, &rtv, nullptr);

    D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f};
    ctx->RSSetViewports(1u, &vp);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->RSSetState(rast_no_cull_.Get());

    const float blend_factor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ctx->OMSetBlendState(blend_copy_.Get(), blend_factor, 0xFFFFFFFFu);

    ctx->VSSetShader(vs_.Get(), nullptr, 0u);
    ctx->PSSetShader(ps_.Get(), nullptr, 0u);

    ID3D11ShaderResourceView* srv = src_srv.Get();
    ctx->PSSetShaderResources(0u, 1u, &srv);
    ctx->Draw(3u, 0u);

    // 4. Cleanly unbind RTV, SRV, shaders, and pipeline states to avoid leaking state.
    ctx->OMSetRenderTargets(0u, nullptr, nullptr);
    ctx->PSSetShaderResources(0u, 1u, &null_srv);
    ctx->VSSetShader(nullptr, nullptr, 0u);
    ctx->PSSetShader(nullptr, nullptr, 0u);
    ctx->OMSetBlendState(nullptr, blend_factor, 0xFFFFFFFFu);
    ctx->RSSetState(nullptr);

    out_tex = std::move(dst_tex);
    out_srv = std::move(dst_srv);
    return true;
}

} // namespace qv::rhi::detail
