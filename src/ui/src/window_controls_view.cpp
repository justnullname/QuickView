#include "qv_ui/window_controls_view.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cmath>

namespace qv::ui {

namespace {
float SafeScale(float dpi_scale) noexcept { return (dpi_scale > 0.25f) ? dpi_scale : 1.0f; }
} // namespace

Rect WindowControlsView::ComputeCapsuleRect(float vp_w_px, float dpi_scale) noexcept {
    const float s = SafeScale(dpi_scale);
    const float w = DpToPx(kCapsuleWidthDp, s), h = DpToPx(kCapsuleHeightDp, s), m = DpToPx(kEdgeMarginDp, s);
    return Rect{std::floor(vp_w_px - m - w + 0.5f), std::floor(m + 0.5f), w, h};
}

Rect WindowControlsView::ComputeButtonRect(WindowControlButton btn, float vp_w_px, float dpi_scale) noexcept {
    const int idx = static_cast<int>(btn) - 1;
    if (idx < 0 || idx > 3) return Rect{};
    const float s = SafeScale(dpi_scale);
    const Rect cap = ComputeCapsuleRect(vp_w_px, s);
    const float pad = DpToPx(kCapsulePadDp, s), bsz = DpToPx(kBtnSizeDp, s);
    return Rect{cap.x + pad + static_cast<float>(idx) * bsz, cap.y + pad, bsz, bsz};
}

Rect WindowControlsView::ComputeHotzoneRect(float vp_w_px, float dpi_scale) noexcept {
    const float s = SafeScale(dpi_scale);
    const float hw = DpToPx(kHotzoneWidthDp, s), hh = DpToPx(kHotzoneHeightDp, s);
    return Rect{vp_w_px - hw, 0.0f, hw, hh};
}

void WindowControlsView::SetAutoHide(bool auto_hide) noexcept {
    if (auto_hide_ == auto_hide) return;
    auto_hide_ = auto_hide;
    if (!auto_hide_) { opacity_ = 1.0f; leave_ms_ = 0u; animating_ = false; return; }
    if (!pointer_in_hotzone_ && hovered_btn_ == WindowControlButton::None && pressed_btn_ == WindowControlButton::None) {
        opacity_ = 0.0f; leave_ms_ = 0u; animating_ = false;
    }
}

void WindowControlsView::ForceShowNow() noexcept { opacity_ = 1.0f; leave_ms_ = 0u; animating_ = false; }

void WindowControlsView::ForceHide() noexcept {
    opacity_ = 0.0f; leave_ms_ = 0u; pointer_in_hotzone_ = false; animating_ = false;
    hovered_btn_ = WindowControlButton::None; pressed_btn_ = WindowControlButton::None;
    lens_alpha_ = 0.0f; lens_vx_ = 0.0f; lens_init_ = false; ripple_t_ = 1.0f;
}

WindowControlButton WindowControlsView::HitTestButton(float x_px, float y_px,
                                                      float vp_w_px, float dpi_scale) const noexcept {
    const float s = SafeScale(dpi_scale);
    if (hidden_by_overlay_ || vp_w_px < DpToPx(kCapsuleWidthDp, s) || !ComputeCapsuleRect(vp_w_px, s).Contains(x_px, y_px)) {
        return WindowControlButton::None;
    }
    for (int i = 1; i <= 4; ++i) {
        const auto btn = static_cast<WindowControlButton>(i);
        if (ComputeButtonRect(btn, vp_w_px, s).Contains(x_px, y_px)) return btn;
    }
    return WindowControlButton::None;
}

bool WindowControlsView::Update(uint64_t now_ms, float vp_w_px, float dpi_scale,
                                bool hidden_by_overlay, bool anim_enabled) noexcept {
    const float s = SafeScale(dpi_scale);
    hidden_by_overlay_ = hidden_by_overlay;
    hidden_by_width_ = (vp_w_px < DpToPx(kCapsuleWidthDp, s));
    if (hidden_by_overlay_ || hidden_by_width_) {
        hovered_btn_ = WindowControlButton::None; pressed_btn_ = WindowControlButton::None;
        pointer_in_hotzone_ = false; animating_ = false;
        lens_alpha_ = 0.0f; lens_vx_ = 0.0f; lens_init_ = false; ripple_t_ = 1.0f;
        if (auto_hide_) opacity_ = 0.0f;
        last_tick_ms_ = now_ms;
        return false;
    }

    const float dt_ms = (last_tick_ms_ > 0u && now_ms > last_tick_ms_)
                            ? std::min<float>(static_cast<float>(now_ms - last_tick_ms_), 50.0f)
                            : 16.0f;
    const float dt = std::clamp(dt_ms * 0.001f, 0.001f, 0.05f);
    last_tick_ms_ = now_ms;

    bool busy = false;
    if (!auto_hide_) {
        opacity_ = 1.0f; leave_ms_ = 0u;
    } else {
        const bool want_show = pointer_in_hotzone_ || hovered_btn_ != WindowControlButton::None || pressed_btn_ != WindowControlButton::None;
        if (want_show) {
            leave_ms_ = 0u;
            opacity_ = anim_enabled ? std::min(1.0f, opacity_ + dt_ms / kFadeInMs) : 1.0f;
            if (anim_enabled && opacity_ < 1.0f) busy = true;
        } else if (opacity_ > 0.0f) {
            if (leave_ms_ == 0u) {
                leave_ms_ = now_ms; busy = true;
            } else if (now_ms < leave_ms_ + kDwellBeforeHideMs) {
                busy = true;
            } else {
                opacity_ = anim_enabled ? std::max(0.0f, opacity_ - dt_ms / kFadeOutMs) : 0.0f;
                if (opacity_ <= 0.005f) { opacity_ = 0.0f; leave_ms_ = 0u; }
                else busy = true;
            }
        }
    }

    // Step click ripple & critically-damped hover LiquidDroplet spring (dormant immediately upon convergence).
    if (ripple_t_ < 1.0f) {
        if (!anim_enabled) ripple_t_ = 1.0f;
        else {
            ripple_t_ = std::min(1.0f, ripple_t_ + dt / 0.26f);
            if (ripple_t_ < 0.999f) busy = true;
            else ripple_t_ = 1.0f;
        }
    }
    const bool has_hov = (hovered_btn_ != WindowControlButton::None && opacity_ > 0.05f);
    if (!anim_enabled) {
        lens_alpha_ = has_hov ? 1.0f : 0.0f;
        lens_vx_ = 0.0f;
        lens_init_ = has_hov;
        if (has_hov) lens_cx_ = ComputeButtonRect(hovered_btn_, vp_w_px, s).CenterX();
    } else if (has_hov) {
        const float tx = ComputeButtonRect(hovered_btn_, vp_w_px, s).CenterX();
        if (!lens_init_ || lens_alpha_ <= 0.01f) {
            lens_cx_ = tx; lens_vx_ = 0.0f; lens_init_ = true;
        } else {
            lens_vx_ += (340.0f * (tx - lens_cx_) - 32.5f * lens_vx_) * dt;
            lens_cx_ += lens_vx_ * dt;
        }
        lens_alpha_ = std::min(1.0f, lens_alpha_ + dt * 10.0f);
        if (std::fabs(tx - lens_cx_) < 0.25f * s && std::fabs(lens_vx_) < 1.5f && lens_alpha_ >= 0.995f) {
            lens_cx_ = tx; lens_vx_ = 0.0f; lens_alpha_ = 1.0f;
        } else {
            busy = true;
        }
    } else if (lens_alpha_ > 0.0f) {
        lens_alpha_ = std::max(0.0f, lens_alpha_ - dt * 9.5f);
        lens_vx_ *= std::max(0.0f, 1.0f - 12.0f * dt);
        lens_cx_ += lens_vx_ * dt;
        if (lens_alpha_ <= 0.005f) { lens_alpha_ = 0.0f; lens_vx_ = 0.0f; lens_init_ = false; }
        else busy = true;
    }

    animating_ = busy;
    return busy;
}

WindowControlsAction WindowControlsView::OnPointerMove(float x_px, float y_px, uint64_t now_ms,
                                                       float vp_w_px, float dpi_scale,
                                                       bool hidden_by_overlay, bool anim_enabled) noexcept {
    WindowControlsAction out{};
    const float s = SafeScale(dpi_scale);
    hidden_by_overlay_ = hidden_by_overlay;
    hidden_by_width_ = (vp_w_px < DpToPx(kCapsuleWidthDp, s));
    if (hidden_by_overlay_ || hidden_by_width_) {
        if (hovered_btn_ != WindowControlButton::None || pointer_in_hotzone_) {
            hovered_btn_ = WindowControlButton::None; pointer_in_hotzone_ = false; out.needs_redraw = true;
        }
        return out;
    }
    const bool prev_in = pointer_in_hotzone_;
    const WindowControlButton prev_hover = hovered_btn_;
    const Rect cap = ComputeCapsuleRect(vp_w_px, s);
    pointer_in_hotzone_ = ComputeHotzoneRect(vp_w_px, s).Contains(x_px, y_px) || cap.Contains(x_px, y_px);
    const bool can_hit = (!auto_hide_ || opacity_ > 0.05f || pointer_in_hotzone_);
    hovered_btn_ = can_hit ? HitTestButton(x_px, y_px, vp_w_px, s) : WindowControlButton::None;

    if (pointer_in_hotzone_ != prev_in) {
        if (pointer_in_hotzone_) {
            leave_ms_ = 0u;
            if (auto_hide_ && opacity_ <= 0.005f) {
                opacity_ = anim_enabled ? 0.25f : 1.0f;
                last_tick_ms_ = now_ms;
                animating_ = anim_enabled && (opacity_ < 1.0f);
            }
        } else if (auto_hide_ && opacity_ > 0.0f) {
            leave_ms_ = now_ms; last_tick_ms_ = now_ms; animating_ = true;
        }
        out.needs_redraw = true;
    }
    if (hovered_btn_ != prev_hover) {
        if (hovered_btn_ != WindowControlButton::None) {
            const float tx = ComputeButtonRect(hovered_btn_, vp_w_px, s).CenterX();
            if (!lens_init_ || lens_alpha_ <= 0.01f) {
                lens_cx_ = tx; lens_vx_ = 0.0f; lens_init_ = true;
                lens_alpha_ = anim_enabled ? 0.35f : 1.0f;
            }
            if (anim_enabled) { last_tick_ms_ = now_ms; animating_ = true; }
        } else if (lens_alpha_ > 0.0f && anim_enabled) {
            last_tick_ms_ = now_ms; animating_ = true;
        }
        out.needs_redraw = true;
    }
    out.consumed = (hovered_btn_ != WindowControlButton::None) || (pressed_btn_ != WindowControlButton::None) || cap.Contains(x_px, y_px);
    return out;
}

WindowControlsAction WindowControlsView::OnPointerDown(float x_px, float y_px, uint64_t now_ms,
                                                       float vp_w_px, float dpi_scale,
                                                       bool hidden_by_overlay) noexcept {
    WindowControlsAction out{};
    hidden_by_overlay_ = hidden_by_overlay;
    if (!IsVisible()) return out;
    const WindowControlButton hit = HitTestButton(x_px, y_px, vp_w_px, dpi_scale);
    if (hit == WindowControlButton::None) return out;
    const Rect br = ComputeButtonRect(hit, vp_w_px, dpi_scale);
    pressed_btn_ = hit; hovered_btn_ = hit;
    ripple_t_ = 0.0f; ripple_cx_ = br.CenterX(); ripple_cy_ = br.CenterY();
    last_tick_ms_ = now_ms; animating_ = true;
    out.consumed = true; out.needs_redraw = true;
    return out;
}

WindowControlsAction WindowControlsView::OnPointerUp(float x_px, float y_px, uint64_t,
                                                     float vp_w_px, float dpi_scale,
                                                     bool hidden_by_overlay) noexcept {
    WindowControlsAction out{};
    hidden_by_overlay_ = hidden_by_overlay;
    if (pressed_btn_ == WindowControlButton::None) return out;
    const WindowControlButton was_pressed = pressed_btn_;
    pressed_btn_ = WindowControlButton::None;
    const WindowControlButton hit = IsVisible() ? HitTestButton(x_px, y_px, vp_w_px, dpi_scale) : WindowControlButton::None;
    out.consumed = true; out.needs_redraw = true;
    if (hit == was_pressed) out.action = was_pressed;
    return out;
}

void WindowControlsView::OnPointerLeave(uint64_t now_ms) noexcept {
    pointer_in_hotzone_ = false; hovered_btn_ = WindowControlButton::None; pressed_btn_ = WindowControlButton::None;
    if (lens_alpha_ > 0.0f) { last_tick_ms_ = now_ms; animating_ = true; }
    if (auto_hide_ && opacity_ > 0.0f && leave_ms_ == 0u) {
        leave_ms_ = now_ms; last_tick_ms_ = now_ms; animating_ = true;
    }
}

void WindowControlsView::Emit(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens,
                              float vp_w_px, float, bool always_on_top,
                              bool is_maximized_or_fullscreen, bool hidden_by_overlay) const noexcept {
    const float s = SafeScale(tokens.dpi_scale);
    if (hidden_by_overlay || opacity_ <= 0.005f || vp_w_px < DpToPx(kCapsuleWidthDp, s)) return;

    const Rect cap = ComputeCapsuleRect(vp_w_px, s);
    qv::rhi::SdfPrimitive cap_prim = tokens.BuildSurfacePrimitive(
        SurfaceVariant::ClearCapsule, cap, cap.h * 0.5f, opacity_);
    if (tokens.glass_enabled && ripple_t_ < 0.999f) {
        cap_prim.ripple_center[0] = ripple_cx_;
        cap_prim.ripple_center[1] = ripple_cy_;
        cap_prim.ripple_radius_px = DpToPx(4.0f + 26.0f * ripple_t_, s);
        cap_prim.ripple_strength = std::sin(3.14159265f * ripple_t_) * (1.0f - ripple_t_) * 0.80f * opacity_;
    }
    batcher.PushPrimitive(cap_prim);

    // 1. Analytic radial accent backlight glow for active Pin (matches ToolbarView: borderless soft halo,
    //    high-contrast opposite-polarity icon ink on top, zero texture taps).
    const float drop_h = DpToPx(26.0f, s), drop_y = cap.CenterY() - drop_h * 0.5f;
    Rect pin_plinth{};
    if (always_on_top) {
        const Rect pin_br = ComputeButtonRect(WindowControlButton::Pin, vp_w_px, s);
        const float pw = DpToPx(28.0f, s);
        pin_plinth = Rect{pin_br.CenterX() - pw * 0.5f, drop_y, pw, drop_h};
        const float glow_d = std::max(drop_h, cap.h - DpToPx(2.0f, s));
        const Rect gr{pin_br.CenterX() - glow_d * 0.5f, cap.CenterY() - glow_d * 0.5f, glow_d, glow_d};
        qv::rhi::SdfPrimitive glow{};
        gr.ToArray(glow.rect);
        glow.corner_radius = 0.0f;
        glow.squircle_n = 2.0f;
        glow.fill_rgba8 = ResolveActiveGlowFill(tokens, opacity_);
        glow.border_rgba8 = 0u;
        glow.border_width = 0.0f;
        glow.glass_strength = 0.0f;
        glow.smin_k = -3.0f;
        batcher.PushPrimitive(glow);
    }

    // 2. Hover LiquidDroplet lens (matches ToolbarView: spring inertia + C3 smin fusion with Pin plinth,
    //    0 extra primitives when idle!). Close hover softly tints the droplet ruby-red without opaque sticker heaviness.
    if (tokens.glass_enabled && lens_init_ && lens_alpha_ > 0.01f) {
        const float stretch = std::min(std::fabs(lens_vx_) * 0.008f, DpToPx(5.0f, s));
        const float swell = (pressed_btn_ != WindowControlButton::None && pressed_btn_ == hovered_btn_) ? DpToPx(1.0f, s) : 0.0f;
        const float dw = DpToPx(28.0f, s) + stretch + swell * 2.0f;
        const float dh = drop_h + swell;
        const Rect drop_r{lens_cx_ - dw * 0.5f, cap.CenterY() - dh * 0.5f, dw, dh};

        const bool fuse_pin = always_on_top && !pin_plinth.Empty() &&
                              std::fabs(drop_r.CenterX() - pin_plinth.CenterX()) > DpToPx(2.0f, s) &&
                              std::fabs(drop_r.CenterX() - pin_plinth.CenterX()) <= (drop_r.w + pin_plinth.w) * 0.5f + DpToPx(14.0f, s);
        qv::rhi::SdfPrimitive dp = tokens.BuildSurfacePrimitive(
            SurfaceVariant::LiquidDroplet, drop_r, drop_r.h * 0.5f, opacity_ * lens_alpha_);
        if (hovered_btn_ == WindowControlButton::Close) {
            const uint32_t red = (pressed_btn_ == WindowControlButton::Close) ? tokens.danger_hover : tokens.danger;
            dp.fill_rgba8 = ScaleColorAlpha(red, (tokens.is_dark ? 0.58f : 0.48f) * opacity_ * lens_alpha_);
        }
        if (fuse_pin) {
            pin_plinth.ToArray(dp.partner_rect);
            dp.partner_corner_radius = pin_plinth.h * 0.5f;
            dp.smin_k = DpToPx(10.0f, s);
        }
        batcher.PushPrimitive(dp);
    } else if (!tokens.glass_enabled && hovered_btn_ != WindowControlButton::None) {
        const Rect br = ComputeButtonRect(hovered_btn_, vp_w_px, s);
        const bool is_close = (hovered_btn_ == WindowControlButton::Close);
        const bool prs = (pressed_btn_ == hovered_btn_);
        qv::rhi::SdfPrimitive c{};
        c.rect[0] = br.CenterX() - drop_h * 0.5f; c.rect[1] = drop_y;
        c.rect[2] = drop_h; c.rect[3] = drop_h; c.corner_radius = drop_h * 0.5f; c.squircle_n = 2.0f;
        c.fill_rgba8 = ScaleColorAlpha(is_close ? (prs ? tokens.danger_hover : tokens.danger)
                                                : (prs ? tokens.bg_active : tokens.bg_hover), opacity_);
        batcher.PushPrimitive(c);
    }

    // 3. Crisp adaptive-luma vector icons (Pin active uses bright accent_hover + 0.9px adaptive shadow halo).
    const float cap_arr[4] = {cap.x, cap.y, cap.w, cap.h};
    batcher.SetAdaptiveGlyphLuma(tokens.glass_enabled, cap_arr);
    const float icon_sz = DpToPx(12.2f, s);
    for (int i = 1; i <= 4; ++i) {
        const auto btn = static_cast<WindowControlButton>(i);
        const Rect br = ComputeButtonRect(btn, vp_w_px, s);
        const bool hov = (hovered_btn_ == btn), prs = (pressed_btn_ == btn);
        std::string_view icon_id{};
        uint32_t icon_col = tokens.fg_normal;
        if (btn == WindowControlButton::Close) {
            icon_id = "ui.close";
            if (prs || hov) icon_col = tokens.danger_fg;
        } else if (btn == WindowControlButton::Pin) {
            icon_id = always_on_top ? "view.unpin" : "view.pin";
            if (always_on_top) icon_col = ResolveActiveGlowInk(tokens);
        } else if (btn == WindowControlButton::Minimize) {
            icon_id = "ui.minimize";
        } else {
            icon_id = is_maximized_or_fullscreen ? "ui.restore" : "ui.maximize";
        }
        const float ix = std::floor(br.CenterX() - icon_sz * 0.5f + 0.5f);
        const float iy = std::floor(br.CenterY() - icon_sz * 0.5f + 0.5f);
        (void)batcher.PushVectorIcon(icon_id, ix, iy, icon_sz, ScaleColorAlpha(icon_col, opacity_));
    }
    batcher.SetAdaptiveGlyphLuma(false);
}

} // namespace qv::ui
