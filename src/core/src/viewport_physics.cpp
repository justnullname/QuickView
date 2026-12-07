#include "qv_core/view_state.h"
#include <algorithm>
#include <cmath>

namespace qv::core {

namespace {

struct Mat2 {
    int8_t m00, m01;
    int8_t m10, m11;
};

constexpr Mat2 Mul(Mat2 a, Mat2 b) noexcept {
    return Mat2{
        static_cast<int8_t>(a.m00 * b.m00 + a.m01 * b.m10),
        static_cast<int8_t>(a.m00 * b.m01 + a.m01 * b.m11),
        static_cast<int8_t>(a.m10 * b.m00 + a.m11 * b.m10),
        static_cast<int8_t>(a.m10 * b.m01 + a.m11 * b.m11),
    };
}

constexpr Mat2 ExifToMat2(uint8_t orientation) noexcept {
    // Screen coords: +X right, +Y down. Clockwise 90 deg maps (x, y) -> (-y, x).
    switch (orientation) {
        case 2: return Mat2{-1, 0, 0, 1};   // Flip H
        case 3: return Mat2{-1, 0, 0, -1};  // Rot 180
        case 4: return Mat2{1, 0, 0, -1};   // Flip V
        case 5: return Mat2{0, 1, 1, 0};    // Transpose (Rot 90 CW + Flip H)
        case 6: return Mat2{0, -1, 1, 0};   // Rot 90 CW
        case 7: return Mat2{0, -1, -1, 0};  // Transverse (Rot 270 CW + Flip H)
        case 8: return Mat2{0, 1, -1, 0};   // Rot 270 CW
        case 1:
        default: return Mat2{1, 0, 0, 1};
    }
}

constexpr Mat2 RotCWToMat2(uint8_t steps) noexcept {
    switch (steps & 3u) {
        case 1: return Mat2{0, -1, 1, 0};
        case 2: return Mat2{-1, 0, 0, -1};
        case 3: return Mat2{0, 1, -1, 0};
        case 0:
        default: return Mat2{1, 0, 0, 1};
    }
}

constexpr float kSnap100Tolerance = 0.001f;  // +/- 0.1%
constexpr float kMagneticBand = 0.025f;      // +/- 2.5%
constexpr float kPanZeroEpsilon = 0.5f;
constexpr float kSmoothConvergeEps = 0.0003f;
constexpr float kRtsDeadzoneDip = 12.0f;
constexpr float kRtsCoeff = 0.055f;
constexpr float kRtsExponent = 2.1f;
constexpr float kRtsMaxSpeedDipPerSec = 12000.0f;
constexpr float kRtsMaxDtSec = 0.1f;

float ClampF(float v, float lo, float hi) noexcept {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

} // namespace

VisualTransform ComputeVisualTransform(const TransformState& st) noexcept {
    const uint8_t exif = st.auto_rotate ? st.exif_orientation : 1u;
    Mat2 m = ExifToMat2(exif);

    // Apply user rotation clockwise in visual screen space.
    m = Mul(RotCWToMat2(st.user_rot_steps), m);

    // Apply user flips in screen space.
    if (st.user_flip_h) {
        m = Mul(Mat2{-1, 0, 0, 1}, m);
    }
    if (st.user_flip_v) {
        m = Mul(Mat2{1, 0, 0, -1}, m);
    }

    VisualTransform out{};
    out.m00 = m.m00;
    out.m01 = m.m01;
    out.m10 = m.m10;
    out.m11 = m.m11;
    out.swaps_axes = (m.m00 == 0 && m.m11 == 0);

    // Decompose into canonical rotation + physical flip for convenience.
    const int det = m.m00 * m.m11 - m.m01 * m.m10;
    if (det > 0) {
        // Pure rotation
        if (m.m00 == 1 && m.m11 == 1) out.total_rot_steps = 0;
        else if (m.m01 == -1 && m.m10 == 1) out.total_rot_steps = 1;
        else if (m.m00 == -1 && m.m11 == -1) out.total_rot_steps = 2;
        else out.total_rot_steps = 3;
    } else {
        // Reflection: decompose as Rot * PhysFlipH
        out.phys_flip_h = true;
        const Mat2 r = Mul(m, Mat2{-1, 0, 0, 1});
        if (r.m00 == 1 && r.m11 == 1) out.total_rot_steps = 0;
        else if (r.m01 == -1 && r.m10 == 1) out.total_rot_steps = 1;
        else if (r.m00 == -1 && r.m11 == -1) out.total_rot_steps = 2;
        else out.total_rot_steps = 3;
    }
    return out;
}

SizeU ComputeVisualDimensions(uint32_t raw_w, uint32_t raw_h, const TransformState& st) noexcept {
    const VisualTransform vt = ComputeVisualTransform(st);
    return vt.swaps_axes ? SizeU{raw_h, raw_w} : SizeU{raw_w, raw_h};
}

void ApplyVisualFlipH(TransformState& st) noexcept {
    // Visual horizontal flip toggles user_flip_h directly because user_flip_h is applied
    // in post-rotation screen space (equivalent to swapping physical flip axes at 90/270 deg).
    st.user_flip_h = !st.user_flip_h;
}

void ApplyVisualFlipV(TransformState& st) noexcept {
    st.user_flip_v = !st.user_flip_v;
}

void ApplyVisualRotateCW(TransformState& st, int32_t delta_steps) noexcept {
    // Rotate existing screen-space flips through the new rotation so subsequent visual flips stay consistent:
    // Rot(d) * Flip_screen == Flip_screen' * Rot(d).
    const int32_t norm = ((delta_steps % 4) + 4) % 4;
    if (norm == 0) return;

    // If flipping was active before rotating by 90 or 270, rotating the screen flips swaps H/V.
    if ((norm & 1) != 0) {
        const bool old_h = st.user_flip_h;
        const bool old_v = st.user_flip_v;
        // Rotating by +90 CW maps screen-H-flip to screen-V-flip and vice versa, with 180-deg parity:
        // R90 * Fh = Fv * R90? Check: (0,-1;1,0)*(-1,0;0,1) = (0,-1;-1,0). (1,0;0,-1)*(0,-1;1,0) = (0,-1;-1,0). Yes!
        // R90 * Fv = Fh * R90? Check: (0,-1;1,0)*(1,0;0,-1) = (0,1;1,0). (-1,0;0,1)*(0,-1;1,0) = (0,1;1,0). Yes!
        st.user_flip_h = old_v;
        st.user_flip_v = old_h;
    }
    st.user_rot_steps = static_cast<uint8_t>((st.user_rot_steps + static_cast<uint32_t>(norm)) & 3u);
}

bool IsTransformIdentity(const TransformState& st) noexcept {
    const VisualTransform vt = ComputeVisualTransform(st);
    return vt.m00 == 1 && vt.m01 == 0 && vt.m10 == 0 && vt.m11 == 1;
}

float ComputeFitScale(float img_w, float img_h, float vp_w, float vp_h) noexcept {
    if (img_w <= 0.0f || img_h <= 0.0f || vp_w <= 0.0f || vp_h <= 0.0f) {
        return 1.0f;
    }
    return std::min(vp_w / img_w, vp_h / img_h);
}

float ComputeFillScale(float img_w, float img_h, float vp_w, float vp_h) noexcept {
    if (img_w <= 0.0f || img_h <= 0.0f || vp_w <= 0.0f || vp_h <= 0.0f) {
        return 1.0f;
    }
    return std::max(vp_w / img_w, vp_h / img_h);
}

void ComputeZoomLimits(float fit_scale, const ViewportConstraints& c,
                       float& out_min_scale, float& out_max_scale) noexcept {
    const float safe_fit = (fit_scale > 1e-6f) ? fit_scale : 1.0f;
    out_min_scale = 0.1f * safe_fit;
    if (c.is_complex_vector) {
        out_max_scale = 100000.0f * safe_fit;
    } else if (c.is_vector && c.max_vector_surface_edge > 0.0f) {
        const float max_dim = std::max(c.viewport_w, c.viewport_h);
        const float budget_cap = (max_dim > 1.0f) ? (c.max_vector_surface_edge / max_dim * safe_fit) : 50.0f;
        out_max_scale = std::max(std::min(std::max(50.0f * safe_fit, 50.0f), std::max(budget_cap, 4.0f)), out_min_scale);
    } else {
        out_max_scale = std::max(50.0f * safe_fit, 50.0f);
    }
}

float ComputeFixedViewportScale(float img_w, float img_h,
                                FixedViewportScaleMode mode,
                                float last_valid_scale,
                                const ViewportConstraints& c) noexcept {
    if (img_w <= 0.0f || img_h <= 0.0f || c.viewport_w <= 0.0f || c.viewport_h <= 0.0f) {
        return 1.0f;
    }
    const float fit = ComputeFitScale(img_w, img_h, c.viewport_w, c.viewport_h);
    switch (mode) {
        case FixedViewportScaleMode::Fit:
            return fit;
        case FixedViewportScaleMode::Fill:
            return ComputeFillScale(img_w, img_h, c.viewport_w, c.viewport_h);
        case FixedViewportScaleMode::Actual100:
            return 1.0f;
        case FixedViewportScaleMode::KeepScale:
            if (last_valid_scale > 0.0f) {
                return ClampF(last_valid_scale, 0.05f, 50.0f);
            }
            return std::min(1.0f, fit);
        case FixedViewportScaleMode::Auto:
        default:
            // Auto: keep 100% if image fits inside viewport (prevents upscaling small icons; audit #9).
            return std::min(1.0f, fit);
    }
}

WindowAdaptResult ComputeAdaptedWindowRect(float img_w, float img_h,
                                           const RectF& current_window_rect,
                                           const ViewportConstraints& c) noexcept {
    WindowAdaptResult res{};
    res.window_rect = current_window_rect;

    if (img_w <= 0.0f || img_h <= 0.0f) {
        return res;
    }

    // Audit #10: <= 16x16 non-vector placeholder must never trigger adaptive window resizing.
    if (!c.is_vector && img_w <= 16.0f && img_h <= 16.0f) {
        res.should_resize = false;
        res.scale = 1.0f;
        return res;
    }

    if (c.window_locked) {
        res.should_resize = false;
        res.scale = std::min(1.0f, ComputeFitScale(img_w, img_h, current_window_rect.width, current_window_rect.height));
        return res;
    }

    const float ratio = ClampF(c.max_screen_ratio, 0.25f, 1.0f);
    const float max_w = std::max(c.min_window_w, c.work_area.width * ratio);
    const float max_h = std::max(c.min_window_h, c.work_area.height * ratio);
    const float min_w = std::max(c.min_window_w, 4.0f * 38.0f * std::max(c.ui_scale, 0.5f));
    const float min_h = std::max(c.min_window_h, 120.0f * std::max(c.ui_scale, 0.5f));

    // Scale image down to fit within [max_w, max_h], never upscale non-vector small icons above 1.0x.
    float target_scale = 1.0f;
    if (img_w > max_w || img_h > max_h) {
        target_scale = std::min(max_w / img_w, max_h / img_h);
    }

    // Audit #9: clamp width and height INDEPENDENTLY to [min_w, max_w] / [min_h, max_h]
    // so extreme tall/wide strips do not blow up the other axis.
    const float win_w = ClampF(std::round(img_w * target_scale), min_w, max_w);
    const float win_h = ClampF(std::round(img_h * target_scale), min_h, max_h);

    // Keep centered around previous window center, clamped inside work_area.
    const float cx = current_window_rect.x + current_window_rect.width * 0.5f;
    const float cy = current_window_rect.y + current_window_rect.height * 0.5f;
    float new_x = std::round(cx - win_w * 0.5f);
    float new_y = std::round(cy - win_h * 0.5f);

    new_x = ClampF(new_x, c.work_area.x, c.work_area.x + std::max(0.0f, c.work_area.width - win_w));
    new_y = ClampF(new_y, c.work_area.y, c.work_area.y + std::max(0.0f, c.work_area.height - win_h));

    res.should_resize = true;
    res.window_rect = RectF{new_x, new_y, win_w, win_h};
    res.scale = std::min(1.0f, ComputeFitScale(img_w, img_h, win_w, win_h));
    res.pan_x = 0.0f;
    res.pan_y = 0.0f;
    return res;
}

PointF ClampPan(float img_w, float img_h, float scale,
                float vp_w, float vp_h, float pan_x, float pan_y,
                bool is_compare_mode) noexcept {
    if (is_compare_mode) {
        return PointF{pan_x, pan_y};
    }
    const float overflow_x = (img_w * scale - vp_w) * 0.5f;
    const float overflow_y = (img_h * scale - vp_h) * 0.5f;
    const float clamped_x = (overflow_x <= kPanZeroEpsilon) ? 0.0f : ClampF(pan_x, -overflow_x, overflow_x);
    const float clamped_y = (overflow_y <= kPanZeroEpsilon) ? 0.0f : ClampF(pan_y, -overflow_y, overflow_y);
    return PointF{clamped_x, clamped_y};
}

bool CanPan(float img_w, float img_h, float scale,
            float vp_w, float vp_h, bool is_compare_mode) noexcept {
    if (is_compare_mode) return true;
    return (img_w * scale > vp_w + 1.0f) || (img_h * scale > vp_h + 1.0f) || (scale > 1.01f);
}

PointF ComputeSnappedRenderOrigin(float img_w, float img_h, float scale,
                                  float vp_w, float vp_h, float pan_x, float pan_y,
                                  bool is_orthogonal) noexcept {
    const float origin_x = (vp_w - img_w * scale) * 0.5f + pan_x;
    const float origin_y = (vp_h - img_h * scale) * 0.5f + pan_y;
    if (is_orthogonal && std::fabs(scale - 1.0f) <= kSnap100Tolerance) {
        return PointF{std::round(origin_x), std::round(origin_y)};
    }
    return PointF{origin_x, origin_y};
}

float ComputeNextZoomScale(float current_scale, float factor,
                           float min_scale, float max_scale,
                           bool allow_100_snap, bool* out_snapped_100) noexcept {
    if (out_snapped_100) *out_snapped_100 = false;
    const float raw_next = ClampF(current_scale * factor, min_scale, max_scale);
    if (!allow_100_snap) {
        return raw_next;
    }

    // Audit #12 anti-deadlock: if already inside +/- 0.1% of 100%, allow stepping away freely.
    const bool already_at_100 = std::fabs(current_scale - 1.0f) <= kSnap100Tolerance;
    if (already_at_100) {
        return raw_next;
    }

    const bool crossed_100 = (current_scale < 1.0f && raw_next >= 1.0f) ||
                             (current_scale > 1.0f && raw_next <= 1.0f);
    const bool approaching_100 =
        (std::fabs(raw_next - 1.0f) < std::fabs(current_scale - 1.0f)) &&
        (std::fabs(raw_next - 1.0f) <= kMagneticBand);

    if ((crossed_100 || approaching_100) && 1.0f >= min_scale && 1.0f <= max_scale) {
        if (out_snapped_100) *out_snapped_100 = true;
        return 1.0f;
    }
    return raw_next;
}

AnchorZoomResult ApplyViewportAnchorZoom(float img_w, float img_h,
                                         float vp_w, float vp_h,
                                         float current_scale, float current_pan_x, float current_pan_y,
                                         float target_scale, PointF anchor_in_vp,
                                         bool is_compare_mode) noexcept {
    AnchorZoomResult res{};
    res.window_rect = RectF{0.0f, 0.0f, vp_w, vp_h};
    res.scale = target_scale;
    if (current_scale <= 1e-6f) {
        res.pan_x = current_pan_x;
        res.pan_y = current_pan_y;
        return res;
    }

    const float cx = vp_w * 0.5f;
    const float cy = vp_h * 0.5f;
    const float img_u = (anchor_in_vp.x - (cx + current_pan_x)) / current_scale;
    const float img_v = (anchor_in_vp.y - (cy + current_pan_y)) / current_scale;

    const float raw_pan_x = anchor_in_vp.x - cx - img_u * target_scale;
    const float raw_pan_y = anchor_in_vp.y - cy - img_v * target_scale;
    const PointF clamped = ClampPan(img_w, img_h, target_scale, vp_w, vp_h, raw_pan_x, raw_pan_y, is_compare_mode);
    res.pan_x = clamped.x;
    res.pan_y = clamped.y;
    return res;
}

AnchorZoomResult ApplyWindowAnchorZoom(float img_w, float img_h,
                                       const RectF& current_window_rect,
                                       float current_scale, float current_pan_x, float current_pan_y,
                                       float target_scale, PointF cursor_in_screen,
                                       const ViewportConstraints& c) noexcept {
    AnchorZoomResult res{};
    res.scale = target_scale;
    if (current_scale <= 1e-6f) {
        res.window_rect = current_window_rect;
        res.pan_x = current_pan_x;
        res.pan_y = current_pan_y;
        return res;
    }

    // Compute image coordinate under cursor in screen space before resize.
    const float old_cx = current_window_rect.x + current_window_rect.width * 0.5f;
    const float old_cy = current_window_rect.y + current_window_rect.height * 0.5f;
    const float img_u = (cursor_in_screen.x - (old_cx + current_pan_x)) / current_scale;
    const float img_v = (cursor_in_screen.y - (old_cy + current_pan_y)) / current_scale;

    // Desired window size tightly wraps scaled image, clamped to [min, work_area].
    const float min_w = std::max(c.min_window_w, 120.0f);
    const float min_h = std::max(c.min_window_h, 90.0f);
    const float ideal_w = std::round(img_w * target_scale);
    const float ideal_h = std::round(img_h * target_scale);
    const float new_w = ClampF(ideal_w, min_w, c.work_area.width);
    const float new_h = ClampF(ideal_h, min_h, c.work_area.height);

    // Desired window position so image center aligns with anchor (pan=0 ideal).
    const float desired_cx = cursor_in_screen.x - img_u * target_scale;
    const float desired_cy = cursor_in_screen.y - img_v * target_scale;
    const float desired_x = std::round(desired_cx - new_w * 0.5f);
    const float desired_y = std::round(desired_cy - new_h * 0.5f);

    const float max_x = c.work_area.x + std::max(0.0f, c.work_area.width - new_w);
    const float max_y = c.work_area.y + std::max(0.0f, c.work_area.height - new_h);
    const float clamped_x = ClampF(desired_x, c.work_area.x, max_x);
    const float clamped_y = ClampF(desired_y, c.work_area.y, max_y);

    res.hit_work_area_edge =
        (std::fabs(clamped_x - desired_x) > 0.5f) ||
        (std::fabs(clamped_y - desired_y) > 0.5f) ||
        (ideal_w > c.work_area.width + 0.5f) ||
        (ideal_h > c.work_area.height + 0.5f);

    res.window_rect = RectF{clamped_x, clamped_y, new_w, new_h};

    // Audit #13: after final clamped window rect is fixed, convert residual anchor offset
    // into internal viewport pan so the pixel under cursor never drifts.
    const float new_cx = clamped_x + new_w * 0.5f;
    const float new_cy = clamped_y + new_h * 0.5f;
    const float residual_pan_x = cursor_in_screen.x - new_cx - img_u * target_scale;
    const float residual_pan_y = cursor_in_screen.y - new_cy - img_v * target_scale;
    const PointF final_pan = ClampPan(img_w, img_h, target_scale, new_w, new_h,
                                      residual_pan_x, residual_pan_y, c.is_compare_mode);
    res.pan_x = final_pan.x;
    res.pan_y = final_pan.y;
    return res;
}

void BeginSmoothZoom(ViewState& state, float target_scale, float target_pan_x, float target_pan_y,
                     float vp_w, float vp_h) noexcept {
    state.smooth.active = true;
    state.smooth.target_scale = target_scale;
    state.smooth.target_pan_x = target_pan_x;
    state.smooth.target_pan_y = target_pan_y;
    state.smooth.last_viewport_w = vp_w;
    state.smooth.last_viewport_h = vp_h;
}

void CancelSmoothZoom(ViewState& state) noexcept {
    state.smooth.active = false;
}

bool StepSmoothZoom(ViewState& state, float dt_sec, float vp_w, float vp_h,
                    float half_life_sec) noexcept {
    if (!state.smooth.active) return false;

    // Audit #14: abort immediately on external viewport jump > 0.5px or transient <= 16px.
    if (vp_w <= 16.0f || vp_h <= 16.0f ||
        std::fabs(vp_w - state.smooth.last_viewport_w) > 0.5f ||
        std::fabs(vp_h - state.smooth.last_viewport_h) > 0.5f) {
        state.smooth.active = false;
        return false;
    }

    const float dt = ClampF(dt_sec, 0.0f, 0.1f);
    const float hl = std::max(half_life_sec, 0.005f);
    const float alpha = 1.0f - std::pow(0.5f, dt / hl);

    state.scale += (state.smooth.target_scale - state.scale) * alpha;
    state.pan_x += (state.smooth.target_pan_x - state.pan_x) * alpha;
    state.pan_y += (state.smooth.target_pan_y - state.pan_y) * alpha;

    const float rel_scale_err = std::fabs(state.smooth.target_scale - state.scale) /
                                std::max(state.smooth.target_scale, 1e-4f);
    const float pan_err = std::max(std::fabs(state.smooth.target_pan_x - state.pan_x),
                                   std::fabs(state.smooth.target_pan_y - state.pan_y));
    if (rel_scale_err < kSmoothConvergeEps && pan_err < 0.1f) {
        state.scale = state.smooth.target_scale;
        state.pan_x = state.smooth.target_pan_x;
        state.pan_y = state.smooth.target_pan_y;
        state.smooth.active = false;
        return false;
    }
    return true;
}

PointF ComputeRtsPanVelocity(PointF anchor_dip, PointF cursor_dip) noexcept {
    auto axis_vel = [](float delta) noexcept -> float {
        const float abs_d = std::fabs(delta);
        if (abs_d <= kRtsDeadzoneDip) return 0.0f;
        const float eff = abs_d - kRtsDeadzoneDip;
        const float speed = std::min(kRtsCoeff * std::pow(eff, kRtsExponent), kRtsMaxSpeedDipPerSec);
        return (delta >= 0.0f) ? speed : -speed;
    };
    return PointF{axis_vel(cursor_dip.x - anchor_dip.x), axis_vel(cursor_dip.y - anchor_dip.y)};
}

PointF StepRtsAutoPan(ViewState& state, float img_w, float img_h,
                      float vp_w, float vp_h, float dt_sec,
                      bool is_compare_mode) noexcept {
    if (!state.rts.active) return PointF{state.pan_x, state.pan_y};
    const float dt = ClampF(dt_sec, 0.0f, kRtsMaxDtSec);
    const PointF vel = ComputeRtsPanVelocity(state.rts.anchor_dip, state.rts.cursor_dip);
    // Moving cursor right pans the viewport right (image shifts left -> negative pan_x).
    const PointF clamped = ClampPan(img_w, img_h, state.scale, vp_w, vp_h,
                                    state.pan_x - vel.x * dt, state.pan_y - vel.y * dt,
                                    is_compare_mode);
    state.pan_x = clamped.x;
    state.pan_y = clamped.y;
    return clamped;
}

} // namespace qv::core
