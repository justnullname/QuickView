#include "viewer_color_bridge.h"
#include "bench_hooks.h"
#include "qv_codecs/color_math.h"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace qv::app {

namespace {

qv::codecs::DisplayColorProfile ToCodecDisplayProfile(const qv::pal::DisplayColorState& s) noexcept {
    qv::codecs::DisplayColorProfile p{};
    p.is_hdr_active = s.is_hdr_active;
    p.is_wcg_acm_active = s.is_wcg_acm_active;
    p.max_luminance_nits = s.max_luminance_nits;
    p.sdr_white_nits = s.sdr_white_nits;
    p.red_xy[0] = s.red_xy[0]; p.red_xy[1] = s.red_xy[1];
    p.green_xy[0] = s.green_xy[0]; p.green_xy[1] = s.green_xy[1];
    p.blue_xy[0] = s.blue_xy[0]; p.blue_xy[1] = s.blue_xy[1];
    p.white_xy[0] = s.white_xy[0]; p.white_xy[1] = s.white_xy[1];
    p.monitor_icc_hash64 = s.monitor_icc_hash64;
    p.monitor_icc_bytes = s.monitor_icc_bytes.empty() ? nullptr : s.monitor_icc_bytes.data();
    p.monitor_icc_size = static_cast<uint32_t>(s.monitor_icc_bytes.size());
    return p;
}

qv::codecs::HdrContentKind ClassifyHdrContent(const qv::core::ColorMeta& cm, bool has_gm) noexcept {
    if (has_gm) return qv::codecs::HdrContentKind::UltraHdrPending;
    if (cm.transfer == qv::core::TransferFn::PQ ||
        cm.transfer == qv::core::TransferFn::HLG) {
        return qv::codecs::HdrContentKind::AbsolutePhotometric;
    }
    if (cm.transfer == qv::core::TransferFn::Linear || cm.max_cll_nits > 203.0f) {
        return qv::codecs::HdrContentKind::RelativeSceneLinear;
    }
    return qv::codecs::HdrContentKind::RelativeSdr;
}

} // namespace

ViewerColorBridge::~ViewerColorBridge() = default;

void ViewerColorBridge::ReleaseGpuResources(qv::rhi::IRhiDevice* rhi) noexcept {
    if (lut3d_tex_ != qv::rhi::kInvalidTexture && rhi) {
        rhi->ReleaseTexture(lut3d_tex_);
    }
    lut3d_tex_ = qv::rhi::kInvalidTexture;
    has_uploaded_lut_ = false;
}

void ViewerColorBridge::EnsureInitialized() {
    if (!display_monitor_) {
        display_monitor_ = qv::pal::CreateWin32DisplayColorMonitor();
    }
    if (!color_pipeline_) {
        color_pipeline_ = qv::codecs::CreateLcmsColorPipeline();
    }
}

bool ViewerColorBridge::LoadEmbeddedIccResource(uint16_t rcdata_id, std::vector<uint8_t>& out_bytes) {
    out_bytes.clear();
    HMODULE mod = ::GetModuleHandleW(nullptr);
    HRSRC res = ::FindResourceW(mod, MAKEINTRESOURCEW(rcdata_id), RT_RCDATA);
    if (!res) return false;
    const DWORD sz = ::SizeofResource(mod, res);
    if (sz < 128u || sz > 16u * 1024u * 1024u) return false;
    HGLOBAL loaded = ::LoadResource(mod, res);
    if (!loaded) return false;
    const void* ptr = ::LockResource(loaded);
    if (!ptr) return false;
    out_bytes.resize(sz);
    std::memcpy(out_bytes.data(), ptr, sz);
    return true;
}

void ViewerColorBridge::RefreshDisplayState(void* native_hwnd, uint64_t now_ms,
                                            bool* out_headroom_changed) {
    if (out_headroom_changed) *out_headroom_changed = false;
    EnsureInitialized();
    if (!display_monitor_) return;

    qv::pal::DisplayColorState st{};
    const bool ok = native_hwnd ? display_monitor_->QueryForWindow(native_hwnd, st)
                                : display_monitor_->QueryForPrimaryMonitor(st);
    if (!ok) return;

    display_state_ = std::move(st);
    const float headroom = display_state_.HdrHeadroomStops();
    const bool changed = reload_debouncer_.ShouldTriggerReload(headroom, now_ms);
    if (out_headroom_changed) *out_headroom_changed = changed;
}

void ViewerColorBridge::BindFrameColor(const qv::core::PixelFrame& frame, bool has_gain_map) {
    const uint64_t t_scan0 = QueryQpcNow();
    frame_color_ = frame.color;
    frame_icc_copy_.clear();
    if (frame.color.icc_bytes && frame.color.icc_size > 0) {
        frame_icc_copy_.assign(frame.color.icc_bytes, frame.color.icc_bytes + frame.color.icc_size);
        frame_color_.icc_bytes = frame_icc_copy_.data();
        frame_color_.icc_size = static_cast<uint32_t>(frame_icc_copy_.size());
    } else {
        frame_color_.icc_bytes = nullptr;
        frame_color_.icc_size = 0;
    }
    frame_has_gain_map_ = has_gain_map || (frame.gain_map != nullptr);
    frame_gain_map_meta_ = {};
    if (frame.gain_map) {
        frame_gain_map_meta_ = *frame.gain_map;
        frame_gain_map_meta_.pixels = nullptr;
        frame_gain_map_meta_.byte_size = 0;
    }
    if (frame.color.scanned_peak_scrgb > 0.0f) {
        frame_peak_scrgb_ = frame.color.scanned_peak_scrgb;
    } else if (frame.color.transfer == qv::core::TransferFn::PQ ||
               frame.color.transfer == qv::core::TransferFn::HLG ||
               frame.color.transfer == qv::core::TransferFn::Linear ||
               frame.format == qv::core::PixelFormat::RGBA16F ||
               frame.format == qv::core::PixelFormat::RGBA32F) {
        frame_peak_scrgb_ = qv::codecs::EstimateFramePeakScRgb(frame, frame.color.transfer, 99.9f);
    } else {
        frame_peak_scrgb_ = 1.0f;
    }
    has_frame_color_ = true;
    last_color_scan_ms_ = QpcDeltaToMs(t_scan0, QueryQpcNow(), QueryQpcFrequency());
}

float ViewerColorBridge::DisplayHeadroomStops() const noexcept {
    return display_state_.is_valid ? display_state_.HdrHeadroomStops() : 0.0f;
}

qv::rhi::RhiTextureHandle ViewerColorBridge::PrepareCanvasColor(
    void* native_hwnd,
    uint32_t client_w,
    uint32_t client_h,
    const qv::core::AppConfig& cfg,
    qv::rhi::IRhiDevice& rhi,
    qv::rhi::UberCanvasUniforms& u) {
    // Honor zoom_mode_in / zoom_mode_out strictly away from 100% zoom so MTF sharpness stays exact.
    if (std::fabs(u.zoom_scale - 1.0f) > 0.001f) {
        if (u.zoom_scale > 1.001f && cfg.zoom_mode_in != 0) {
            switch (cfg.zoom_mode_in) {
                case 1: u.filter_mode = static_cast<uint32_t>(qv::rhi::SampleFilterMode::Bilinear); break;
                case 2: u.filter_mode = static_cast<uint32_t>(qv::rhi::SampleFilterMode::Point); break;
                case 3: u.filter_mode = static_cast<uint32_t>(qv::rhi::SampleFilterMode::Bicubic); break;
                case 4: u.filter_mode = static_cast<uint32_t>(qv::rhi::SampleFilterMode::Fsr1Easu); break;
                default: break;
            }
        } else if (u.zoom_scale < 0.999f && cfg.zoom_mode_out != 0) {
            switch (cfg.zoom_mode_out) {
                case 1: u.filter_mode = static_cast<uint32_t>(qv::rhi::SampleFilterMode::Bilinear); break;
                case 2: u.filter_mode = static_cast<uint32_t>(qv::rhi::SampleFilterMode::Point); break;
                case 3: u.filter_mode = static_cast<uint32_t>(qv::rhi::SampleFilterMode::Bicubic); break;
                default: break;
            }
        }
    }

    if (!has_frame_color_) return qv::rhi::kInvalidTexture;
    EnsureInitialized();
    if (!display_state_.is_valid && display_monitor_) {
        (void)display_monitor_->QueryForWindow(native_hwnd, display_state_);
    }

    qv::codecs::DisplayColorProfile disp = ToCodecDisplayProfile(display_state_);
    if (!cfg.hdr_enabled || cfg.advanced_color_mode == 0) {
        disp.is_hdr_active = false;
    }

    qv::codecs::ColorTransformConfig ccfg{};
    ccfg.cms_enabled = cfg.cms_enabled;
    ccfg.intent = (cfg.cms_rendering_intent == 0)
                      ? qv::codecs::RenderingIntent::Perceptual
                      : qv::codecs::RenderingIntent::RelativeColorimetric;
    const bool unmanaged_fallback = (cfg.cms_default_fallback == 3);
    switch (cfg.cms_default_fallback) {
        case 1: ccfg.fallback_space = qv::codecs::FallbackColorSpace::DisplayP3; break;
        case 2: ccfg.fallback_space = qv::codecs::FallbackColorSpace::AdobeRGB; break;
        default: ccfg.fallback_space = qv::codecs::FallbackColorSpace::SRGB; break;
    }
    switch (cfg.hdr_tone_mapping_mode) {
        case 1: ccfg.tone_map_algo = qv::codecs::ToneMapAlgo::Colorimetric; break;
        case 2: ccfg.tone_map_algo = qv::codecs::ToneMapAlgo::Bt2390; break;
        default: ccfg.tone_map_algo = qv::codecs::ToneMapAlgo::Spline; break;
    }
    ccfg.exposure = cfg.exposure;
    ccfg.spline_knee = cfg.hdr_spline_knee;
    ccfg.peak_nits_override = cfg.hdr_peak_nits_override;
    ccfg.desat_threshold = cfg.hdr_desat_threshold;
    ccfg.desat_strength = cfg.hdr_max_desat;
    ccfg.gamut_warning_enabled = (cfg.gamut_warning_mode == 2) ||
                                 (cfg.gamut_warning_mode == 1 && ccfg.soft_proof_enabled);
    if (!cfg.hdr_enabled || cfg.advanced_color_mode == 0) {
        ccfg.hdr_simulation = false;
    }

    const auto hdr_kind = ClassifyHdrContent(frame_color_, frame_has_gain_map_);
    const float peak_hint = (frame_color_.max_cll_nits > 0.0f)
                                ? frame_color_.max_cll_nits
                                : std::max(frame_peak_scrgb_ * 80.0f, 1000.0f);
    const qv::core::GainMapData* gm_meta = frame_has_gain_map_ ? &frame_gain_map_meta_ : nullptr;
    const auto routing = qv::codecs::ComputeHdrRouting(
        hdr_kind, frame_peak_scrgb_, peak_hint, gm_meta, disp, ccfg);

    // Dynamically switch SwapChain between 8-bit SDR and FP16 scRGB when HDR routing changes.
    const bool want_hdr = routing.hdr_output_active;
    if (native_hwnd && client_w > 0 && client_h > 0 &&
        rhi.IsTakeoverCommitted(native_hwnd) &&
        rhi.IsSwapChainHdrScRgb(native_hwnd) != want_hdr) {
        rhi.ResizeWindow(native_hwnd, client_w, client_h, want_hdr);
    }
    last_hdr_active_ = want_hdr;
    // Never emit linear scRGB into an 8-bit UNORM SwapChain (e.g., pre-takeover frame 0).
    const bool actual_hdr_out = want_hdr && (!native_hwnd || rhi.IsSwapChainHdrScRgb(native_hwnd));

    u.transfer_fn = static_cast<uint32_t>(frame_color_.transfer);
    u.exposure_gain = routing.exposure_gain;
    u.paper_white_scrgb = routing.paper_white_scrgb;
    u.display_peak_scrgb = routing.display_peak_scrgb;
    u.gain_map_weight = routing.gain_map_weight;

    // Populate linear source-primaries -> Rec.709/scRGB 3x3 matrix for HDR/linear content.
    if (hdr_kind != qv::codecs::HdrContentKind::RelativeSdr &&
        frame_color_.primaries != qv::core::ColorPrimaries::Unknown &&
        frame_color_.primaries != qv::core::ColorPrimaries::SRGB) {
        const auto m = qv::codecs::MultiplyColorMatrices(
            qv::codecs::GetXyzToRgbMatrix(qv::core::ColorPrimaries::SRGB),
            qv::codecs::GetRgbToXyzMatrix(frame_color_.primaries));
        u.color_matrix[0] = m.m[0][0]; u.color_matrix[1] = m.m[0][1]; u.color_matrix[2] = m.m[0][2]; u.color_matrix[3] = 0.0f;
        u.color_matrix[4] = m.m[1][0]; u.color_matrix[5] = m.m[1][1]; u.color_matrix[6] = m.m[1][2]; u.color_matrix[7] = 0.0f;
        u.color_matrix[8] = m.m[2][0]; u.color_matrix[9] = m.m[2][1]; u.color_matrix[10] = m.m[2][2]; u.color_matrix[11] = 0.0f;
    }

    if (actual_hdr_out) u.flags |= qv::rhi::UBER_FLAG_HDR_OUTPUT;
    if (hdr_kind != qv::codecs::HdrContentKind::RelativeSdr) u.flags |= qv::rhi::UBER_FLAG_HDR_CONTENT;
    if (frame_has_gain_map_ && routing.gain_map_weight > 0.001f) u.flags |= qv::rhi::UBER_FLAG_HAS_GAIN_MAP;
    if (routing.apply_tonemap) {
        u.flags |= qv::rhi::UBER_FLAG_APPLY_TONEMAP;
        // Align Spline target display peak strictly with routing.display_peak_scrgb * 80 nits
        // (e.g., 203 nits BT.2408 on SDR displays; hardware peak on HDR displays) to prevent highlight blow-out!
        const float target_disp_nits = std::max(1.0f, routing.display_peak_scrgb * 80.0f);
        const float cont_peak_nits = std::max(target_disp_nits, routing.content_peak_scrgb * 80.0f);
        qv::codecs::SolveToneMapSpline(
            cont_peak_nits, target_disp_nits, disp.EffectiveSdrWhiteNits(),
            routing.exposure_clamped, ccfg.spline_knee,
            ccfg.desat_threshold, ccfg.desat_strength,
            static_cast<uint32_t>(routing.effective_algo), u.tone_map_params);
    }

    if (!color_pipeline_ || !ccfg.cms_enabled) {
        return qv::rhi::kInvalidTexture;
    }

    // For HDR content already decoded via EOTF -> ToneMap -> ColorMatrix -> LinearToSrgb,
    // bypass the source PQ/HLG ICC (prevents double-EOTF!) and only apply monitor ICC / soft-proof.
    qv::core::ColorMeta effective_meta = frame_color_;
    if (hdr_kind != qv::codecs::HdrContentKind::RelativeSdr) {
        effective_meta.icc_bytes = nullptr;
        effective_meta.icc_size = 0;
        effective_meta.icc_hash64 = 0;
        effective_meta.primaries = qv::core::ColorPrimaries::SRGB;
        effective_meta.transfer = qv::core::TransferFn::SRGB;
    }
    std::vector<uint8_t> fallback_icc;
    if (effective_meta.icc_size == 0) {
        if (unmanaged_fallback) {
            return qv::rhi::kInvalidTexture;
        }
        if (ccfg.fallback_space != qv::codecs::FallbackColorSpace::SRGB) {
            const uint16_t res_id = static_cast<uint16_t>(100u + static_cast<uint8_t>(ccfg.fallback_space));
            if (LoadEmbeddedIccResource(res_id, fallback_icc)) {
                effective_meta.icc_bytes = fallback_icc.data();
                effective_meta.icc_size = static_cast<uint32_t>(fallback_icc.size());
                effective_meta.icc_hash64 = qv::codecs::HashIccBytes64(
                    fallback_icc.data(), fallback_icc.size());
            }
        }
    }

    const uint64_t t_lut0 = QueryQpcNow();
    const auto& baked = color_pipeline_->AcquireLut3D(effective_meta, disp, ccfg);
    if (baked.is_identity || baked.rgba16f_data.empty()) {
        last_lut_bake_ms_ = QpcDeltaToMs(t_lut0, QueryQpcNow(), QueryQpcFrequency());
        return qv::rhi::kInvalidTexture;
    }

    if (!has_uploaded_lut_ || !(uploaded_lut_key_ == baked.key) ||
        lut3d_tex_ == qv::rhi::kInvalidTexture) {
        if (lut3d_tex_ != qv::rhi::kInvalidTexture) {
            rhi.ReleaseTexture(lut3d_tex_);
        }
        lut3d_tex_ = rhi.CreateOrUpdateLut3D(baked.dim, baked.rgba16f_data.data());
        uploaded_lut_key_ = baked.key;
        has_uploaded_lut_ = (lut3d_tex_ != qv::rhi::kInvalidTexture);
    }
    last_lut_bake_ms_ = QpcDeltaToMs(t_lut0, QueryQpcNow(), QueryQpcFrequency());

    if (lut3d_tex_ != qv::rhi::kInvalidTexture) {
        u.flags |= qv::rhi::UBER_FLAG_USE_LUT3D;
        if (baked.has_gamut_mask && ccfg.gamut_warning_enabled) {
            u.flags |= qv::rhi::UBER_FLAG_ENABLE_GAMUT_WARNING;
        }
        if (ccfg.soft_proof_enabled && !baked.proof_rejected) {
            u.flags |= qv::rhi::UBER_FLAG_SOFT_PROOF;
        }
    }
    return lut3d_tex_;
}

} // namespace qv::app
