#include "rhi_internal.h"
#include "sdf_liquid_glass_bytecode.h"
#include "glyph_icon_quad_bytecode.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace qv::rhi::detail {

namespace {

struct alignas(16) SdfPassUniforms {
    float    viewport_size[2] = {};
    float    inv_viewport_size[2] = {};
    float    dpi_scale = 1.0f;
    float    is_hdr_scrgb = 0.0f;
    float    paper_white_scrgb = 1.0f;
    uint32_t base_instance = 0u;
};
static_assert(sizeof(SdfPassUniforms) == 32);

struct alignas(16) GlyphPassUniforms {
    float    viewport_size[2] = {};
    float    inv_viewport_size[2] = {};
    float    is_hdr_scrgb = 0.0f;
    float    paper_white_scrgb = 1.0f;
    float    has_luma_grid = 0.0f;
    float    inv_atlas_h = 1.0f / 1024.0f;
    uint32_t base_instance = 0u;
    uint32_t _pad0[3] = {};
};
static_assert(sizeof(GlyphPassUniforms) == 48);

struct alignas(16) SdfPrimitiveGpu {
    float    rect[4];
    float    params0[4]; // corner_radius, squircle_n, border_width, shadow_sigma
    float    params1[4]; // shadow_alpha, glass_strength, refraction_px, dispersion_px
    float    params2[4]; // specular_alpha, noise_alpha, smin_k, partner_corner_radius
    float    params3[4]; // blur_mix, edge_width_px, ripple_radius_px, ripple_strength
    uint32_t colors[4];  // fill_argb8, border_argb8, bits(ripple_cx), bits(ripple_cy)
    float    clip_rect[4];
    float    partner_rect[4];
};
static_assert(sizeof(SdfPrimitiveGpu) == 128);

struct alignas(16) GlyphQuadGpu {
    float    dst_rect[4];
    float    uv_rect[4];
    uint32_t color_argb8;
    uint32_t flags;
    uint32_t _pad[2];
};
static_assert(sizeof(GlyphQuadGpu) == 48);
constexpr uint32_t kCbSlotBytes = 256u;
constexpr uint32_t kCbSlotConsts = kCbSlotBytes / 16u;
constexpr uint32_t kMaxCbSlots = 256u;

bool CreateDynCBuffer(ID3D11Device* dev, uint32_t bytes, ComRef<ID3D11Buffer>& out) noexcept {
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = bytes;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    return SUCCEEDED(dev->CreateBuffer(&bd, nullptr, out.Put()));
}

template <typename T>
void MapUpload(ID3D11DeviceContext* ctx, ID3D11Buffer* buf, const T& v) noexcept {
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(ctx->Map(buf, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        std::memcpy(m.pData, &v, sizeof(T));
        ctx->Unmap(buf, 0);
    }
}

} // namespace

bool SdfUiBatcher::Initialize(ID3D11Device* device) noexcept {
    Shutdown();
    if (!device) return false;

    if (!InitializeKawaseShaders(device) ||
        FAILED(device->CreateVertexShader(shaders::kSdfGlassVsBytecode, sizeof(shaders::kSdfGlassVsBytecode), nullptr, vs_sdf_.Put())) ||
        FAILED(device->CreatePixelShader(shaders::kSdfGlassPsBytecode, sizeof(shaders::kSdfGlassPsBytecode), nullptr, ps_sdf_.Put())) ||
        FAILED(device->CreateVertexShader(shaders::kGlyphQuadVsBytecode, sizeof(shaders::kGlyphQuadVsBytecode), nullptr, vs_glyph_.Put())) ||
        FAILED(device->CreatePixelShader(shaders::kGlyphQuadPsBytecode, sizeof(shaders::kGlyphQuadPsBytecode), nullptr, ps_glyph_.Put()))) {
        Shutdown();
        return false;
    }

    if (!CreateDynCBuffer(device, kCbSlotBytes, cb_sdf_) ||
        !CreateDynCBuffer(device, kCbSlotBytes, cb_glyph_)) {
        Shutdown();
        return false;
    }
    cb_sdf_cap_slots_ = 1u;
    cb_glyph_cap_slots_ = 1u;

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device->CreateSamplerState(&sd, samp_linear_.Put()))) {
        Shutdown();
        return false;
    }

    D3D11_BLEND_DESC bd_op{};
    bd_op.RenderTarget[0].BlendEnable = FALSE;
    bd_op.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device->CreateBlendState(&bd_op, blend_opaque_.Put()))) {
        Shutdown();
        return false;
    }

    D3D11_BLEND_DESC bd_pm{};
    bd_pm.RenderTarget[0].BlendEnable = TRUE;
    bd_pm.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
    bd_pm.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd_pm.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd_pm.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd_pm.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bd_pm.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd_pm.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device->CreateBlendState(&bd_pm, blend_premul_.Put()))) {
        Shutdown();
        return false;
    }

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    if (FAILED(device->CreateRasterizerState(&rd, rast_no_cull_.Put()))) {
        Shutdown();
        return false;
    }
    rd.ScissorEnable = TRUE;
    if (FAILED(device->CreateRasterizerState(&rd, rast_scissor_.Put()))) {
        Shutdown();
        return false;
    }

    if (!atlas_.InitializeGpu(device) || !tex_pass_.Initialize(device)) {
        Shutdown();
        return false;
    }
    return true;
}

void SdfUiBatcher::Shutdown() noexcept {
    blur_cache_.ReleaseAll();
    tex_pass_.Shutdown();
    atlas_.ReleaseGpuResources();
    quad_srv_.Reset(); quad_buf_.Reset(); quad_cap_ = 0u;
    prim_srv_.Reset(); prim_buf_.Reset(); prim_cap_ = 0u;
    rast_scissor_.Reset();
    rast_no_cull_.Reset();
    blend_premul_.Reset();
    blend_opaque_.Reset();
    samp_linear_.Reset();
    cb_glyph_.Reset(); cb_sdf_.Reset(); cb_kawase_.Reset();
    cb_sdf_cap_slots_ = 0u; cb_glyph_cap_slots_ = 0u;
    last_ctx_ = nullptr; last_ctx1_.Reset();
    ps_glyph_.Reset(); vs_glyph_.Reset();
    ps_sdf_.Reset(); vs_sdf_.Reset();
    ps_kawase_luma_.Reset(); ps_kawase_up_.Reset(); ps_kawase_down_.Reset(); vs_kawase_.Reset();
}

void SdfUiBatcher::ResetFrame() noexcept {
    prims_.clear();
    tex_quads_.clear();
    quads_.clear();
    draw_ops_.clear();
    active_glass_count_ = 0u;
    has_cloud_prim_ = false;
    adaptive_glyph_luma_ = false;
    atlas_.BeginFrame();
    frame_atlas_compaction_epoch_ = atlas_.CompactionEpoch();
}

void SdfUiBatcher::RecordDrawOp(DrawOpKind kind, uint32_t index) {
    if (!draw_ops_.empty() && draw_ops_.back().kind == kind &&
        draw_ops_.back().start + draw_ops_.back().count == index) {
        ++draw_ops_.back().count;
    } else {
        draw_ops_.push_back(DrawOp{kind, index, 1u});
    }
}

void SdfUiBatcher::SetGlassBlurEnabled(bool enabled, float blur_radius_px) noexcept {
    glass_blur_enabled_ = enabled;
    blur_radius_px_ = std::clamp(blur_radius_px, 4.0f, 48.0f);
}

void SdfUiBatcher::PushPrimitive(const SdfPrimitive& prim) {
    RecordDrawOp(DrawOpKind::Sdf, static_cast<uint32_t>(prims_.size()));
    prims_.push_back(prim);
    if (prim.glass_strength > 0.001f) {
        ++active_glass_count_;
        if (prim.blur_mix > 1.005f) has_cloud_prim_ = true;
    }
}

void SdfUiBatcher::PushTexturedQuad(const UiTexturedQuad& quad) {
    if (quad.texture_handle == 0u || quad.dst_rect[2] <= 0.5f || quad.dst_rect[3] <= 0.5f) return;
    RecordDrawOp(DrawOpKind::Tex, static_cast<uint32_t>(tex_quads_.size()));
    tex_quads_.push_back(quad);
}

void SdfUiBatcher::PushGlyphQuad(const GlyphQuad& quad) {
    QueuedQuad qq{};
    qq.quad = quad;
    if (adaptive_glyph_luma_) {
        qq.quad.is_lcd_cleartype |= 0x2u;
    }
    RecordDrawOp(DrawOpKind::Glyph, static_cast<uint32_t>(quads_.size()));
    quads_.push_back(qq);
}

void SdfUiBatcher::PushTextRun(std::string_view utf8_text, float x, float y, float max_w,
                               float font_size_dip, uint32_t color_rgba8,
                               std::string_view locale_bcp47, bool bold) {
    if (!rasterizer_ || utf8_text.empty() || font_size_dip <= 0.0f) return;

    struct EmitCtx {
        SdfUiBatcher* self;
        float         origin_x;
        float         origin_y;
        uint16_t      size_x4;
        uint32_t      color;
    };
    EmitCtx ectx{
        this, x, y,
        static_cast<uint16_t>(std::clamp<int>(static_cast<int>(std::lround(font_size_dip * 4.0f)), 4, 4096)),
        color_rgba8
    };

    (void)rasterizer_->RasterizeTextLayoutCached(
        utf8_text, max_w, font_size_dip * 2.5f, font_size_dip, locale_bcp47, bold,
        [](void* vctx, uint64_t font_hash, uint32_t glyph_id,
           float gx_px, float gy_px) -> bool {
            auto* c = static_cast<EmitCtx*>(vctx);
            GlyphKey key{};
            key.font_face_hash = font_hash;
            key.glyph_id = glyph_id;
            key.font_size_px_x4 = c->size_x4;
            key.is_cleartype = false;
            GlyphQuad q{};
            if (!c->self->atlas_.TryAcquireCachedGlyphQuad(
                    key, c->origin_x + gx_px, c->origin_y + gy_px, c->color, q)) {
                return false;
            }
            c->self->PushGlyphQuad(q);
            c->self->quads_.back().key = key;
            c->self->quads_.back().has_key = true;
            return true;
        },
        [](void* vctx, uint64_t font_hash, uint32_t glyph_id,
           float gx_px, float gy_px, const GlyphBitmapOut& bmp) {
            auto* c = static_cast<EmitCtx*>(vctx);
            if (!bmp.pixels || bmp.width == 0 || bmp.height == 0) return;
            GlyphKey key{};
            key.font_face_hash = font_hash;
            key.glyph_id = glyph_id;
            key.font_size_px_x4 = c->size_x4;
            key.is_cleartype = bmp.is_cleartype_rgb;

            GlyphQuad q{};
            if (c->self->atlas_.AcquireGlyphQuadWithBearing(
                    key, bmp.pixels, bmp.width, bmp.height, bmp.stride,
                    c->origin_x + gx_px, c->origin_y + gy_px,
                    bmp.bearing_x, bmp.bearing_y, c->color, q)) {
                c->self->PushGlyphQuad(q);
                c->self->quads_.back().key = key;
                c->self->quads_.back().has_key = true;
            }
        },
        &ectx);
}

float SdfUiBatcher::MeasureTextWidthPx(std::string_view utf8_text, float font_size_dip,
                                       std::string_view locale_bcp47, bool bold) const noexcept {
    if (utf8_text.empty() || font_size_dip <= 0.0f) return 0.0f;
    if (rasterizer_) {
        const float measured = rasterizer_->MeasureTextWidthDip(utf8_text, font_size_dip, locale_bcp47, bold);
        if (measured > 0.0f) return measured;
    }
    return ISdfUiBatcher::MeasureTextWidthPx(utf8_text, font_size_dip, locale_bcp47, bold);
}

bool SdfUiBatcher::RegisterVectorIcon(const IconPathDesc& desc) {
    return atlas_.RegisterVectorIcon(desc);
}

bool SdfUiBatcher::PushVectorIcon(std::string_view icon_id, float x, float y, float size_px,
                                  uint32_t color_rgba8) {
    GlyphQuad q{};
    if (!atlas_.AcquireIconQuad(icon_id, x, y, size_px, color_rgba8, q)) return false;
    PushGlyphQuad(q);
    quads_.back().key = GlyphIconAtlas::MakeIconKey(icon_id, size_px);
    quads_.back().has_key = true;
    return true;
}

void SdfUiBatcher::FlushUiPasses(void*) {}

bool SdfUiBatcher::EnsurePrimBuffer(ID3D11Device* device, uint32_t count) noexcept {
    if (count <= prim_cap_ && prim_buf_ && prim_srv_) return true;
    const uint32_t new_cap = std::max<uint32_t>(64u, count * 2u);
    prim_srv_.Reset();
    prim_buf_.Reset();

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = new_cap * sizeof(SdfPrimitiveGpu);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = sizeof(SdfPrimitiveGpu);
    if (FAILED(device->CreateBuffer(&bd, nullptr, prim_buf_.Put()))) return false;

    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_UNKNOWN;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.NumElements = new_cap;
    if (FAILED(device->CreateShaderResourceView(prim_buf_.Get(), &sd, prim_srv_.Put()))) {
        prim_buf_.Reset();
        return false;
    }
    prim_cap_ = new_cap;
    return true;
}

bool SdfUiBatcher::EnsureQuadBuffer(ID3D11Device* device, uint32_t count) noexcept {
    if (count <= quad_cap_ && quad_buf_ && quad_srv_) return true;
    const uint32_t new_cap = std::max<uint32_t>(256u, count * 2u);
    quad_srv_.Reset();
    quad_buf_.Reset();

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = new_cap * sizeof(GlyphQuadGpu);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = sizeof(GlyphQuadGpu);
    if (FAILED(device->CreateBuffer(&bd, nullptr, quad_buf_.Put()))) return false;

    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_UNKNOWN;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.NumElements = new_cap;
    if (FAILED(device->CreateShaderResourceView(quad_buf_.Get(), &sd, quad_srv_.Put()))) {
        quad_buf_.Reset();
        return false;
    }
    quad_cap_ = new_cap;
    return true;
}

bool SdfUiBatcher::EnsureCbSlots(ID3D11Device* device, ComRef<ID3D11Buffer>& buf, uint32_t& cap_slots,
                                 uint32_t need_slots, uint32_t stride_bytes) noexcept {
    if (need_slots <= cap_slots && buf) return true;
    if (need_slots > kMaxCbSlots) return false;
    const uint32_t new_slots = std::min<uint32_t>(kMaxCbSlots, std::max<uint32_t>(4u, need_slots));
    ComRef<ID3D11Buffer> next_buf;
    if (!CreateDynCBuffer(device, new_slots * stride_bytes, next_buf)) return false;
    buf = std::move(next_buf);
    cap_slots = new_slots;
    return true;
}

void SdfUiBatcher::ExecutePasses(HWND native_hwnd,
                                 ID3D11Device* device,
                                 ID3D11DeviceContext* ctx,
                                 ID3D11Texture2D* back_buf,
                                 ID3D11RenderTargetView* back_rtv,
                                 uint32_t vp_w,
                                 uint32_t vp_h,
                                 bool is_hdr_scrgb,
                                 uint64_t canvas_epoch,
                                 GpuFrameTimer* timer,
                                 const TexturePool* tex_pool) noexcept {
    const bool has_prims = !prims_.empty();
    const bool has_tex = !tex_quads_.empty() && (tex_pool != nullptr);
    const bool has_quads = !quads_.empty();
    if ((!has_prims && !has_tex && !has_quads) || !device || !ctx || !back_rtv || vp_w == 0u || vp_h == 0u) {
        last_blur_ran_ = false;
        last_blur_reused_ = false;
        if (timer) {
            timer->MarkBlurEnd(ctx, false, false);
            timer->MarkUiEnd(ctx, false);
        }
        return;
    }

    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->RSSetState(rast_no_cull_.Get());
    ID3D11SamplerState* samps[1] = {samp_linear_.Get()};
    ctx->PSSetSamplers(0, 1, samps);

    bool blur_ran = false;
    bool blur_reused = false;
    ExecuteKawasePassIfNeeded(native_hwnd, device, ctx, back_buf, vp_w, vp_h, canvas_epoch, blur_ran, blur_reused);
    last_blur_ran_ = blur_ran;
    last_blur_reused_ = blur_reused;
    if (timer) timer->MarkBlurEnd(ctx, blur_ran, blur_reused);

    ctx->OMSetRenderTargets(1, &back_rtv, nullptr);
    D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(vp_w), static_cast<float>(vp_h), 0.0f, 1.0f};
    ctx->RSSetViewports(1, &vp);
    const float blend_zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ctx->OMSetBlendState(blend_premul_.Get(), blend_zero, 0xFFFFFFFFu);

    SdfPassUniforms su{};
    su.viewport_size[0] = static_cast<float>(vp_w); su.viewport_size[1] = static_cast<float>(vp_h);
    su.inv_viewport_size[0] = 1.0f / static_cast<float>(vp_w);
    su.inv_viewport_size[1] = 1.0f / static_cast<float>(vp_h);
    su.dpi_scale = dpi_scale_;
    su.is_hdr_scrgb = is_hdr_scrgb ? 1.0f : 0.0f;
    su.paper_white_scrgb = 1.0f;

    const WindowBlurCache* blur_slot = blur_cache_.Find(native_hwnd);
    const float k_scale = std::clamp((blur_radius_px_ / 18.0f) * dpi_scale_, 0.5f, 2.2f);
    const bool snapshot_fresh = glass_blur_enabled_ && blur_slot && blur_slot->snapshot_valid &&
                                (blur_slot->last_blurred_epoch == canvas_epoch) &&
                                (std::fabs(blur_slot->last_blur_k_scale - k_scale) <= 1e-4f) &&
                                (std::fabs(blur_slot->last_blur_dpi_scale - dpi_scale_) <= 1e-4f);
    const bool glass_ready = (active_glass_count_ > 0u) && snapshot_fresh;
    const bool prim_ready = has_prims && EnsurePrimBuffer(device, static_cast<uint32_t>(prims_.size()));
    if (prim_ready) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(ctx->Map(prim_buf_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            auto* dst = static_cast<SdfPrimitiveGpu*>(mapped.pData);
            for (size_t i = 0; i < prims_.size(); ++i) {
                const auto& p = prims_[i];
                dst[i].rect[0] = p.rect[0]; dst[i].rect[1] = p.rect[1];
                dst[i].rect[2] = p.rect[2]; dst[i].rect[3] = p.rect[3];
                dst[i].params0[0] = p.corner_radius;
                dst[i].params0[1] = p.ambient_dimmer ? std::fabs(p.squircle_n) : -std::fabs(p.squircle_n);
                dst[i].params0[2] = p.border_width;  dst[i].params0[3] = p.shadow_sigma;
                dst[i].params1[0] = p.shadow_alpha;
                dst[i].params1[1] = glass_ready ? p.glass_strength : 0.0f;
                dst[i].params1[2] = p.refraction_px; dst[i].params1[3] = p.dispersion_px;
                dst[i].params2[0] = p.specular_alpha; dst[i].params2[1] = p.noise_alpha;
                dst[i].params2[2] = p.smin_k; dst[i].params2[3] = p.partner_corner_radius;
                dst[i].params3[0] = p.blur_mix; dst[i].params3[1] = p.edge_width_px;
                dst[i].params3[2] = p.ripple_radius_px; dst[i].params3[3] = p.ripple_strength;
                dst[i].colors[0] = p.fill_rgba8; dst[i].colors[1] = p.border_rgba8;
                uint32_t rcx = 0u, rcy = 0u;
                std::memcpy(&rcx, &p.ripple_center[0], sizeof(uint32_t));
                std::memcpy(&rcy, &p.ripple_center[1], sizeof(uint32_t));
                dst[i].colors[2] = rcx; dst[i].colors[3] = rcy;
                dst[i].clip_rect[0] = p.clip_rect[0]; dst[i].clip_rect[1] = p.clip_rect[1];
                dst[i].clip_rect[2] = p.clip_rect[2]; dst[i].clip_rect[3] = p.clip_rect[3];
                dst[i].partner_rect[0] = p.partner_rect[0]; dst[i].partner_rect[1] = p.partner_rect[1];
                dst[i].partner_rect[2] = p.partner_rect[2]; dst[i].partner_rect[3] = p.partner_rect[3];
            }
            ctx->Unmap(prim_buf_.Get(), 0);
        }
    }

    GlyphPassUniforms gu{};
    gu.viewport_size[0] = static_cast<float>(vp_w); gu.viewport_size[1] = static_cast<float>(vp_h);
    gu.inv_viewport_size[0] = 1.0f / static_cast<float>(vp_w);
    gu.inv_viewport_size[1] = 1.0f / static_cast<float>(vp_h);
    gu.is_hdr_scrgb = is_hdr_scrgb ? 1.0f : 0.0f;
    gu.paper_white_scrgb = 1.0f;
    gu.has_luma_grid = 0.0f;
    gu.inv_atlas_h = 1.0f / static_cast<float>(std::max<uint32_t>(1u, atlas_.GetStats().height));

    const bool quad_ready = has_quads && EnsureQuadBuffer(device, static_cast<uint32_t>(quads_.size()));
    if (quad_ready) {
        const bool atlas_compacted = (atlas_.CompactionEpoch() != frame_atlas_compaction_epoch_);
        atlas_.SyncToGpu(ctx);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(ctx->Map(quad_buf_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            auto* dst = static_cast<GlyphQuadGpu*>(mapped.pData);
            for (size_t i = 0; i < quads_.size(); ++i) {
                const auto& qq = quads_[i];
                const auto& q = qq.quad;
                float dst_w = q.dst_rect[2];
                float dst_h = q.dst_rect[3];
                float uv[4] = {q.uv_rect[0], q.uv_rect[1], q.uv_rect[2], q.uv_rect[3]};
                if (atlas_compacted && qq.has_key && !atlas_.ResolveUvRect(qq.key, uv)) {
                    dst_w = 0.0f;
                    dst_h = 0.0f;
                }
                dst[i].dst_rect[0] = q.dst_rect[0]; dst[i].dst_rect[1] = q.dst_rect[1];
                dst[i].dst_rect[2] = dst_w; dst[i].dst_rect[3] = dst_h;
                dst[i].uv_rect[0] = uv[0]; dst[i].uv_rect[1] = uv[1];
                dst[i].uv_rect[2] = uv[2]; dst[i].uv_rect[3] = uv[3];
                dst[i].color_argb8 = q.color_rgba8;
                dst[i].flags = q.is_lcd_cleartype;
                dst[i]._pad[0] = 0u;
                dst[i]._pad[1] = 0u;
            }
            ctx->Unmap(quad_buf_.Get(), 0);
        }
    }

    if (last_ctx_ != ctx) {
        last_ctx_ = ctx;
        last_ctx1_.Reset();
        D3D11_FEATURE_DATA_D3D11_OPTIONS opts{};
        if (SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &opts, sizeof(opts))) && opts.ConstantBufferOffsetting) {
            (void)ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(last_ctx1_.Put()));
        }
    }
    uint32_t sdf_op_cnt = 0u, glyph_op_cnt = 0u;
    for (const auto& op : draw_ops_) {
        if (op.kind == DrawOpKind::Sdf && prim_ready && op.count > 0u) ++sdf_op_cnt;
        else if (op.kind == DrawOpKind::Glyph && quad_ready && op.count > 0u) ++glyph_op_cnt;
    }
    const bool use_cb1 = (last_ctx1_.Get() != nullptr);
    auto upload_cb = [&](ComRef<ID3D11Buffer>& buf, uint32_t& cap, uint32_t n_ops, DrawOpKind kind, auto& u) noexcept {
        if (!use_cb1 || n_ops == 0u || !EnsureCbSlots(device, buf, cap, n_ops, kCbSlotBytes)) return false;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(buf.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return false;
        uint32_t s = 0u;
        for (const auto& op : draw_ops_) {
            if (op.kind != kind || op.count == 0u) continue;
            u.base_instance = op.start;
            std::memcpy(static_cast<uint8_t*>(m.pData) + (s++) * kCbSlotBytes, &u, sizeof(u));
        }
        ctx->Unmap(buf.Get(), 0);
        return true;
    };
    auto bind_cb = [&](ID3D11Buffer* buf, bool use_off, uint32_t& slot, auto& u, uint32_t start) noexcept {
        ID3D11Buffer* cbs[1] = {buf};
        if (use_off) {
            const UINT fc = (slot++) * kCbSlotConsts, nc = kCbSlotConsts;
            last_ctx1_->VSSetConstantBuffers1(0, 1, cbs, &fc, &nc);
            last_ctx1_->PSSetConstantBuffers1(0, 1, cbs, &fc, &nc);
        } else {
            u.base_instance = start;
            MapUpload(ctx, buf, u);
            ctx->VSSetConstantBuffers(0, 1, cbs);
            ctx->PSSetConstantBuffers(0, 1, cbs);
        }
    };
    const bool sdf_cb1 = upload_cb(cb_sdf_, cb_sdf_cap_slots_, sdf_op_cnt, DrawOpKind::Sdf, su);
    const bool glyph_cb1 = upload_cb(cb_glyph_, cb_glyph_cap_slots_, glyph_op_cnt, DrawOpKind::Glyph, gu);
    enum class ActivePipe : uint8_t { None, Sdf, Tex, Glyph };
    ActivePipe active = ActivePipe::None;
    uint32_t sdf_slot = 0u, glyph_slot = 0u;
    ID3D11ShaderResourceView* const cloud_srv = snapshot_fresh
        ? (blur_slot->cloud_valid ? blur_slot->cloud_levels[0].srv.Get() : blur_slot->down_levels[1].srv.Get())
        : nullptr;
    for (const auto& op : draw_ops_) {
        if (op.kind == DrawOpKind::Sdf) {
            if (!prim_ready || op.count == 0u) continue;
            if (active != ActivePipe::Sdf) {
                ctx->VSSetSamplers(0, 1, samps);
                ctx->VSSetShader(vs_sdf_.Get(), nullptr, 0);
                ctx->PSSetShader(ps_sdf_.Get(), nullptr, 0);
                ID3D11ShaderResourceView* vs_srvs[3] = {prim_srv_.Get(), nullptr, snapshot_fresh ? blur_slot->luma_grid.srv.Get() : nullptr};
                ID3D11ShaderResourceView* ps_srvs[5] = {prim_srv_.Get(), snapshot_fresh ? blur_slot->down_levels[1].srv.Get() : nullptr,
                    snapshot_fresh ? blur_slot->luma_grid.srv.Get() : nullptr, snapshot_fresh ? blur_slot->scene_srv.Get() : nullptr, cloud_srv};
                ctx->VSSetShaderResources(0, 3, vs_srvs);
                ctx->PSSetShaderResources(0, 5, ps_srvs);
                active = ActivePipe::Sdf;
            }
            bind_cb(cb_sdf_.Get(), sdf_cb1, sdf_slot, su, op.start);
            ctx->DrawInstanced(6, op.count, 0, 0);
        } else if (op.kind == DrawOpKind::Tex) {
            if (tex_pool) { tex_pass_.DrawRange(ctx, tex_pool, tex_quads_.data() + op.start, op.count, vp_w, vp_h, is_hdr_scrgb); active = ActivePipe::Tex; }
        } else {
            if (!quad_ready || op.count == 0u) continue;
            if (active != ActivePipe::Glyph) {
                ctx->VSSetShader(vs_glyph_.Get(), nullptr, 0);
                ctx->PSSetShader(ps_glyph_.Get(), nullptr, 0);
                ID3D11ShaderResourceView* vs_srvs[1] = {quad_srv_.Get()};
                ID3D11ShaderResourceView* ps_srvs[2] = {nullptr, atlas_.Srv()};
                ctx->VSSetShaderResources(0, 1, vs_srvs);
                ctx->PSSetShaderResources(0, 2, ps_srvs);
                active = ActivePipe::Glyph;
            }
            bind_cb(cb_glyph_.Get(), glyph_cb1, glyph_slot, gu, op.start);
            ctx->DrawInstanced(6, op.count, 0, 0);
        }
    }
    ID3D11ShaderResourceView* null_srvs[5] = {};
    ID3D11SamplerState* null_samps[1] = {nullptr};
    ctx->VSSetShaderResources(0, 3, null_srvs);
    ctx->VSSetSamplers(0, 1, null_samps);
    ctx->PSSetShaderResources(0, 5, null_srvs);

    if (timer) timer->MarkUiEnd(ctx, has_prims || has_tex || has_quads);
}

} // namespace qv::rhi::detail
