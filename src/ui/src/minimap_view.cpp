#include "qv_ui/minimap_view.h"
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
    if (!lay.is_overflow) {
        return lay;
    }

    bool should_show = false;
    if (override_ == MinimapOverride::Show) {
        should_show = true;
    } else if (override_ == MinimapOverride::Hide) {
        should_show = false;
    } else {
        should_show = in.auto_enabled;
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
    // Top-right docking shifts down by 32dp to avoid caption/window control buttons.
    float min_y = top_inset + margin;
    if (align_x_ == 1u && align_y_ == 0u) {
        min_y = top_inset + DpToPx(kTopRightControlOffsetDp, s) + margin;
    }
    const float max_y = std::max(min_y, in.viewport_h_px - box_h - margin);
    mx = std::clamp(mx, min_x, max_x);
    my = std::clamp(my, min_y, max_y);

    lay.visible = true;
    lay.outer_rect = Rect{mx, my, box_w, box_h};

    const float close_sz = DpToPx(16.0f, s);
    lay.close_btn_rect = Rect{lay.outer_rect.Right() - close_sz, lay.outer_rect.y, close_sz, close_sz};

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
    const float norm_cx = 0.5f - (in.pan_x_px / scaled_w);
    const float norm_cy = 0.5f - (in.pan_y_px / scaled_h);
    float vx = lay.image_rect.x + norm_cx * lay.image_rect.w - vp_box_w * 0.5f;
    float vy = lay.image_rect.y + norm_cy * lay.image_rect.h - vp_box_h * 0.5f;
    vx = std::clamp(vx, lay.image_rect.x, std::max(lay.image_rect.x, lay.image_rect.Right() - vp_box_w));
    vy = std::clamp(vy, lay.image_rect.y, std::max(lay.image_rect.y, lay.image_rect.Bottom() - vp_box_h));
    lay.viewport_box = Rect{vx, vy, vp_box_w, vp_box_h};
    return lay;
}

void MinimapView::ComputePanFromPoint(float px_x, float px_y,
                                      const MinimapLayout& lay,
                                      const MinimapInput& in,
                                      float& out_pan_x, float& out_pan_y) noexcept {
    const float eff_vp_w = in.viewport_w_px;
    const float eff_vp_h = std::max(1.0f, in.viewport_h_px - std::max(0.0f, in.top_inset_px));
    const float scaled_w = static_cast<float>(in.oriented_w) * in.zoom_scale;
    const float scaled_h = static_cast<float>(in.oriented_h) * in.zoom_scale;

    const float u = (lay.image_rect.w > 1.0f)
                        ? std::clamp((px_x - lay.image_rect.x) / lay.image_rect.w, 0.0f, 1.0f)
                        : 0.5f;
    const float v = (lay.image_rect.h > 1.0f)
                        ? std::clamp((px_y - lay.image_rect.y) / lay.image_rect.h, 0.0f, 1.0f)
                        : 0.5f;

    const float max_pan_x = std::max(0.0f, (scaled_w - eff_vp_w) * 0.5f);
    const float max_pan_y = std::max(0.0f, (scaled_h - eff_vp_h) * 0.5f);
    out_pan_x = std::clamp((0.5f - u) * scaled_w, -max_pan_x, max_pan_x);
    out_pan_y = std::clamp((0.5f - v) * scaled_h, -max_pan_y, max_pan_y);
}

MinimapAction MinimapView::OnPointerMove(float x_px, float y_px,
                                         const MinimapInput& in, float dpi_scale) noexcept {
    MinimapAction act{};
    const MinimapLayout lay = ComputeLayout(in, dpi_scale);
    last_layout_ = lay;
    if (!lay.visible) {
        dragging_view_ = false;
        close_hovered_ = false;
        return act;
    }

    if (dragging_view_) {
        ComputePanFromPoint(x_px, y_px, lay, in, act.new_pan_x_px, act.new_pan_y_px);
        act.consumed = true;
        act.needs_redraw = true;
        act.pan_changed = true;
        return act;
    }

    const bool prev_hover = minimap_hovered_;
    const bool prev_close = close_hovered_;
    minimap_hovered_ = lay.outer_rect.Contains(x_px, y_px);
    close_hovered_ = lay.close_btn_rect.Contains(x_px, y_px);
    act.consumed = minimap_hovered_;
    act.needs_redraw = (close_hovered_ != prev_close) || (minimap_hovered_ != prev_hover);
    return act;
}

MinimapAction MinimapView::OnPointerDown(float x_px, float y_px,
                                         const MinimapInput& in, float dpi_scale) noexcept {
    MinimapAction act{};
    const MinimapLayout lay = ComputeLayout(in, dpi_scale);
    last_layout_ = lay;
    if (!lay.visible || !lay.outer_rect.Contains(x_px, y_px)) {
        return act;
    }

    act.consumed = true;
    act.needs_redraw = true;
    if (lay.close_btn_rect.Contains(x_px, y_px)) {
        override_ = MinimapOverride::Hide;
        dragging_view_ = false;
        act.closed_minimap = true;
        return act;
    }

    dragging_view_ = true;
    ComputePanFromPoint(x_px, y_px, lay, in, act.new_pan_x_px, act.new_pan_y_px);
    act.pan_changed = true;
    return act;
}

MinimapAction MinimapView::OnPointerUp() noexcept {
    MinimapAction act{};
    if (dragging_view_) {
        dragging_view_ = false;
        act.consumed = true;
        act.needs_redraw = true;
    }
    return act;
}

MinimapAction MinimapView::OnWheel(float x_px, float y_px,
                                   float wheel_delta_x, float wheel_delta_y,
                                   const MinimapInput& in, float dpi_scale) noexcept {
    MinimapAction act{};
    const MinimapLayout lay = ComputeLayout(in, dpi_scale);
    last_layout_ = lay;
    if (!lay.visible || !lay.outer_rect.Contains(x_px, y_px)) {
        return act;
    }

    const float eff_vp_w = in.viewport_w_px;
    const float eff_vp_h = std::max(1.0f, in.viewport_h_px - std::max(0.0f, in.top_inset_px));
    const float scaled_w = static_cast<float>(in.oriented_w) * in.zoom_scale;
    const float scaled_h = static_cast<float>(in.oriented_h) * in.zoom_scale;
    const float max_pan_x = std::max(0.0f, (scaled_w - eff_vp_w) * 0.5f);
    const float max_pan_y = std::max(0.0f, (scaled_h - eff_vp_h) * 0.5f);

    const float step = DpToPx(72.0f, dpi_scale);
    act.new_pan_x_px = std::clamp(in.pan_x_px + wheel_delta_x * step, -max_pan_x, max_pan_x);
    act.new_pan_y_px = std::clamp(in.pan_y_px + wheel_delta_y * step, -max_pan_y, max_pan_y);
    act.consumed = true;
    act.needs_redraw = true;
    act.pan_changed = true;
    return act;
}

void MinimapView::OnPointerLeave() noexcept {
    minimap_hovered_ = false;
    close_hovered_ = false;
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
    bg.fill_rgba8 = ScaleColorAlpha(0xBF0D0D0Fu, tokens.surface_opacity_scale);
    bg.border_rgba8 = 0x55FFFFFFu;
    bg.border_width = std::max(1.0f, DpToPx(1.0f, s));
    batcher.PushPrimitive(bg);

    // Zero-redecode reuse of primary GPU texture with synchronized D4 orientation.
    if (in.primary_tex != qv::rhi::kInvalidTexture) {
        qv::rhi::UiTexturedQuad q{};
        q.texture_handle = in.primary_tex;
        lay.image_rect.ToArray(q.dst_rect);
        lay.outer_rect.ToArray(q.clip_rect);
        q.corner_radius_px = r;
        q.opacity = 1.0f;
        q.ortho_rot_flip = in.ortho_rot_flip;
        batcher.PushTexturedQuad(q);
    }

    // Subtle dimmed scrim outside the active viewport box (4 non-overlapping bands clipped to outer_rect).
    auto push_scrim = [&](float rx, float ry, float rw, float rh) noexcept {
        if (rw <= 0.5f || rh <= 0.5f) return;
        qv::rhi::SdfPrimitive sc{};
        sc.rect[0] = rx; sc.rect[1] = ry; sc.rect[2] = rw; sc.rect[3] = rh;
        sc.fill_rgba8 = 0x52000000u;
        sc.squircle_n = 2.0f;
        lay.outer_rect.ToBoundsArray(sc.clip_rect);
        batcher.PushPrimitive(sc);
    };
    const Rect& o = lay.outer_rect;
    const Rect& v = lay.viewport_box;
    push_scrim(o.x, o.y, o.w, v.y - o.y);                             // Top band
    push_scrim(o.x, v.Bottom(), o.w, o.Bottom() - v.Bottom());        // Bottom band
    push_scrim(o.x, v.y, v.x - o.x, v.h);                             // Left band
    push_scrim(v.Right(), v.y, o.Right() - v.Right(), v.h);           // Right band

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

    // Outer hairline border over image edges so rounded frame stays crisp.
    qv::rhi::SdfPrimitive frame{};
    lay.outer_rect.ToArray(frame.rect);
    frame.corner_radius = r;
    frame.squircle_n = 2.0f;
    frame.border_rgba8 = 0xAAFFFFFFu;
    frame.border_width = std::max(1.0f, DpToPx(1.0f, s));
    batcher.PushPrimitive(frame);

    // Top-right 16x16dp close button (v6: subtle x, vivid red highlight on hover).
    if (close_hovered_) {
        qv::rhi::SdfPrimitive cb{};
        lay.close_btn_rect.ToArray(cb.rect);
        cb.corner_radius = DpToPx(3.0f, s);
        cb.squircle_n = 2.0f;
        cb.fill_rgba8 = 0xCCE61A1Au;
        lay.outer_rect.ToBoundsArray(cb.clip_rect);
        batcher.PushPrimitive(cb);
    }
    const float ic_sz = DpToPx(9.0f, s);
    const Rect ic_r = CenterIn(lay.close_btn_rect, ic_sz, ic_sz);
    const uint32_t x_col = close_hovered_ ? 0xFFFFFFFFu : (minimap_hovered_ ? 0xE6FFFFFFu : 0x99FFFFFFu);
    (void)batcher.PushVectorIcon("ui.close", ic_r.x, ic_r.y, ic_sz, x_col);
}

} // namespace qv::ui
