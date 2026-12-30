#include "qv_ui/minimap_view.h"
#include "qv_core/input_arbiter.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cmath>

namespace qv::ui {

MinimapLayout MinimapView::ComputeLayout(const MinimapInput& in, float dpi_scale) const noexcept {
    MinimapLayout lay{};
    if (in.suppressed_by_overlay || in.oriented_w == 0u || in.oriented_h == 0u ||
        in.viewport_w_px <= 1.0f || in.viewport_h_px <= 1.0f || in.zoom_scale <= 0.0001f) {
        return lay;
    }

    const float s = (dpi_scale > 0.25f) ? dpi_scale : 1.0f;
    const float top_inset = std::max(0.0f, in.top_inset_px);
    const float eff_vp_w = in.viewport_w_px;
    const float eff_vp_h = std::max(1.0f, in.viewport_h_px - top_inset);
    const float scaled_w = static_cast<float>(in.oriented_w) * in.zoom_scale;
    const float scaled_h = static_cast<float>(in.oriented_h) * in.zoom_scale;

    lay.is_overflow = (scaled_w > eff_vp_w + 1.0f) || (scaled_h > eff_vp_h + 1.0f);
    const bool auto_overflow_1_5x =
        lay.is_overflow && ((scaled_w > eff_vp_w * 1.5f) || (scaled_h > eff_vp_h * 1.5f));

    bool should_show = false;
    if (lay.is_overflow) {
        if (override_ == MinimapOverride::Show) {
            should_show = true;
        } else if (override_ == MinimapOverride::Hide) {
            should_show = false;
        } else if (display_mode_ == 2) {
            should_show = false;
        } else if (display_mode_ == 1) {
            should_show = true;
        } else {
            should_show = in.auto_enabled && auto_overflow_1_5x;
        }
    }
    if (!should_show) {
        return lay;
    }

    const float max_side = DpToPx(kMaxSideDp, s);
    const float min_side = DpToPx(kMinSideDp, s);
    const float aspect = static_cast<float>(in.oriented_w) / static_cast<float>(in.oriented_h);
    float box_w = max_side;
    float box_h = max_side;
    if (aspect > 1.0f) {
        box_h = max_side / aspect;
    } else {
        box_w = max_side * aspect;
    }
    box_w = std::max(min_side, std::floor(box_w + 0.5f));
    box_h = std::max(min_side, std::floor(box_h + 0.5f));

    const float margin = DpToPx(8.0f, s);
    float mx = (align_x_ == 0u) ? DpToPx(offset_x_dp_, s)
                                : (in.viewport_w_px - box_w - DpToPx(offset_x_dp_, s));
    float my = (align_y_ == 0u) ? (top_inset + DpToPx(offset_y_dp_, s))
                                : (in.viewport_h_px - box_h - DpToPx(offset_y_dp_, s));

    const float min_x = margin;
    const float max_x = std::max(min_x, in.viewport_w_px - box_w - margin);
    // Top-right docking shifts down to avoid 32dp caption/window control buttons without double-adding top_inset.
    float min_y = top_inset + margin;
    if (align_x_ == 1u && align_y_ == 0u) {
        min_y = std::max(min_y, DpToPx(kTopRightControlOffsetDp, s) + margin);
    }
    const float max_y = std::max(min_y, in.viewport_h_px - box_h - margin);
    mx = std::clamp(mx, min_x, max_x);
    my = std::clamp(my, min_y, max_y);

    lay.visible = true;
    lay.outer_rect = Rect{mx, my, box_w, box_h};

    const float close_sz = DpToPx(16.0f, s);
    lay.close_btn_rect = Rect{
        lay.outer_rect.Right() - close_sz,
        lay.outer_rect.y,
        close_sz,
        close_sz
    };

    // Isotropic fit of oriented image inside outer_rect (matches v6 CalculateMinimapGeometry).
    const float sx = lay.outer_rect.w / static_cast<float>(in.oriented_w);
    const float sy = lay.outer_rect.h / static_cast<float>(in.oriented_h);
    lay.fit_scale = std::min(sx, sy);
    const float draw_w = static_cast<float>(in.oriented_w) * lay.fit_scale;
    const float draw_h = static_cast<float>(in.oriented_h) * lay.fit_scale;
    lay.image_rect = Rect{
        lay.outer_rect.CenterX() - draw_w * 0.5f,
        lay.outer_rect.CenterY() - draw_h * 0.5f,
        draw_w,
        draw_h
    };

    // Compute visible viewport rectangle projected into minimap image_rect.
    const float vis_ratio_w = std::clamp(eff_vp_w / scaled_w, 0.02f, 1.0f);
    const float vis_ratio_h = std::clamp(eff_vp_h / scaled_h, 0.02f, 1.0f);
    const float vp_box_w = std::max(DpToPx(8.0f, s), lay.image_rect.w * vis_ratio_w);
    const float vp_box_h = std::max(DpToPx(8.0f, s), lay.image_rect.h * vis_ratio_h);

    // pan_x_px > 0 shifts image right, meaning viewport looks further left on the image.
    // Pinned filmstrip centers the image around pan_y_origin = top_inset * 0.5f.
    const float pan_y_origin = top_inset * 0.5f;
    const float norm_cx = 0.5f - (in.pan_x_px / scaled_w);
    const float norm_cy = 0.5f - ((in.pan_y_px - pan_y_origin) / scaled_h);
    float vx = lay.image_rect.x + norm_cx * lay.image_rect.w - vp_box_w * 0.5f;
    float vy = lay.image_rect.y + norm_cy * lay.image_rect.h - vp_box_h * 0.5f;
    vx = std::clamp(vx, lay.image_rect.x, std::max(lay.image_rect.x, lay.image_rect.Right() - vp_box_w));
    vy = std::clamp(vy, lay.image_rect.y, std::max(lay.image_rect.y, lay.image_rect.Bottom() - vp_box_h));
    lay.viewport_box = Rect{vx, vy, vp_box_w, vp_box_h};
    return lay;
}

MinimapView::HitTier MinimapView::HitTest(float x_px, float y_px,
                                            const MinimapLayout& lay, float dpi_scale) noexcept {
    if (!lay.visible) return HitTier::None;
    if (lay.close_btn_rect.Contains(x_px, y_px)) return HitTier::CloseBtn;
    if (lay.outer_rect.Contains(x_px, y_px)) return HitTier::Interior;
    const float edge = DpToPx(kEdgeHitMarginDp, (dpi_scale > 0.25f) ? dpi_scale : 1.0f);
    const Rect ring_rect{
        lay.outer_rect.x - edge,
        lay.outer_rect.y - edge,
        lay.outer_rect.w + edge * 2.0f,
        lay.outer_rect.h + edge * 2.0f
    };
    return ring_rect.Contains(x_px, y_px) ? HitTier::EdgeRing : HitTier::None;
}

void MinimapView::ComputePanFromPoint(float px_x, float px_y,
                                      const MinimapLayout& lay,
                                      const MinimapInput& in,
                                      float& out_pan_x, float& out_pan_y) noexcept {
    const float top_inset = std::max(0.0f, in.top_inset_px);
    const float eff_vp_w = in.viewport_w_px;
    const float eff_vp_h = std::max(1.0f, in.viewport_h_px - top_inset);
    const float scaled_w = static_cast<float>(in.oriented_w) * in.zoom_scale;
    const float scaled_h = static_cast<float>(in.oriented_h) * in.zoom_scale;

    const float u = (lay.image_rect.w > 1.0f)
                        ? std::clamp((px_x - lay.image_rect.x) / lay.image_rect.w, 0.0f, 1.0f)
                        : 0.5f;
    const float v = (lay.image_rect.h > 1.0f)
                        ? std::clamp((px_y - lay.image_rect.y) / lay.image_rect.h, 0.0f, 1.0f)
                        : 0.5f;

    const float pan_y_origin = top_inset * 0.5f;
    const float max_pan_x = std::max(0.0f, (scaled_w - eff_vp_w) * 0.5f);
    const float max_pan_y = std::max(0.0f, (scaled_h - eff_vp_h) * 0.5f);
    out_pan_x = std::clamp((0.5f - u) * scaled_w, -max_pan_x, max_pan_x);
    out_pan_y = pan_y_origin + std::clamp((0.5f - v) * scaled_h, -max_pan_y, max_pan_y);
}

MinimapAction MinimapView::OnPointerMove(float x_px, float y_px,
                                         const MinimapInput& in, float dpi_scale) noexcept {
    MinimapAction act{};
    const MinimapLayout lay = ComputeLayout(in, dpi_scale);
    last_layout_ = lay;
    if (!lay.visible) {
        CancelDrag();
        return act;
    }

    if (dragging_window_) {
        const float s = (dpi_scale > 0.25f) ? dpi_scale : 1.0f;
        const float top_inset = std::max(0.0f, in.top_inset_px);
        const float box_w = lay.outer_rect.w;
        const float box_h = lay.outer_rect.h;
        const float margin = DpToPx(8.0f, s);
        const float min_x = margin;
        const float max_x = std::max(min_x, in.viewport_w_px - box_w - margin);
        const float raw_x = drag_start_x_px_ + (x_px - drag_anchor_x_px_);
        const float raw_y = drag_start_y_px_ + (y_px - drag_anchor_y_px_);
        const float clamped_x = std::clamp(raw_x, min_x, max_x);
        const uint8_t new_ax = (clamped_x + box_w * 0.5f < in.viewport_w_px * 0.5f) ? 0u : 1u;

        float min_y = top_inset + margin;
        if (new_ax == 1u) {
            min_y = std::max(min_y, DpToPx(kTopRightControlOffsetDp, s) + margin);
        }
        const float max_y = std::max(min_y, in.viewport_h_px - box_h - margin);
        const float clamped_y = std::clamp(raw_y, min_y, max_y);
        const float eff_mid_y = top_inset + std::max(1.0f, in.viewport_h_px - top_inset) * 0.5f;
        const uint8_t new_ay = (clamped_y + box_h * 0.5f < eff_mid_y) ? 0u : 1u;

        align_x_ = new_ax;
        align_y_ = new_ay;
        offset_x_dp_ = std::max(0.0f, ((align_x_ == 0u) ? clamped_x : (in.viewport_w_px - box_w - clamped_x)) / s);
        offset_y_dp_ = std::max(0.0f, ((align_y_ == 0u) ? (clamped_y - top_inset) : (in.viewport_h_px - box_h - clamped_y)) / s);
        last_layout_ = ComputeLayout(in, dpi_scale);
        act.consumed = true;
        act.needs_redraw = true;
        act.cursor = qv::core::CursorShape::SizeAll;
        return act;
    }

    if (dragging_view_) {
        ComputePanFromPoint(x_px, y_px, lay, in, act.new_pan_x_px, act.new_pan_y_px);
        act.consumed = true;
        act.needs_redraw = true;
        act.pan_changed = true;
        act.cursor = qv::core::CursorShape::Hand;
        return act;
    }

    const HitTier hit = HitTest(x_px, y_px, lay, dpi_scale);
    const bool prev_hover = minimap_hovered_;
    const bool prev_close = close_hovered_;
    minimap_hovered_ = (hit != HitTier::None);
    close_hovered_ = (hit == HitTier::CloseBtn);
    edge_hovered_ = (hit == HitTier::EdgeRing);
    act.consumed = minimap_hovered_;
    act.needs_redraw = (close_hovered_ != prev_close) || (minimap_hovered_ != prev_hover);
    if (hit == HitTier::CloseBtn || hit == HitTier::Interior) {
        act.cursor = qv::core::CursorShape::Hand;
    } else if (hit == HitTier::EdgeRing) {
        act.cursor = qv::core::CursorShape::SizeAll;
    }
    return act;
}

MinimapAction MinimapView::OnPointerDown(float x_px, float y_px,
                                         const MinimapInput& in, float dpi_scale) noexcept {
    MinimapAction act{};
    const MinimapLayout lay = ComputeLayout(in, dpi_scale);
    last_layout_ = lay;
    const HitTier hit = HitTest(x_px, y_px, lay, dpi_scale);
    if (hit == HitTier::None) {
        return act;
    }

    act.consumed = true;
    act.needs_redraw = true;
    if (hit == HitTier::CloseBtn) {
        override_ = MinimapOverride::Hide;
        dragging_view_ = false;
        dragging_window_ = false;
        act.closed_minimap = true;
        act.cursor = qv::core::CursorShape::Hand;
        return act;
    }

    if (hit == HitTier::EdgeRing) {
        dragging_window_ = true;
        dragging_view_ = false;
        drag_anchor_x_px_ = x_px;
        drag_anchor_y_px_ = y_px;
        drag_start_x_px_ = lay.outer_rect.x;
        drag_start_y_px_ = lay.outer_rect.y;
        act.cursor = qv::core::CursorShape::SizeAll;
        return act;
    }

    dragging_view_ = true;
    dragging_window_ = false;
    ComputePanFromPoint(x_px, y_px, lay, in, act.new_pan_x_px, act.new_pan_y_px);
    act.pan_changed = true;
    act.cursor = qv::core::CursorShape::Hand;
    return act;
}

MinimapAction MinimapView::OnPointerUp() noexcept {
    MinimapAction act{};
    if (dragging_view_) {
        dragging_view_ = false;
        act.consumed = true;
        act.needs_redraw = true;
    } else if (dragging_window_) {
        dragging_window_ = false;
        act.consumed = true;
        act.needs_redraw = true;
        act.dock_changed = true;
    }
    return act;
}

MinimapAction MinimapView::OnWheel(float x_px, float y_px,
                                   float wheel_delta_x, float wheel_delta_y,
                                   const MinimapInput& in, float dpi_scale,
                                   uint8_t mods) noexcept {
    MinimapAction act{};
    const MinimapLayout lay = ComputeLayout(in, dpi_scale);
    last_layout_ = lay;
    if (HitTest(x_px, y_px, lay, dpi_scale) == HitTier::None) {
        return act;
    }
    if ((mods & (qv::core::MOD_CTRL | qv::core::MOD_ALT)) != 0u) {
        return act; // Yield Ctrl/Alt + wheel to main canvas zoom
    }

    float dx = wheel_delta_x;
    float dy = wheel_delta_y;
    if ((mods & qv::core::MOD_SHIFT) != 0u && std::fabs(dy) > 0.0f && std::fabs(dx) < 0.0001f) {
        dx = dy;
        dy = 0.0f;
    }
    if (in.invert_wheel) {
        dx = -dx;
        dy = -dy;
    }

    const float top_inset = std::max(0.0f, in.top_inset_px);
    const float eff_vp_w = in.viewport_w_px;
    const float eff_vp_h = std::max(1.0f, in.viewport_h_px - top_inset);
    const float scaled_w = static_cast<float>(in.oriented_w) * in.zoom_scale;
    const float scaled_h = static_cast<float>(in.oriented_h) * in.zoom_scale;
    const float pan_y_origin = top_inset * 0.5f;
    const float max_pan_x = std::max(0.0f, (scaled_w - eff_vp_w) * 0.5f);
    const float max_pan_y = std::max(0.0f, (scaled_h - eff_vp_h) * 0.5f);

    const float s = (dpi_scale > 0.25f) ? dpi_scale : 1.0f;
    const float base_step = (in.pan_step_normal > 0.0f) ? in.pan_step_normal : 20.0f;
    const float step = base_step * s;
    act.new_pan_x_px = std::clamp(in.pan_x_px + dx * step, -max_pan_x, max_pan_x);
    act.new_pan_y_px = std::clamp(in.pan_y_px + dy * step, pan_y_origin - max_pan_y, pan_y_origin + max_pan_y);
    act.consumed = true;
    act.needs_redraw = true;
    act.pan_changed = true;
    return act;
}

void MinimapView::CancelDrag() noexcept {
    dragging_view_ = false;
    dragging_window_ = false;
    minimap_hovered_ = false;
    close_hovered_ = false;
    edge_hovered_ = false;
}

void MinimapView::OnPointerLeave() noexcept {
    CancelDrag();
}

void MinimapView::Emit(qv::rhi::ISdfUiBatcher& batcher,
                       const UiTokens& tokens,
                       const MinimapInput& in) noexcept {
    const MinimapLayout lay = ComputeLayout(in, tokens.dpi_scale);
    last_layout_ = lay;
    if (!lay.visible) return;

    const float s = tokens.dpi_scale;
    const float r = DpToPx(6.0f, s);

    // v6 DrawNavigator blueprint: clean 6dp rounded dark backing (zero heavy bottom shadow).
    qv::rhi::SdfPrimitive bg{};
    lay.outer_rect.ToArray(bg.rect);
    bg.corner_radius = r;
    bg.squircle_n = 2.0f;
    bg.fill_rgba8 = ScaleColorAlpha(tokens.solid_background_inverted, tokens.surface_opacity_scale);
    batcher.PushPrimitive(bg);

    // Zero-redecode reuse of primary GPU texture with synchronized D4 orientation and
    // single-pass rounded outside-viewport dimming (eliminates 4-corner rectangular scrim bleed).
    if (in.primary_tex != qv::rhi::kInvalidTexture) {
        qv::rhi::UiTexturedQuad q{};
        q.texture_handle = in.primary_tex;
        lay.image_rect.ToArray(q.dst_rect);
        lay.outer_rect.ToArray(q.clip_rect);
        q.corner_radius_px = r;
        q.opacity = 1.0f;
        q.ortho_rot_flip = in.ortho_rot_flip;
        if (lay.image_rect.w > 1.0f && lay.image_rect.h > 1.0f) {
            q.highlight_uv_rect[0] = std::clamp((lay.viewport_box.x - lay.image_rect.x) / lay.image_rect.w, 0.0f, 1.0f);
            q.highlight_uv_rect[1] = std::clamp((lay.viewport_box.y - lay.image_rect.y) / lay.image_rect.h, 0.0f, 1.0f);
            q.highlight_uv_rect[2] = std::clamp((lay.viewport_box.Right() - lay.image_rect.x) / lay.image_rect.w, 0.0f, 1.0f);
            q.highlight_uv_rect[3] = std::clamp((lay.viewport_box.Bottom() - lay.image_rect.y) / lay.image_rect.h, 0.0f, 1.0f);
            q.outside_dim_alpha = lay.is_overflow ? 0.38f : 0.0f;
        }
        batcher.PushTexturedQuad(q);
    }

    // Theme accent viewport box overlay (v6: 15% accent fill + 1.5dp 85% accent stroke).
    qv::rhi::SdfPrimitive vp{};
    lay.viewport_box.ToArray(vp.rect);
    vp.corner_radius = DpToPx(1.5f, s);
    vp.squircle_n = 2.0f;
    vp.fill_rgba8 = ScaleColorAlpha(tokens.accent, 0.15f);
    vp.border_rgba8 = ScaleColorAlpha(tokens.accent, 0.88f);
    vp.border_width = std::max(1.5f, DpToPx(1.5f, s));
    lay.outer_rect.ToBoundsArray(vp.clip_rect);
    batcher.PushPrimitive(vp);

    // Subtle 1px dual-hairline border (v6 blueprint): soft dark outer rim + faint silver inner edge
    // so the minimap separates cleanly across pure white, pure black, and colorful backdrops.
    qv::rhi::SdfPrimitive outer_ring{};
    Rect{lay.outer_rect.x - 1.0f, lay.outer_rect.y - 1.0f,
         lay.outer_rect.w + 2.0f, lay.outer_rect.h + 2.0f}.ToArray(outer_ring.rect);
    outer_ring.corner_radius = r + 1.0f;
    outer_ring.squircle_n = 2.0f;
    outer_ring.border_rgba8 = tokens.surface_stroke_flyout;
    outer_ring.border_width = 1.0f;
    batcher.PushPrimitive(outer_ring);

    qv::rhi::SdfPrimitive inner_ring{};
    lay.outer_rect.ToArray(inner_ring.rect);
    inner_ring.corner_radius = r;
    inner_ring.squircle_n = 2.0f;
    inner_ring.border_rgba8 = tokens.border_subtle;
    inner_ring.border_width = 1.0f;
    batcher.PushPrimitive(inner_ring);

    // Top-right 16x16dp close button: hidden when pointer is outside minimap;
    // unbacked stroked 'x' on minimap hover, red highlight fill on close hover (v6 blueprint).
    if (minimap_hovered_) {
        if (close_hovered_) {
            qv::rhi::SdfPrimitive cb{};
            lay.close_btn_rect.ToArray(cb.rect);
            cb.corner_radius = DpToPx(5.0f, s);
            cb.squircle_n = 2.0f;
            cb.fill_rgba8 = ScaleColorAlpha(tokens.danger, 0.85f);
            lay.outer_rect.ToBoundsArray(cb.clip_rect);
            batcher.PushPrimitive(cb);
        }
        const float ic_sz = DpToPx(8.0f, s);
        const Rect ic_r = CenterIn(lay.close_btn_rect, ic_sz, ic_sz);
        const float sh_off = std::max(1.0f, 0.75f * s);
        (void)batcher.PushVectorIcon("ui.close", ic_r.x, ic_r.y + sh_off, ic_sz,
                                     ScaleColorAlpha(tokens.solid_background_inverted, 0.65f));
        (void)batcher.PushVectorIcon("ui.close", ic_r.x, ic_r.y, ic_sz,
                                     close_hovered_ ? tokens.danger_fg : ScaleColorAlpha(tokens.text_on_inverted_primary, 0.85f));
    }
}

} // namespace qv::ui
