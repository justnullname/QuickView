#include "rhi_internal.h"
#include "kawase_blur_bytecode.h"
#include <algorithm>
#include <cstring>

namespace qv::rhi::detail {

namespace {

struct alignas(16) KawaseUniforms {
    float inv_src_size[2] = {};
    float offset_px = 1.0f;
    float is_first_pass = 0.0f;
};
static_assert(sizeof(KawaseUniforms) == 16);

bool CreateRtTex(ID3D11Device* dev, uint32_t w, uint32_t h, DXGI_FORMAT fmt,
                 ComRef<ID3D11Texture2D>& tex,
                 ComRef<ID3D11RenderTargetView>& rtv,
                 ComRef<ID3D11ShaderResourceView>& srv) noexcept {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = std::max<uint32_t>(1u, w);
    td.Height = std::max<uint32_t>(1u, h);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, tex.Put()))) return false;
    if (FAILED(dev->CreateRenderTargetView(tex.Get(), nullptr, rtv.Put()))) return false;
    if (FAILED(dev->CreateShaderResourceView(tex.Get(), nullptr, srv.Put()))) return false;
    return true;
}

} // namespace

// ============================================================================
// GpuFrameTimer (3-frame ring of D3D11 Timestamp Queries, zero GPU stall)
// ============================================================================
bool GpuFrameTimer::Initialize(ID3D11Device* device) noexcept {
    Shutdown();
    if (!device) return false;

    D3D11_QUERY_DESC qd_disjoint{D3D11_QUERY_TIMESTAMP_DISJOINT, 0u};
    D3D11_QUERY_DESC qd_ts{D3D11_QUERY_TIMESTAMP, 0u};
    for (uint32_t i = 0; i < kRingSize; ++i) {
        if (FAILED(device->CreateQuery(&qd_disjoint, slots_[i].disjoint.Put())) ||
            FAILED(device->CreateQuery(&qd_ts, slots_[i].ts_start.Put())) ||
            FAILED(device->CreateQuery(&qd_ts, slots_[i].ts_canvas_end.Put())) ||
            FAILED(device->CreateQuery(&qd_ts, slots_[i].ts_blur_end.Put())) ||
            FAILED(device->CreateQuery(&qd_ts, slots_[i].ts_ui_end.Put()))) {
            Shutdown();
            return false;
        }
    }
    return true;
}

void GpuFrameTimer::Shutdown() noexcept {
    for (auto& s : slots_) {
        s.disjoint.Reset();
        s.ts_start.Reset();
        s.ts_canvas_end.Reset();
        s.ts_blur_end.Reset();
        s.ts_ui_end.Reset();
        s.in_flight = false;
    }
    write_idx_ = 0u;
    frame_open_ = false;
}

void GpuFrameTimer::BeginFrame(ID3D11DeviceContext* ctx) noexcept {
    if (!ctx || !slots_[write_idx_].disjoint) return;
    auto& s = slots_[write_idx_];
    ctx->Begin(s.disjoint.Get());
    ctx->End(s.ts_start.Get());
    s.blur_ran = false;
    s.blur_reused = false;
    s.ui_ran = false;
    frame_open_ = true;
}

void GpuFrameTimer::MarkCanvasEnd(ID3D11DeviceContext* ctx) noexcept {
    if (!frame_open_ || !ctx) return;
    ctx->End(slots_[write_idx_].ts_canvas_end.Get());
}

void GpuFrameTimer::MarkBlurEnd(ID3D11DeviceContext* ctx, bool blur_ran, bool blur_reused) noexcept {
    if (!frame_open_ || !ctx) return;
    auto& s = slots_[write_idx_];
    s.blur_ran = blur_ran;
    s.blur_reused = blur_reused;
    ctx->End(s.ts_blur_end.Get());
}

void GpuFrameTimer::MarkUiEnd(ID3D11DeviceContext* ctx, bool ui_ran) noexcept {
    if (!frame_open_ || !ctx) return;
    auto& s = slots_[write_idx_];
    s.ui_ran = ui_ran;
    ctx->End(s.ts_ui_end.Get());
}

void GpuFrameTimer::EndFrameAndPoll(ID3D11DeviceContext* ctx, GpuFrameTimings& io_timings) noexcept {
    if (!frame_open_ || !ctx) return;
    auto& ws = slots_[write_idx_];
    ctx->End(ws.disjoint.Get());
    ws.in_flight = true;
    frame_open_ = false;

    const uint32_t read_idx = (write_idx_ + 1u) % kRingSize;
    write_idx_ = read_idx;

    auto& rs = slots_[read_idx];
    if (!rs.in_flight || !rs.disjoint) return;

    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
    if (ctx->GetData(rs.disjoint.Get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK) {
        uint64_t t0 = 0, t1 = 0, t2 = 0, t3 = 0;
        const bool ok = !dj.Disjoint && dj.Frequency > 0 &&
            (ctx->GetData(rs.ts_start.Get(), &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK) &&
            (ctx->GetData(rs.ts_canvas_end.Get(), &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK) &&
            (ctx->GetData(rs.ts_blur_end.Get(), &t2, sizeof(t2), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK) &&
            (ctx->GetData(rs.ts_ui_end.Get(), &t3, sizeof(t3), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK);
        if (ok) {
            const double inv_ms = 1000.0 / static_cast<double>(dj.Frequency);
            io_timings.canvas_ms = (t1 >= t0) ? static_cast<float>((t1 - t0) * inv_ms) : 0.0f;
            io_timings.blur_ms = (rs.blur_ran && t2 >= t1) ? static_cast<float>((t2 - t1) * inv_ms) : 0.0f;
            io_timings.ui_ms = (rs.ui_ran && t3 >= t2) ? static_cast<float>((t3 - t2) * inv_ms) : 0.0f;
            io_timings.blur_reused_snapshot = rs.blur_reused;
            io_timings.valid = true;
        }
        rs.in_flight = false;
    }
}

// ============================================================================
// SdfUiBatcher Pass 1: Screen-Space Dual Kawase Pyramid + 1/32 LumaGrid
// ============================================================================
bool SdfUiBatcher::InitializeKawaseShaders(ID3D11Device* device) noexcept {
    if (FAILED(device->CreateVertexShader(shaders::kKawaseVsBytecode, sizeof(shaders::kKawaseVsBytecode), nullptr, vs_kawase_.Put())) ||
        FAILED(device->CreatePixelShader(shaders::kKawaseDownPsBytecode, sizeof(shaders::kKawaseDownPsBytecode), nullptr, ps_kawase_down_.Put())) ||
        FAILED(device->CreatePixelShader(shaders::kKawaseUpPsBytecode, sizeof(shaders::kKawaseUpPsBytecode), nullptr, ps_kawase_up_.Put())) ||
        FAILED(device->CreatePixelShader(shaders::kKawaseLumaPsBytecode, sizeof(shaders::kKawaseLumaPsBytecode), nullptr, ps_kawase_luma_.Put()))) {
        return false;
    }
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(KawaseUniforms);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    return SUCCEEDED(device->CreateBuffer(&bd, nullptr, cb_kawase_.Put()));
}

bool SdfUiBatcher::EnsureBlurPyramid(ID3D11Device* device, uint32_t w, uint32_t h,
                                     DXGI_FORMAT scene_fmt) noexcept {
    if (blur_vp_w_ == w && blur_vp_h_ == h && blur_scene_fmt_ == scene_fmt &&
        scene_tex_ && down_levels_[0].tex && up_levels_[2].tex && luma_grid_.tex) {
        return true;
    }
    ReleaseBlurPyramid();
    if (!device || w == 0u || h == 0u) return false;

    D3D11_TEXTURE2D_DESC sd{};
    sd.Width = w;
    sd.Height = h;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    sd.Format = scene_fmt;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_DEFAULT;
    sd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&sd, nullptr, scene_tex_.Put())) ||
        FAILED(device->CreateShaderResourceView(scene_tex_.Get(), nullptr, scene_srv_.Put()))) {
        ReleaseBlurPyramid();
        return false;
    }

    const DXGI_FORMAT pyr_fmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
    uint32_t lw = w, lh = h;
    for (int i = 0; i < 4; ++i) {
        lw = std::max<uint32_t>(1u, (lw + 1u) / 2u);
        lh = std::max<uint32_t>(1u, (lh + 1u) / 2u);
        down_levels_[i].w = lw;
        down_levels_[i].h = lh;
        if (!CreateRtTex(device, lw, lh, pyr_fmt,
                         down_levels_[i].tex, down_levels_[i].rtv, down_levels_[i].srv)) {
            ReleaseBlurPyramid();
            return false;
        }
    }

    const int down_ref[3] = {2, 1, 0};
    for (int i = 0; i < 3; ++i) {
        up_levels_[i].w = down_levels_[down_ref[i]].w;
        up_levels_[i].h = down_levels_[down_ref[i]].h;
        if (!CreateRtTex(device, up_levels_[i].w, up_levels_[i].h, pyr_fmt,
                         up_levels_[i].tex, up_levels_[i].rtv, up_levels_[i].srv)) {
            ReleaseBlurPyramid();
            return false;
        }
    }

    luma_grid_.w = std::max<uint32_t>(1u, (down_levels_[3].w + 1u) / 2u);
    luma_grid_.h = std::max<uint32_t>(1u, (down_levels_[3].h + 1u) / 2u);
    if (!CreateRtTex(device, luma_grid_.w, luma_grid_.h, DXGI_FORMAT_R8_UNORM,
                     luma_grid_.tex, luma_grid_.rtv, luma_grid_.srv)) {
        ReleaseBlurPyramid();
        return false;
    }

    blur_vp_w_ = w;
    blur_vp_h_ = h;
    blur_scene_fmt_ = scene_fmt;
    blur_snapshot_valid_ = false;
    return true;
}

void SdfUiBatcher::ReleaseBlurPyramid() noexcept {
    scene_srv_.Reset();
    scene_tex_.Reset();
    for (auto& l : down_levels_) { l.srv.Reset(); l.rtv.Reset(); l.tex.Reset(); l.w = l.h = 0; }
    for (auto& l : up_levels_)   { l.srv.Reset(); l.rtv.Reset(); l.tex.Reset(); l.w = l.h = 0; }
    luma_grid_.srv.Reset(); luma_grid_.rtv.Reset(); luma_grid_.tex.Reset(); luma_grid_.w = luma_grid_.h = 0;
    blur_vp_w_ = 0u;
    blur_vp_h_ = 0u;
    blur_scene_fmt_ = DXGI_FORMAT_UNKNOWN;
    blur_snapshot_valid_ = false;
}

void SdfUiBatcher::RunKawasePass(ID3D11DeviceContext* ctx, ID3D11PixelShader* ps,
                                 ID3D11ShaderResourceView* src_srv, uint32_t src_w, uint32_t src_h,
                                 ID3D11RenderTargetView* dst_rtv, uint32_t dst_w, uint32_t dst_h,
                                 float offset_px, bool is_first_pass) noexcept {
    ID3D11ShaderResourceView* null_srv[1] = {nullptr};
    ctx->PSSetShaderResources(0, 1, null_srv);
    ctx->OMSetRenderTargets(1, &dst_rtv, nullptr);

    D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(dst_w), static_cast<float>(dst_h), 0.0f, 1.0f};
    ctx->RSSetViewports(1, &vp);

    KawaseUniforms ku{};
    ku.inv_src_size[0] = 1.0f / static_cast<float>(std::max<uint32_t>(1u, src_w));
    ku.inv_src_size[1] = 1.0f / static_cast<float>(std::max<uint32_t>(1u, src_h));
    ku.offset_px = offset_px;
    ku.is_first_pass = is_first_pass ? 1.0f : 0.0f;
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(ctx->Map(cb_kawase_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        std::memcpy(m.pData, &ku, sizeof(ku));
        ctx->Unmap(cb_kawase_.Get(), 0);
    }

    ID3D11Buffer* cbs[1] = {cb_kawase_.Get()};
    ctx->PSSetConstantBuffers(0, 1, cbs);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->PSSetShaderResources(0, 1, &src_srv);
    ctx->Draw(3, 0);
    ctx->PSSetShaderResources(0, 1, null_srv);
}

void SdfUiBatcher::ExecuteKawasePassIfNeeded(ID3D11Device* device,
                                             ID3D11DeviceContext* ctx,
                                             ID3D11Texture2D* back_buf,
                                             uint32_t vp_w,
                                             uint32_t vp_h,
                                             uint64_t canvas_epoch,
                                             bool& out_blur_ran,
                                             bool& out_blur_reused) noexcept {
    out_blur_ran = false;
    out_blur_reused = false;
    if (!glass_blur_enabled_ || active_glass_count_ == 0u || !back_buf) return;

    D3D11_TEXTURE2D_DESC bdesc{};
    back_buf->GetDesc(&bdesc);
    if (!EnsureBlurPyramid(device, vp_w, vp_h, bdesc.Format)) return;

    if (blur_snapshot_valid_ && last_blurred_epoch_ == canvas_epoch) {
        out_blur_reused = true;
        return;
    }

    const float blend_zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ctx->OMSetBlendState(blend_opaque_.Get(), blend_zero, 0xFFFFFFFFu);
    ctx->VSSetShader(vs_kawase_.Get(), nullptr, 0);
    ctx->CopyResource(scene_tex_.Get(), back_buf);

    const float k_scale = std::clamp((blur_radius_px_ / 18.0f) * dpi_scale_, 0.5f, 2.5f);
    RunKawasePass(ctx, ps_kawase_down_.Get(), scene_srv_.Get(), vp_w, vp_h,
                  down_levels_[0].rtv.Get(), down_levels_[0].w, down_levels_[0].h, 1.0f * k_scale, true);
    for (int i = 1; i < 4; ++i) {
        RunKawasePass(ctx, ps_kawase_down_.Get(),
                      down_levels_[i - 1].srv.Get(), down_levels_[i - 1].w, down_levels_[i - 1].h,
                      down_levels_[i].rtv.Get(), down_levels_[i].w, down_levels_[i].h, 1.25f * k_scale, false);
    }

    RunKawasePass(ctx, ps_kawase_luma_.Get(),
                  down_levels_[3].srv.Get(), down_levels_[3].w, down_levels_[3].h,
                  luma_grid_.rtv.Get(), luma_grid_.w, luma_grid_.h, 0.5f, false);

    RunKawasePass(ctx, ps_kawase_up_.Get(),
                  down_levels_[3].srv.Get(), down_levels_[3].w, down_levels_[3].h,
                  up_levels_[0].rtv.Get(), up_levels_[0].w, up_levels_[0].h, 1.0f * k_scale, false);
    RunKawasePass(ctx, ps_kawase_up_.Get(),
                  up_levels_[0].srv.Get(), up_levels_[0].w, up_levels_[0].h,
                  up_levels_[1].rtv.Get(), up_levels_[1].w, up_levels_[1].h, 1.0f * k_scale, false);
    RunKawasePass(ctx, ps_kawase_up_.Get(),
                  up_levels_[1].srv.Get(), up_levels_[1].w, up_levels_[1].h,
                  up_levels_[2].rtv.Get(), up_levels_[2].w, up_levels_[2].h, 1.0f * k_scale, false);

    last_blurred_epoch_ = canvas_epoch;
    blur_snapshot_valid_ = true;
    out_blur_ran = true;
}

} // namespace qv::rhi::detail
