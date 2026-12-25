#include "qv_ui/gallery_view.h"
#include <algorithm>
#include <cmath>

namespace qv::ui {

bool GalleryView::IsTopHotspotVisualVisible() const noexcept {
    if (mode_ != GalleryMode::Hidden || policy_.IsSuspended()) return false;
    if (cfg_.trigger_mode != 1 && cfg_.trigger_mode != 2) return false;
    return hovering_hotspot_ || (cfg_.trigger_mode == 1 && hotspot_dwell_progress_ > 0.0f);
}

bool GalleryView::NeedsAnimTick() const noexcept {
    if (cfg_.trigger_mode == 1 && (hotspot_enter_ms_ != 0u || hotspot_dwell_progress_ > 0.0f)) return true;
    if (expand_hover_enter_ms_ != 0u && !cfg_.expand_on_click_only && cfg_.trigger_mode != 3) return true;
    if (filmstrip_leave_ms_ != 0u && mode_ == GalleryMode::Filmstrip && !pinned_) return true;
    if (recenter_pending_ && mode_ == GalleryMode::Filmstrip) return true;
    if (slider_tier_dirty_) return true;
    if (mode_ == GalleryMode::Filmstrip && std::fabs(film_velocity_x_) > 15.0f) return true;
    return false;
}

bool GalleryView::IsDraggingAny() const noexcept {
    return dragging_handle_ || slider_dragging_ || scrollbar_dragging_ ||
           resizing_filmstrip_ || body_drag_pending_ || body_dragging_h_ || body_dragging_v_;
}

Rect GalleryView::ComputeHotspotNeckRect(float vp_w, float dpi) const noexcept {
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    const float w = DpToPx(kHotspotWidthDp, s);
    const float h = DpToPx(kHotspotHeightDp, s);
    return Rect{vp_w * 0.5f - w * 0.5f, 0.0f, w, h};
}

Rect GalleryView::ComputeHotspotIconRect(float vp_w, float dpi) const noexcept {
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    const float sz = DpToPx(kHotspotIconSizeDp, s);
    const float y = DpToPx(kHotspotIconYDp, s);
    return Rect{std::floor(vp_w * 0.5f - sz * 0.5f + 0.5f), std::floor(y + 0.5f), sz, sz};
}

Rect GalleryView::ComputeHotspotIconHitRect(float vp_w, float dpi) const noexcept {
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    const Rect icon = ComputeHotspotIconRect(vp_w, s);
    // Blueprint: icon +/- 4dp (~26x26dp), expanded slightly for comfortable 30x32dp click target.
    const float pad_x = DpToPx(6.0f, s);
    const float pad_y = DpToPx(7.0f, s);
    return Rect{icon.x - pad_x, std::max(0.0f, icon.y - pad_y),
                icon.w + pad_x * 2.0f, icon.h + pad_y * 2.0f};
}

GalleryAction GalleryView::UpdateHotspotOnMove(float x_px, float y_px, uint64_t now_ms,
                                               float vp_w, float vp_h, float dpi,
                                               const GalleryDataSource& src) noexcept {
    GalleryAction act{};
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    if (cfg_.trigger_mode == 3 || policy_.IsSuspended() || src.items.empty() ||
        vp_w < DpToPx(300.0f, s) || vp_h < DpToPx(200.0f, s)) {
        if (hovering_hotspot_ || hotspot_icon_hovered_ || hotspot_dwell_progress_ > 0.0f) {
            hovering_hotspot_ = false;
            hotspot_icon_hovered_ = false;
            hotspot_enter_ms_ = 0u;
            hotspot_dwell_progress_ = 0.0f;
            act.needs_redraw = true;
        }
        return act;
    }

    const Rect neck = ComputeHotspotNeckRect(vp_w, s);
    const bool in_neck = neck.Contains(x_px, y_px);
    if (!in_neck) {
        suppress_hover_until_leave_ = false;
    }

    if (cfg_.trigger_mode == 0) {
        const float trigger_h = DpToPx(std::max(5.0f, cfg_.trigger_area_height_dp), s);
        const bool in_auto = (y_px >= 0.0f && y_px <= trigger_h &&
                              x_px >= neck.x && x_px <= neck.Right());
        if (in_auto && !suppress_hover_until_leave_) {
            Open(GalleryMode::Filmstrip, src.active_nav_index, now_ms);
            act.needs_redraw = true;
        }
        return act;
    }

    // Mode 1 (Hotspot Hover with dwell ripple) & Mode 2 (Click Hotspot)
    const Rect icon_hit = ComputeHotspotIconHitRect(vp_w, s);
    const bool prev_neck = hovering_hotspot_;
    const bool prev_icon = hotspot_icon_hovered_;
    hovering_hotspot_ = in_neck;
    hotspot_icon_hovered_ = in_neck && icon_hit.Contains(x_px, y_px);

    if (cfg_.trigger_mode == 1) {
        if (hotspot_icon_hovered_ && !suppress_hover_until_leave_) {
            if (hotspot_enter_ms_ == 0u) {
                hotspot_enter_ms_ = now_ms;
                hotspot_last_tick_ms_ = now_ms;
                hotspot_dwell_progress_ = std::max(hotspot_dwell_progress_, 0.08f);
                act.needs_redraw = true;
            }
        } else {
            if (hotspot_enter_ms_ != 0u) {
                hotspot_enter_ms_ = 0u;
                hotspot_last_tick_ms_ = now_ms;
                act.needs_redraw = true;
            }
        }
    } else {
        hotspot_enter_ms_ = 0u;
        hotspot_dwell_progress_ = 0.0f;
    }

    if (hovering_hotspot_ != prev_neck || hotspot_icon_hovered_ != prev_icon) {
        act.needs_redraw = true;
    }
    return act;
}

GalleryAction GalleryView::TryClickHotspot(float x_px, float y_px, uint64_t now_ms,
                                           float vp_w, float vp_h, float dpi,
                                           const GalleryDataSource& src) noexcept {
    GalleryAction act{};
    if (cfg_.trigger_mode != 1 && cfg_.trigger_mode != 2) return act;
    if (policy_.IsSuspended() || src.items.empty()) return act;
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    if (vp_w < DpToPx(300.0f, s) || vp_h < DpToPx(200.0f, s)) return act;

    const Rect icon_hit = ComputeHotspotIconHitRect(vp_w, s);
    if (icon_hit.Contains(x_px, y_px)) {
        Open(GalleryMode::Filmstrip, src.active_nav_index, now_ms);
        act.consumed = true;
        act.needs_redraw = true;
    }
    return act;
}

void GalleryView::EmitTopHotspot(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens,
                                 float vp_w, float vp_h) noexcept {
    if (!IsTopHotspotVisualVisible()) return;
    const float s = (tokens.dpi_scale > 0.25f) ? tokens.dpi_scale : 1.0f;
    if (vp_w < DpToPx(300.0f, s) || vp_h < DpToPx(200.0f, s)) return;

    const Rect icon_r = ComputeHotspotIconRect(vp_w, s);
    const float cx = icon_r.CenterX();
    const float cy = icon_r.CenterY();

    // Mode 1 expanding circular SDF dwell ripple (matching QuickView/UIRenderer.cpp:1497-1510).
    // Starts cleanly at the icon perimeter with ease-out expansion so pass-through sweeps are clearly visible.
    if (cfg_.trigger_mode == 1 && hotspot_dwell_progress_ > 0.005f) {
        const float p = std::clamp(hotspot_dwell_progress_, 0.0f, 1.0f);
        const float eased = 1.0f - (1.0f - p) * (1.0f - p);
        const float min_radius = icon_r.w * 0.45f;
        const float max_radius = icon_r.w * 2.4f;
        const float r = std::max(1.0f, min_radius + (max_radius - min_radius) * eased);
        const float ring_alpha = std::clamp((1.0f - p * p) * 0.85f, 0.0f, 0.85f);
        const uint32_t ripple_accent = (tokens.accent_hover != 0u) ? tokens.accent_hover : tokens.accent;

        qv::rhi::SdfPrimitive ripple{};
        Rect{cx - r, cy - r, r * 2.0f, r * 2.0f}.ToArray(ripple.rect);
        ripple.corner_radius = r;
        ripple.squircle_n = 2.0f;
        ripple.fill_rgba8 = ScaleColorAlpha(ripple_accent, ring_alpha * 0.24f);
        ripple.border_rgba8 = ScaleColorAlpha(ripple_accent, ring_alpha);
        ripple.border_width = std::max(1.5f, DpToPx(2.0f, s));
        batcher.PushPrimitive(ripple);
    }

    // 1dp drop shadow for crisp readability over bright/white image regions.
    const float sh = std::max(1.0f, std::round(DpToPx(1.0f, s)));
    const uint32_t sh_col = tokens.is_dark ? 0x73000000u : 0x80FFFFFFu;
    (void)batcher.PushVectorIcon("view.gallery", icon_r.x + sh, icon_r.y + sh, icon_r.w, sh_col);

    const uint32_t fg_col = hotspot_icon_hovered_
                                ? tokens.accent
                                : ScaleColorAlpha(tokens.fg_normal, 0.55f);
    (void)batcher.PushVectorIcon("view.gallery", icon_r.x, icon_r.y, icon_r.w, fg_col);
}

} // namespace qv::ui
