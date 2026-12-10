#include "rhi_internal.h"
#include "kawase_blur_bytecode.h"
#include <algorithm>
#include <cmath>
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

    const uint32_t next_write = (write_idx_ + 1u) % kRingSize;
    write_idx_ = next_write;

    // Drain completed ring slots in chronological order (oldest -> newest) without blocking,
    // so steady-state frames immediately observe blur_ms = 0.00ms instead of stalling on a 2-frame-old blur.
    for (uint32_t offset = 0u; offset < kRingSize; ++offset) {
        const uint32_t idx = (write_idx_ + offset) % kRingSize;
        auto& rs = slots_[idx];
        if (!rs.in_flight || !rs.disjoint) continue;

        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        if (ctx->GetData(rs.disjoint.Get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
            break;
        }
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
        scene_tex_ && down_levels_[0].tex && up_levels_[0].tex && luma_grid_.tex) {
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

    // Use 32bpp RGBA8 for SDR swapchains (halves GPU memory bandwidth) and FP16 only for HDR scRGB.
    const DXGI_FORMAT pyr_fmt = (scene_fmt == DXGI_FORMAT_R16G16B16A16_FLOAT)
                                    ? DXGI_FORMAT_R16G16B16A16_FLOAT
                                    : DXGI_FORMAT_R8G8B8A8_UNORM;
    // Proper 2x decimation chain (1/2 -> 1/4 -> 1/8 -> 1/4) eliminates high-frequency Nyquist shimmer
    // while ROI-scissoring keeps dynamic Blur GPU time far below 0.5ms.
    uint32_t lw = w, lh = h;
    for (int i = 0; i < 3; ++i) {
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

    up_levels_[0].w = down_levels_[1].w;
    up_levels_[0].h = down_levels_[1].h;
    if (!CreateRtTex(device, up_levels_[0].w, up_levels_[0].h, pyr_fmt,
                     up_levels_[0].tex, up_levels_[0].rtv, up_levels_[0].srv)) {
        ReleaseBlurPyramid();
        return false;
    }

    luma_grid_.w = std::max<uint32_t>(1u, (down_levels_[2].w + 1u) / 2u);
    luma_grid_.h = std::max<uint32_t>(1u, (down_levels_[2].h + 1u) / 2u);
    if (!CreateRtTex(device, luma_grid_.w, luma_grid_.h, DXGI_FORMAT_R8G8_UNORM,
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
                                 float offset_px, bool is_first_pass,
                                 const D3D11_RECT* scissor_rects, uint32_t scissor_count) noexcept {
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
    if (scissor_rects && scissor_count > 0u) {
        for (uint32_t i = 0u; i < scissor_count; ++i) {
            ctx->RSSetScissorRects(1, &scissor_rects[i]);
            ctx->Draw(3, 0);
        }
    } else {
        ctx->Draw(3, 0);
    }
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

    // Build up to 4 merged padded glass ROIs so dynamic zoom/pan only copies & blurs
    // the ~3-8% screen area actually covered by glass capsules instead of 100% of the viewport.
    struct RoiPx { LONG x0, y0, x1, y1; };
    RoiPx rois[4]{};
    uint32_t roi_count = 0u;
    const LONG pad = static_cast<LONG>(std::ceil(56.0f * dpi_scale_));
    const LONG max_w = static_cast<LONG>(vp_w);
    const LONG max_h = static_cast<LONG>(vp_h);

    auto add_roi = [&](const float r[4]) {
        if (r[2] <= 0.5f || r[3] <= 0.5f) return;
        RoiPx nr{
            std::clamp<LONG>(static_cast<LONG>(std::floor(r[0])) - pad, 0, max_w),
            std::clamp<LONG>(static_cast<LONG>(std::floor(r[1])) - pad, 0, max_h),
            std::clamp<LONG>(static_cast<LONG>(std::ceil(r[0] + r[2])) + pad, 0, max_w),
            std::clamp<LONG>(static_cast<LONG>(std::ceil(r[1] + r[3])) + pad, 0, max_h)
        };
        if (nr.x1 <= nr.x0 || nr.y1 <= nr.y0) return;
        for (uint32_t i = 0u; i < roi_count; ++i) {
            if (nr.x0 <= rois[i].x1 && nr.x1 >= rois[i].x0 &&
                nr.y0 <= rois[i].y1 && nr.y1 >= rois[i].y0) {
                rois[i].x0 = std::min(rois[i].x0, nr.x0);
                rois[i].y0 = std::min(rois[i].y0, nr.y0);
                rois[i].x1 = std::max(rois[i].x1, nr.x1);
                rois[i].y1 = std::max(rois[i].y1, nr.y1);
                return;
            }
        }
        if (roi_count < 4u) {
            rois[roi_count++] = nr;
        } else {
            rois[0].x0 = std::min(rois[0].x0, nr.x0);
            rois[0].y0 = std::min(rois[0].y0, nr.y0);
            rois[0].x1 = std::max(rois[0].x1, nr.x1);
            rois[0].y1 = std::max(rois[0].y1, nr.y1);
        }
    };

    for (const auto& p : prims_) {
        if (p.glass_strength > 0.001f) {
            add_roi(p.rect);
            if (p.smin_k > 0.01f) add_roi(p.partner_rect);
        }
    }

    uint64_t roi_area = 0u;
    for (uint32_t i = 0u; i < roi_count; ++i) {
        roi_area += static_cast<uint64_t>(rois[i].x1 - rois[i].x0) *
                    static_cast<uint64_t>(rois[i].y1 - rois[i].y0);
    }
    const bool use_roi = (roi_count > 0u) && rast_scissor_ &&
                         (roi_area * 100ull < static_cast<uint64_t>(vp_w) * vp_h * 65ull);

    if (use_roi) {
        for (uint32_t i = 0u; i < roi_count; ++i) {
            D3D11_BOX box{
                static_cast<UINT>(rois[i].x0), static_cast<UINT>(rois[i].y0), 0u,
                static_cast<UINT>(rois[i].x1), static_cast<UINT>(rois[i].y1), 1u
            };
            ctx->CopySubresourceRegion(scene_tex_.Get(), 0u, box.left, box.top, 0u, back_buf, 0u, &box);
        }
        ctx->RSSetState(rast_scissor_.Get());
    } else {
        ctx->CopyResource(scene_tex_.Get(), back_buf);
    }

    auto build_scissors = [&](uint32_t dst_w, uint32_t dst_h, D3D11_RECT out_sr[4]) -> uint32_t {
        if (!use_roi) return 0u;
        const float sx = static_cast<float>(dst_w) / static_cast<float>(vp_w);
        const float sy = static_cast<float>(dst_h) / static_cast<float>(vp_h);
        for (uint32_t i = 0u; i < roi_count; ++i) {
            out_sr[i].left   = std::clamp<LONG>(static_cast<LONG>(std::floor(rois[i].x0 * sx)) - 2, 0, static_cast<LONG>(dst_w));
            out_sr[i].top    = std::clamp<LONG>(static_cast<LONG>(std::floor(rois[i].y0 * sy)) - 2, 0, static_cast<LONG>(dst_h));
            out_sr[i].right  = std::clamp<LONG>(static_cast<LONG>(std::ceil(rois[i].x1 * sx)) + 2, 0, static_cast<LONG>(dst_w));
            out_sr[i].bottom = std::clamp<LONG>(static_cast<LONG>(std::ceil(rois[i].y1 * sy)) + 2, 0, static_cast<LONG>(dst_h));
        }
        return roi_count;
    };

    const float k_scale = std::clamp((blur_radius_px_ / 18.0f) * dpi_scale_, 0.5f, 2.2f);
    D3D11_RECT sr[4]{};
    uint32_t sr_n = build_scissors(down_levels_[0].w, down_levels_[0].h, sr);
    RunKawasePass(ctx, ps_kawase_down_.Get(), scene_srv_.Get(), vp_w, vp_h,
                  down_levels_[0].rtv.Get(), down_levels_[0].w, down_levels_[0].h, 1.0f * k_scale, true,
                  sr_n ? sr : nullptr, sr_n);

    sr_n = build_scissors(down_levels_[1].w, down_levels_[1].h, sr);
    RunKawasePass(ctx, ps_kawase_down_.Get(),
                  down_levels_[0].srv.Get(), down_levels_[0].w, down_levels_[0].h,
                  down_levels_[1].rtv.Get(), down_levels_[1].w, down_levels_[1].h, 1.25f * k_scale, false,
                  sr_n ? sr : nullptr, sr_n);

    sr_n = build_scissors(down_levels_[2].w, down_levels_[2].h, sr);
    RunKawasePass(ctx, ps_kawase_down_.Get(),
                  down_levels_[1].srv.Get(), down_levels_[1].w, down_levels_[1].h,
                  down_levels_[2].rtv.Get(), down_levels_[2].w, down_levels_[2].h, 1.25f * k_scale, false,
                  sr_n ? sr : nullptr, sr_n);

    sr_n = build_scissors(luma_grid_.w, luma_grid_.h, sr);
    RunKawasePass(ctx, ps_kawase_luma_.Get(),
                  down_levels_[2].srv.Get(), down_levels_[2].w, down_levels_[2].h,
                  luma_grid_.rtv.Get(), luma_grid_.w, luma_grid_.h, 0.5f, false,
                  sr_n ? sr : nullptr, sr_n);

    sr_n = build_scissors(up_levels_[0].w, up_levels_[0].h, sr);
    RunKawasePass(ctx, ps_kawase_up_.Get(),
                  down_levels_[2].srv.Get(), down_levels_[2].w, down_levels_[2].h,
                  up_levels_[0].rtv.Get(), up_levels_[0].w, up_levels_[0].h, 1.25f * k_scale, false,
                  sr_n ? sr : nullptr, sr_n);

    if (use_roi) {
        ctx->RSSetState(rast_no_cull_.Get());
    }

    last_blurred_epoch_ = canvas_epoch;
    blur_snapshot_valid_ = true;
    out_blur_ran = true;
}

} // namespace qv::rhi::detail
