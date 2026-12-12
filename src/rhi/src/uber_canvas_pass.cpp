#include "rhi_internal.h"
#include "uber_canvas_bytecode.h"
#include <cstring>

namespace qv::rhi::detail {

namespace {

struct alignas(16) TileAndSplitUniforms {
    uint32_t atlas_tiles_xy[2] = {0, 0};
    uint32_t indirection_dims[2] = {0, 0};
    uint32_t base_min_lod = 0;
    uint32_t max_lod = 8;
    uint32_t secondary_pix_fmt = 0;
    uint32_t secondary_yuv_matrix = 0;
    float    secondary_image_size[2] = {0.0f, 0.0f};
    uint32_t secondary_flags = 0;
    uint32_t _pad = 0;
};
static_assert(sizeof(TileAndSplitUniforms) == 48,
              "TileAndSplitUniforms must match 3 x float4 HLSL cbuffer layout");

bool CreateDynamicCBuffer(ID3D11Device* device, UINT byte_width, ComRef<ID3D11Buffer>& out_buf) noexcept {
    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = byte_width;
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    return SUCCEEDED(device->CreateBuffer(&cbd, nullptr, out_buf.Put()));
}

template <typename T>
void UploadCBuffer(ID3D11DeviceContext* ctx, ID3D11Buffer* buf, const T& data) noexcept {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(ctx->Map(buf, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        std::memcpy(mapped.pData, &data, sizeof(T));
        ctx->Unmap(buf, 0);
    }
}

} // namespace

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

    if (!CreateDynamicCBuffer(device, sizeof(UberCanvasUniforms), cbuffer_main_) ||
        !CreateDynamicCBuffer(device, sizeof(GainMapUniforms), cbuffer_gain_) ||
        !CreateDynamicCBuffer(device, sizeof(TileAndSplitUniforms), cbuffer_tile_)) {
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

    // Full trilinear filtering required for 3D LUT hardware trilinear interpolation & mipmaps.
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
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
    cbuffer_tile_.Reset();
    cbuffer_gain_.Reset();
    cbuffer_main_.Reset();
    ps_.Reset();
    vs_.Reset();
}

void UberCanvasPass::Draw(ID3D11DeviceContext* ctx,
                          const TextureEntry* primary,
                          const TextureEntry* secondary,
                          const TextureEntry* lut3d,
                          const TileIndirectionView* tile_view,
                          const TileAtlasPool* tile_atlas,
                          const UberCanvasUniforms& u) noexcept {
    if (!ctx || !vs_ || !ps_ || !cbuffer_main_ || !cbuffer_gain_ || !cbuffer_tile_) return;

    UberCanvasUniforms uniforms = u;
    GainMapUniforms gm_u{};
    TileAndSplitUniforms ts_u{};

    if (!primary) {
        uniforms.image_size[0] = 0.0f;
        uniforms.image_size[1] = 0.0f;
    } else {
        if (primary->is_premultiplied) {
            uniforms.flags |= UBER_FLAG_INPUT_PREMULTIPLIED;
        }
        if (primary->has_gain_map && primary->gain_map_srv) {
            gm_u = primary->gain_map_uniforms;
        } else {
            uniforms.flags &= ~UBER_FLAG_HAS_GAIN_MAP;
        }
    }

    if (lut3d && lut3d->is_lut3d && lut3d->lut3d_srv) {
        uniforms.flags |= UBER_FLAG_USE_LUT3D;
    } else {
        uniforms.flags &= ~(UBER_FLAG_USE_LUT3D | UBER_FLAG_ENABLE_GAMUT_WARNING);
    }

    if (secondary && secondary->plane_count > 0 && uniforms.split_ratio >= 0.0f) {
        uniforms.flags |= UBER_FLAG_HAS_SECONDARY;
        ts_u.secondary_pix_fmt = static_cast<uint32_t>(secondary->src_format);
        ts_u.secondary_yuv_matrix = secondary->yuv_matrix_packed;
        ts_u.secondary_image_size[0] = static_cast<float>(secondary->logical_width);
        ts_u.secondary_image_size[1] = static_cast<float>(secondary->logical_height);
        ts_u.secondary_flags = secondary->is_premultiplied ? UBER_FLAG_INPUT_PREMULTIPLIED : 0u;
    } else {
        uniforms.flags &= ~UBER_FLAG_HAS_SECONDARY;
    }

    ID3D11ShaderResourceView* indir_srv =
        (tile_view && tile_atlas) ? tile_atlas->IndirectionSrv(tile_view->indirection_lut_tex) : nullptr;
    const bool has_tiles = (tile_view && tile_atlas &&
                            tile_view->tile_atlas_tex != kInvalidTexture &&
                            tile_view->indirection_lut_tex != kInvalidTexture &&
                            tile_atlas->AtlasSrv() && indir_srv);
    if (has_tiles) {
        ts_u.atlas_tiles_xy[0] = tile_view->atlas_tiles_x;
        ts_u.atlas_tiles_xy[1] = tile_view->atlas_tiles_y;
        ts_u.indirection_dims[0] = tile_view->indirection_width;
        ts_u.indirection_dims[1] = tile_view->indirection_height;
        ts_u.base_min_lod = tile_view->base_min_lod;
        ts_u.max_lod = tile_view->max_lod;
    } else {
        uniforms.flags &= ~UBER_FLAG_USE_TILE_ATLAS;
    }

    UploadCBuffer(ctx, cbuffer_main_.Get(), uniforms);
    UploadCBuffer(ctx, cbuffer_gain_.Get(), gm_u);
    UploadCBuffer(ctx, cbuffer_tile_.Get(), ts_u);

    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->RSSetState(rast_no_cull_.Get());

    const float blend_factor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ctx->OMSetBlendState(blend_copy_.Get(), blend_factor, 0xFFFFFFFFu);

    ctx->VSSetShader(vs_.Get(), nullptr, 0);
    ctx->PSSetShader(ps_.Get(), nullptr, 0);

    ID3D11Buffer* cbs[3] = {cbuffer_main_.Get(), cbuffer_gain_.Get(), cbuffer_tile_.Get()};
    ctx->PSSetConstantBuffers(0, 3, cbs);

    ID3D11SamplerState* samps[2] = {samp_point_.Get(), samp_linear_.Get()};
    ctx->PSSetSamplers(0, 2, samps);

    ID3D11ShaderResourceView* srvs[10] = {};
    if (primary) {
        for (uint32_t i = 0; i < primary->plane_count && i < 3u; ++i) {
            srvs[i] = primary->srvs[i].Get();
        }
        if (primary->has_gain_map) {
            srvs[3] = primary->gain_map_srv.Get();
        }
    }
    if (lut3d && lut3d->is_lut3d) {
        srvs[4] = lut3d->lut3d_srv.Get();
    }
    if (secondary) {
        for (uint32_t i = 0; i < secondary->plane_count && i < 3u; ++i) {
            srvs[5 + i] = secondary->srvs[i].Get();
        }
    }
    if (has_tiles) {
        srvs[8] = tile_atlas->AtlasSrv();
        srvs[9] = indir_srv;
    }
    ctx->PSSetShaderResources(0, 10, srvs);

    ctx->Draw(3, 0);

    ID3D11ShaderResourceView* null_srvs[10] = {};
    ctx->PSSetShaderResources(0, 10, null_srvs);
}

} // namespace qv::rhi::detail
