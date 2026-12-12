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
    InvalidateBlurSnapshot();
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
    InvalidateBlurSnapshot();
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

    const float k_scale = std::clamp((blur_radius_px_ / 18.0f) * dpi_scale_, 0.5f, 2.2f);
    const bool same_snapshot = blur_snapshot_valid_ &&
                               (last_blurred_epoch_ == canvas_epoch) &&
                               (std::fabs(last_blur_k_scale_ - k_scale) <= 1e-4f);
    if (same_snapshot && blur_snapshot_full_viewport_) {
        out_blur_reused = true;
        return;
    }

    const LONG max_w = static_cast<LONG>(vp_w);
    const LONG max_h = static_cast<LONG>(vp_h);

    auto compute_req_rect = [&](const SdfPrimitive& p, BlurCoverageRect& out) -> bool {
        if (p.glass_strength <= 0.001f || p.rect[2] <= 0.5f || p.rect[3] <= 0.5f) return false;
        float min_x = p.rect[0];
        float min_y = p.rect[1];
        float max_x = p.rect[0] + p.rect[2];
        float max_y = p.rect[1] + p.rect[3];
        float smin_pad = 0.0f;
        if (p.smin_k > 0.01f && p.partner_rect[2] > 0.5f && p.partner_rect[3] > 0.5f) {
            min_x = std::min(min_x, p.partner_rect[0]);
            min_y = std::min(min_y, p.partner_rect[1]);
            max_x = std::max(max_x, p.partner_rect[0] + p.partner_rect[2]);
            max_y = std::max(max_y, p.partner_rect[1] + p.partner_rect[3]);
            smin_pad = std::ceil(p.smin_k * 0.5f);
        }

        const float min_half = std::max(std::min(p.rect[2], p.rect[3]) * 0.5f, 1.0f);
        const float eff_refr = std::min(std::max(p.refraction_px, 0.0f), min_half * 0.65f);
        const float disp_frac = std::clamp(p.dispersion_px, 0.0f, 0.14f);
        float refr_pad = eff_refr * (1.0f + disp_frac) + 0.85f * dpi_scale_ + 1.0f;
        if (p.ripple_strength > 0.001f) {
            refr_pad += (4.0f * dpi_scale_ + std::max(p.refraction_px, 0.0f) * 0.25f) * (1.0f + disp_frac);
        }

        float sh_pad_x = 0.0f;
        float sh_pad_b = 0.0f;
        if (p.shadow_sigma > 0.25f && p.shadow_alpha > 0.001f) {
            const float sh_off = std::max(p.shadow_sigma * 0.55f, 3.5f * dpi_scale_);
            sh_pad_x = p.shadow_sigma * 3.0f;
            sh_pad_b = p.shadow_sigma * 3.0f + sh_off;
        }

        const LONG pad_x = static_cast<LONG>(std::ceil(std::max(refr_pad, sh_pad_x) + smin_pad));
        const LONG pad_t = static_cast<LONG>(std::ceil(refr_pad + smin_pad));
        const LONG pad_b = static_cast<LONG>(std::ceil(std::max(refr_pad, sh_pad_b) + smin_pad));

        out.x0 = std::clamp<LONG>(static_cast<LONG>(std::floor(min_x)) - pad_x, 0, max_w);
        out.y0 = std::clamp<LONG>(static_cast<LONG>(std::floor(min_y)) - pad_t, 0, max_h);
        out.x1 = std::clamp<LONG>(static_cast<LONG>(std::ceil(max_x)) + pad_x, 0, max_w);
        out.y1 = std::clamp<LONG>(static_cast<LONG>(std::ceil(max_y)) + pad_b, 0, max_h);
        return (out.x1 > out.x0 && out.y1 > out.y0);
    };

    auto is_rect_covered = [](const BlurCoverageRect& req,
                              const BlurCoverageRect* cov, uint32_t cov_count) -> bool {
        for (uint32_t i = 0u; i < cov_count; ++i) {
            if (req.x0 >= cov[i].x0 && req.y0 >= cov[i].y0 &&
                req.x1 <= cov[i].x1 && req.y1 <= cov[i].y1) {
                return true;
            }
        }
        return false;
    };

    bool force_full_viewport = false;
    if (same_snapshot) {
        bool all_covered = true;
        for (const auto& p : prims_) {
            BlurCoverageRect req{};
            if (!compute_req_rect(p, req)) continue;
            if (!is_rect_covered(req, covered_rects_, covered_rect_count_)) {
                all_covered = false;
                break;
            }
        }
        if (all_covered) {
            out_blur_reused = true;
            return;
        }
        // One-shot full-viewport promotion on same-epoch coverage miss avoids repeated partial-ROI churn
        // and cross-ROI luma_grid/border contamination when panels reveal or slide in.
        force_full_viewport = true;
    }

    const float blend_zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ctx->OMSetBlendState(blend_opaque_.Get(), blend_zero, 0xFFFFFFFFu);
    ctx->VSSetShader(vs_kawase_.Get(), nullptr, 0);

    // Build up to 4 merged padded glass ROIs so dynamic zoom/pan only copies & blurs
    // the ~3-8% screen area actually covered by glass capsules instead of 100% of the viewport.
    // Kawase multi-pass tap reach is (28.5 * k_scale + 7.5) full-res px for up_levels_[0] plus
    // per-mip scissor quantization and luma_grid 1/16 bilinear margins.
    const LONG apron_pad = static_cast<LONG>(
        std::ceil(std::max(28.5f * k_scale + 28.0f, 8.5f * k_scale + 50.0f)));

    BlurCoverageRect rois[4]{};
    uint32_t roi_count = 0u;

    auto add_padded_roi = [&](const BlurCoverageRect& req) {
        BlurCoverageRect nr{
            std::clamp<LONG>(req.x0 - apron_pad, 0, max_w),
            std::clamp<LONG>(req.y0 - apron_pad, 0, max_h),
            std::clamp<LONG>(req.x1 + apron_pad, 0, max_w),
            std::clamp<LONG>(req.y1 + apron_pad, 0, max_h)
        };
        if (nr.x1 <= nr.x0 || nr.y1 <= nr.y0) return;

        bool merged = true;
        while (merged) {
            merged = false;
            for (uint32_t i = 0u; i < roi_count; ++i) {
                if (nr.x0 <= rois[i].x1 && nr.x1 >= rois[i].x0 &&
                    nr.y0 <= rois[i].y1 && nr.y1 >= rois[i].y0) {
                    nr.x0 = std::min(nr.x0, rois[i].x0);
                    nr.y0 = std::min(nr.y0, rois[i].y0);
                    nr.x1 = std::max(nr.x1, rois[i].x1);
                    nr.y1 = std::max(nr.y1, rois[i].y1);
                    rois[i] = rois[--roi_count];
                    merged = true;
                    break;
                }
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

    if (!force_full_viewport) {
        for (const auto& p : prims_) {
            BlurCoverageRect req{};
            if (compute_req_rect(p, req)) {
                add_padded_roi(req);
            }
        }
    }

    uint64_t roi_area = 0u;
    for (uint32_t i = 0u; i < roi_count; ++i) {
        roi_area += static_cast<uint64_t>(rois[i].x1 - rois[i].x0) *
                    static_cast<uint64_t>(rois[i].y1 - rois[i].y0);
    }
    bool use_roi = !force_full_viewport && (roi_count > 0u) && rast_scissor_ &&
                   (roi_area * 100ull < static_cast<uint64_t>(vp_w) * vp_h * 65ull);

    auto propagate_axis = [](LONG s0, LONG s1, uint32_t src_n, uint32_t dst_n,
                             float tap_off, LONG& d0, LONG& d1) {
        const float ratio = static_cast<float>(dst_n) / static_cast<float>(std::max<uint32_t>(1u, src_n));
        const LONG dn = static_cast<LONG>(dst_n);
        if (s0 <= 0) {
            d0 = 0;
        } else {
            d0 = std::clamp<LONG>(
                static_cast<LONG>(std::ceil((static_cast<float>(s0) + 0.5f + tap_off) * ratio - 0.5f + 1e-3f)),
                0, dn);
        }
        if (s1 >= static_cast<LONG>(src_n)) {
            d1 = dn;
        } else {
            d1 = std::clamp<LONG>(
                static_cast<LONG>(std::floor((static_cast<float>(s1) - 0.5f - tap_off) * ratio + 0.5f - 1e-3f)),
                0, dn);
        }
    };

    auto propagate_scissor = [&](const D3D11_RECT& src, uint32_t src_w, uint32_t src_h,
                                 uint32_t dst_w, uint32_t dst_h, float tap_off,
                                 D3D11_RECT& dst) -> bool {
        propagate_axis(src.left, src.right, src_w, dst_w, tap_off, dst.left, dst.right);
        propagate_axis(src.top, src.bottom, src_h, dst_h, tap_off, dst.top, dst.bottom);
        return (dst.right > dst.left && dst.bottom > dst.top);
    };

    D3D11_RECT sr_d0[4]{};
    D3D11_RECT sr_d1[4]{};
    D3D11_RECT sr_d2[4]{};
    D3D11_RECT sr_lg[4]{};
    D3D11_RECT sr_u0[4]{};
    BlurCoverageRect valid_rects[4]{};

    if (use_roi) {
        for (uint32_t i = 0u; i < roi_count; ++i) {
            const D3D11_RECT src_box{rois[i].x0, rois[i].y0, rois[i].x1, rois[i].y1};
            if (!propagate_scissor(src_box, vp_w, vp_h, down_levels_[0].w, down_levels_[0].h,
                                   std::max(1.0f * k_scale, 0.5f), sr_d0[i]) ||
                !propagate_scissor(sr_d0[i], down_levels_[0].w, down_levels_[0].h,
                                   down_levels_[1].w, down_levels_[1].h,
                                   std::max(1.25f * k_scale, 0.5f), sr_d1[i]) ||
                !propagate_scissor(sr_d1[i], down_levels_[1].w, down_levels_[1].h,
                                   down_levels_[2].w, down_levels_[2].h,
                                   std::max(1.25f * k_scale, 0.5f), sr_d2[i]) ||
                !propagate_scissor(sr_d2[i], down_levels_[2].w, down_levels_[2].h,
                                   luma_grid_.w, luma_grid_.h, 0.5f, sr_lg[i]) ||
                !propagate_scissor(sr_d2[i], down_levels_[2].w, down_levels_[2].h,
                                   up_levels_[0].w, up_levels_[0].h,
                                   2.0f * std::max(1.25f * k_scale, 0.5f), sr_u0[i])) {
                use_roi = false;
                break;
            }

            D3D11_RECT uv_full{}, lg_full{};
            (void)propagate_scissor(sr_u0[i], up_levels_[0].w, up_levels_[0].h, vp_w, vp_h, 0.0f, uv_full);
            (void)propagate_scissor(sr_lg[i], luma_grid_.w, luma_grid_.h, vp_w, vp_h, 0.0f, lg_full);

            const LONG sx0 = (rois[i].x0 <= 0) ? 0 : std::min(rois[i].x0 + 1, max_w);
            const LONG sy0 = (rois[i].y0 <= 0) ? 0 : std::min(rois[i].y0 + 1, max_h);
            const LONG sx1 = (rois[i].x1 >= max_w) ? max_w : std::max<LONG>(rois[i].x1 - 1, 0);
            const LONG sy1 = (rois[i].y1 >= max_h) ? max_h : std::max<LONG>(rois[i].y1 - 1, 0);

            valid_rects[i].x0 = std::max(sx0, std::max(uv_full.left, lg_full.left));
            valid_rects[i].y0 = std::max(sy0, std::max(uv_full.top, lg_full.top));
            valid_rects[i].x1 = std::min(sx1, std::min(uv_full.right, lg_full.right));
            valid_rects[i].y1 = std::min(sy1, std::min(uv_full.bottom, lg_full.bottom));
            if (valid_rects[i].x1 <= valid_rects[i].x0 || valid_rects[i].y1 <= valid_rects[i].y0) {
                use_roi = false;
                break;
            }
        }
        if (use_roi) {
            for (const auto& p : prims_) {
                BlurCoverageRect req{};
                if (compute_req_rect(p, req) && !is_rect_covered(req, valid_rects, roi_count)) {
                    use_roi = false;
                    break;
                }
            }
        }
    }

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

    const uint32_t sr_n = use_roi ? roi_count : 0u;
    RunKawasePass(ctx, ps_kawase_down_.Get(), scene_srv_.Get(), vp_w, vp_h,
                  down_levels_[0].rtv.Get(), down_levels_[0].w, down_levels_[0].h, 1.0f * k_scale, true,
                  sr_n ? sr_d0 : nullptr, sr_n);

    RunKawasePass(ctx, ps_kawase_down_.Get(),
                  down_levels_[0].srv.Get(), down_levels_[0].w, down_levels_[0].h,
                  down_levels_[1].rtv.Get(), down_levels_[1].w, down_levels_[1].h, 1.25f * k_scale, false,
                  sr_n ? sr_d1 : nullptr, sr_n);

    RunKawasePass(ctx, ps_kawase_down_.Get(),
                  down_levels_[1].srv.Get(), down_levels_[1].w, down_levels_[1].h,
                  down_levels_[2].rtv.Get(), down_levels_[2].w, down_levels_[2].h, 1.25f * k_scale, false,
                  sr_n ? sr_d2 : nullptr, sr_n);

    RunKawasePass(ctx, ps_kawase_luma_.Get(),
                  down_levels_[2].srv.Get(), down_levels_[2].w, down_levels_[2].h,
                  luma_grid_.rtv.Get(), luma_grid_.w, luma_grid_.h, 0.5f, false,
                  sr_n ? sr_lg : nullptr, sr_n);

    RunKawasePass(ctx, ps_kawase_up_.Get(),
                  down_levels_[2].srv.Get(), down_levels_[2].w, down_levels_[2].h,
                  up_levels_[0].rtv.Get(), up_levels_[0].w, up_levels_[0].h, 1.25f * k_scale, false,
                  sr_n ? sr_u0 : nullptr, sr_n);

    if (use_roi) {
        ctx->RSSetState(rast_no_cull_.Get());
        blur_snapshot_full_viewport_ = false;
        covered_rect_count_ = roi_count;
        for (uint32_t i = 0u; i < roi_count; ++i) {
            covered_rects_[i] = valid_rects[i];
        }
    } else {
        blur_snapshot_full_viewport_ = true;
        covered_rect_count_ = 0u;
    }

    last_blurred_epoch_ = canvas_epoch;
    last_blur_k_scale_ = k_scale;
    blur_snapshot_valid_ = true;
    out_blur_ran = true;
}

} // namespace qv::rhi::detail
