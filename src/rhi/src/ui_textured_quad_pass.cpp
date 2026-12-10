#include "rhi_internal.h"
#include "ui_textured_quad_bytecode.h"
#include <algorithm>
#include <cstring>

namespace qv::rhi::detail {

namespace {

struct alignas(16) UiTexQuadGpuUniforms {
    float    viewport_size[2] = {};
    float    inv_viewport_size[2] = {};
    float    dst_rect[4] = {};
    float    uv_rect[4] = {};
    float    clip_rect[4] = {};
    float    corner_radius_px = 0.0f;
    float    opacity = 1.0f;
    uint32_t ortho_rot_flip = 0u;
    uint32_t input_pix_fmt = 0u;
    uint32_t yuv_matrix = 0u;
    float    is_premultiplied = 0.0f;
    float    is_hdr_scrgb = 0.0f;
    float    paper_white_scrgb = 1.0f;
    float    highlight_uv_rect[4] = {};
    float    outside_dim_alpha = 0.0f;
    float    _pad[3] = {};
};
static_assert(sizeof(UiTexQuadGpuUniforms) == 128);

} // namespace

bool UiTexturedQuadPass::Initialize(ID3D11Device* device) noexcept {
    Shutdown();
    if (!device) return false;
    if (FAILED(device->CreateVertexShader(
            shaders::kUiTexQuadVsBytecode, sizeof(shaders::kUiTexQuadVsBytecode),
            nullptr, vs_.Put())) ||
        FAILED(device->CreatePixelShader(
            shaders::kUiTexQuadPsBytecode, sizeof(shaders::kUiTexQuadPsBytecode),
            nullptr, ps_.Put()))) {
        Shutdown();
        return false;
    }

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(UiTexQuadGpuUniforms);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&bd, nullptr, cb_.Put()))) {
        Shutdown();
        return false;
    }
    return true;
}

void UiTexturedQuadPass::Shutdown() noexcept {
    cb_.Reset();
    ps_.Reset();
    vs_.Reset();
}

void UiTexturedQuadPass::DrawRange(ID3D11DeviceContext* ctx,
                                   const TexturePool* tex_pool,
                                   const UiTexturedQuad* quads,
                                   uint32_t count,
                                   uint32_t vp_w,
                                   uint32_t vp_h,
                                   bool is_hdr_scrgb) noexcept {
    if (!ctx || !tex_pool || !quads || count == 0u || !vs_ || !ps_ || !cb_ || vp_w == 0u || vp_h == 0u) {
        return;
    }

    ID3D11Buffer* cbs[1] = {cb_.Get()};
    ctx->VSSetConstantBuffers(0, 1, cbs);
    ctx->PSSetConstantBuffers(0, 1, cbs);
    ctx->VSSetShader(vs_.Get(), nullptr, 0);
    ctx->PSSetShader(ps_.Get(), nullptr, 0);

    const float fw = static_cast<float>(vp_w);
    const float fh = static_cast<float>(vp_h);
    for (uint32_t i = 0; i < count; ++i) {
        const auto& q = quads[i];
        if (q.texture_handle == 0u || q.dst_rect[2] <= 0.5f || q.dst_rect[3] <= 0.5f || q.opacity <= 0.001f) {
            continue;
        }
        const TextureEntry* entry = tex_pool->Find(q.texture_handle);
        if (!entry || entry->plane_count == 0u || !entry->srvs[0]) {
            continue;
        }

        UiTexQuadGpuUniforms u{};
        u.viewport_size[0] = fw;
        u.viewport_size[1] = fh;
        u.inv_viewport_size[0] = 1.0f / fw;
        u.inv_viewport_size[1] = 1.0f / fh;
        std::memcpy(u.dst_rect, q.dst_rect, sizeof(u.dst_rect));
        std::memcpy(u.uv_rect, q.uv_rect, sizeof(u.uv_rect));
        std::memcpy(u.clip_rect, q.clip_rect, sizeof(u.clip_rect));
        u.corner_radius_px = q.corner_radius_px;
        u.opacity = std::clamp(q.opacity, 0.0f, 1.0f);
        u.ortho_rot_flip = q.ortho_rot_flip;
        u.input_pix_fmt = static_cast<uint32_t>(entry->src_format);
        u.yuv_matrix = entry->yuv_matrix_packed;
        u.is_premultiplied = entry->is_premultiplied ? 1.0f : 0.0f;
        u.is_hdr_scrgb = is_hdr_scrgb ? 1.0f : 0.0f;
        u.paper_white_scrgb = 1.0f;
        std::memcpy(u.highlight_uv_rect, q.highlight_uv_rect, sizeof(u.highlight_uv_rect));
        u.outside_dim_alpha = std::clamp(q.outside_dim_alpha, 0.0f, 1.0f);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(ctx->Map(cb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            std::memcpy(mapped.pData, &u, sizeof(u));
            ctx->Unmap(cb_.Get(), 0);
        }

        ID3D11ShaderResourceView* srvs[3] = {
            entry->srvs[0].Get(),
            entry->srvs[1].Get(),
            entry->srvs[2].Get()
        };
        ctx->PSSetShaderResources(0, 3, srvs);
        ctx->Draw(6, 0);
    }

    ID3D11ShaderResourceView* null_srvs[3] = {};
    ctx->PSSetShaderResources(0, 3, null_srvs);
}

} // namespace qv::rhi::detail
