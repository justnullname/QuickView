#include "qv_ui/info_panel.h"
#include "info_panel_internal.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace qv::ui {

void InfoPanel::SetMode(InfoPanelMode mode) noexcept {
    mode_ = mode;
    if (mode_ == InfoPanelMode::Hidden) {
        dragging_ = false;
        drag_moved_ = false;
        hovered_row_ = -1;
        toggle_hovered_ = false;
        close_hovered_ = false;
        gps_coord_hovered_ = false;
        gps_link_hovered_ = false;
        hidden_by_hotspot_ = false;
    }
}

void InfoPanel::ToggleCompact() noexcept {
    if (mode_ == InfoPanelMode::Compact) {
        SetMode(InfoPanelMode::Hidden);
    } else {
        SetMode(InfoPanelMode::Compact);
    }
}

void InfoPanel::ToggleFull() noexcept {
    if (mode_ == InfoPanelMode::Full) {
        SetMode(InfoPanelMode::Hidden);
    } else {
        SetMode(InfoPanelMode::Full);
    }
}

Rect InfoPanel::ComputePanelRect(float viewport_w_px,
                                 float viewport_h_px,
                                 float dpi_scale,
                                 float top_inset_px,
                                 const InfoPanelData& data,
                                 const qv::rhi::ISdfUiBatcher* batcher,
                                 float raw_dpi_scale) const noexcept {
    if (mode_ == InfoPanelMode::Hidden || viewport_w_px <= 1.0f || viewport_h_px <= 1.0f) {
        return Rect{};
    }

    const float base_s = (dpi_scale > 0.25f) ? dpi_scale : 1.0f;
    const float raw_s = (raw_dpi_scale > 0.25f) ? raw_dpi_scale : base_s;
    const float s = ResolveEffectiveScale(raw_s, base_s);
    const float margin = DpToPx(8.0f, base_s);
    const float est_h = !panel_rect_.Empty() ? panel_rect_.h : DpToPx(22.0f, s);
    const bool avoid_win_ctrl = dragging_
                                    ? (drag_live_y_ + est_h * 0.5f <= viewport_h_px * 0.5f)
                                    : (align_y_ == 0u);
    const float win_ctrl_w = avoid_win_ctrl ? DpToPx(kWindowControlsAvoidDp, raw_s) : 0.0f;
    const float min_left = margin;
    const float max_right = std::max(min_left + DpToPx(120.0f, s), viewport_w_px - win_ctrl_w - margin);
    const float top_bound = std::max(0.0f, top_inset_px);

    float panel_w = 0.0f;
    float panel_h = 0.0f;
    const float font_px = (IsCjkLanguage(language_) ? 12.0f : 11.0f) * s;
    if (mode_ == InfoPanelMode::Compact) {
        // v6 DrawCompactInfo blueprint: 22dp height, 12dp left/right padding, 16dp '+' and 'x' buttons
        panel_h = DpToPx(22.0f, s);
        const float non_text_w = DpToPx(70.0f, s);
        const float max_panel_w = std::max(DpToPx(80.0f, s), max_right - min_left);
        const float min_panel_w = std::min(DpToPx(140.0f, s), max_panel_w);
        const std::string line = BuildCompactLine(data, std::max(DpToPx(40.0f, s), max_panel_w - non_text_w), font_px, batcher);
        panel_w = std::clamp(non_text_w + detail::MeasureUtf8WidthInfo(line, font_px, batcher),
                             min_panel_w, max_panel_w);
    } else {
        // v6 compact InfoPanel blueprint: no title header bar, starts directly at Row 0 (File),
        // icon(18dp) + label(54dp) + value, 18dp compact row height, width clamped to 230..310dp.
        const float pad = DpToPx(8.0f, s);
        const float row_h = DpToPx(18.0f, s);
        const float icon_col_w = DpToPx(18.0f, s);
        const float label_col_w = DpToPx(54.0f, s);
        BuildRows(data, DpToPx(220.0f, s), font_px, batcher, s);

        float max_row_w = DpToPx(230.0f, s);
        for (size_t i = 0; i < rows_.size(); ++i) {
            const auto& r = rows_[i];
            float w = pad * 2.0f + icon_col_w + label_col_w + detail::MeasureUtf8WidthInfo(r.value, font_px, batcher) + DpToPx(14.0f, s);
            if (!r.value_sub.empty()) {
                w += detail::MeasureUtf8WidthInfo(r.value_sub, font_px, batcher) + DpToPx(8.0f, s);
            }
            if (i == 0u) w += DpToPx(38.0f, s); // Room for top-right '-' and 'x' buttons
            max_row_w = std::max(max_row_w, w);
        }
        const float max_panel_w = std::max(DpToPx(120.0f, s), std::min(DpToPx(310.0f, s), max_right - min_left));
        const float min_panel_w = std::min(DpToPx(230.0f, s), max_panel_w);
        panel_w = std::clamp(max_row_w, min_panel_w, max_panel_w);
        panel_h = DpToPx(6.0f, s) + static_cast<float>(rows_.size()) * row_h + DpToPx(8.0f, s);
        if (data.has_histogram && ShouldShowHistogram()) {
            panel_h += DpToPx(74.0f, s);
        }
        if (data.has_gps && ShouldShowGps()) {
            panel_h += DpToPx(45.0f, s);
        }
        panel_h = std::min(panel_h, std::max(DpToPx(64.0f, s), viewport_h_px - top_bound - margin * 2.0f));
    }

    float px = 0.0f;
    float py = 0.0f;
    if (dragging_) {
        px = drag_live_x_;
        py = drag_live_y_;
    } else {
        px = (align_x_ == 0u) ? DpToPx(offset_x_dp_, base_s)
                              : (viewport_w_px - panel_w - DpToPx(offset_x_dp_, base_s));
        py = (align_y_ == 0u) ? (top_bound + DpToPx(offset_y_dp_, base_s))
                              : (viewport_h_px - panel_h - DpToPx(offset_y_dp_, base_s));
    }

    px = std::clamp(px, min_left, std::max(min_left, max_right - panel_w));
    const float min_top = top_bound + margin;
    const float max_top = std::max(min_top, viewport_h_px - panel_h - margin);
    py = std::clamp(py, min_top, max_top);
    return Rect{px, py, panel_w, panel_h};
}

bool InfoPanel::UpdateHotspotAvoidance(float pointer_x_px,
                                       float pointer_y_px,
                                       bool top_hotspot_active,
                                       float viewport_w_px,
                                       float viewport_h_px,
                                       float dpi_scale,
                                       float top_inset_px,
                                       const InfoPanelData& data,
                                       float raw_dpi_scale) noexcept {
    const bool prev = hidden_by_hotspot_;
    if (mode_ == InfoPanelMode::Hidden || dragging_ || !top_hotspot_active) {
        hidden_by_hotspot_ = false;
        return hidden_by_hotspot_ != prev;
    }

    const Rect r = ComputePanelRect(viewport_w_px, viewport_h_px, dpi_scale, top_inset_px, data, nullptr, raw_dpi_scale);
    const float s = (dpi_scale > 0.25f) ? dpi_scale : 1.0f;
    const float cx = viewport_w_px * 0.5f;
    const float hw = DpToPx(kHotspotHalfWidthDp, s);
    const float hh = DpToPx(kHotspotHeightDp, s);
    const bool overlaps = (r.y < hh) && (r.Right() > cx - hw) && (r.x < cx + hw);
    const bool pointer_in_panel = r.Contains(pointer_x_px, pointer_y_px);
    hidden_by_hotspot_ = overlaps && !pointer_in_panel;
    return hidden_by_hotspot_ != prev;
}

InfoPanelAction InfoPanel::OnPointerMove(float x_px, float y_px,
                                         float viewport_w_px, float viewport_h_px, float dpi_scale,
                                         float top_inset_px,
                                         const InfoPanelData& data,
                                         float raw_dpi_scale) noexcept {
    InfoPanelAction act{};
    if (!IsVisible()) return act;

    if (dragging_) {
        const float dx = x_px - drag_start_x_;
        const float dy = y_px - drag_start_y_;
        const float drag_thresh = DpToPx(3.0f, (dpi_scale > 0.25f) ? dpi_scale : 1.0f);
        if (std::fabs(dx) > drag_thresh || std::fabs(dy) > drag_thresh) {
            drag_moved_ = true;
        }
        drag_live_x_ = drag_origin_rect_x_ + dx;
        drag_live_y_ = drag_origin_rect_y_ + dy;
        panel_rect_ = ComputePanelRect(viewport_w_px, viewport_h_px, dpi_scale, top_inset_px, data, nullptr, raw_dpi_scale);
        act.consumed = true;
        act.needs_redraw = true;
        return act;
    }

    const bool prev_t = toggle_hovered_;
    const bool prev_c = close_hovered_;
    const bool prev_gc = gps_coord_hovered_;
    const bool prev_gl = gps_link_hovered_;
    const int32_t prev_r = hovered_row_;

    toggle_hovered_ = toggle_btn_rect_.Contains(x_px, y_px);
    close_hovered_ = close_btn_rect_.Contains(x_px, y_px);
    gps_coord_hovered_ = false;
    gps_link_hovered_ = false;
    hovered_row_ = -1;
    if (mode_ == InfoPanelMode::Full && !toggle_hovered_ && !close_hovered_) {
        gps_link_hovered_ = gps_link_rect_.Contains(x_px, y_px);
        gps_coord_hovered_ = !gps_link_hovered_ && gps_coord_rect_.Contains(x_px, y_px);
        if (!gps_link_hovered_ && !gps_coord_hovered_) {
            for (size_t i = 0; i < rows_.size(); ++i) {
                if (rows_[i].rect_px.Contains(x_px, y_px)) {
                    hovered_row_ = static_cast<int32_t>(i);
                    break;
                }
            }
        }
    }

    act.consumed = panel_rect_.Contains(x_px, y_px);
    act.needs_redraw = (toggle_hovered_ != prev_t) || (close_hovered_ != prev_c) ||
                       (gps_coord_hovered_ != prev_gc) || (gps_link_hovered_ != prev_gl) ||
                       (hovered_row_ != prev_r);
    return act;
}

InfoPanelAction InfoPanel::OnPointerDown(float x_px, float y_px,
                                         float viewport_w_px, float viewport_h_px, float dpi_scale,
                                         float top_inset_px,
                                         const InfoPanelData& data,
                                         float raw_dpi_scale) noexcept {
    InfoPanelAction act{};
    if (!IsVisible()) return act;
    if (panel_rect_.Empty()) {
        panel_rect_ = ComputePanelRect(viewport_w_px, viewport_h_px, dpi_scale, top_inset_px, data, nullptr, raw_dpi_scale);
    }
    if (data.has_gps) {
        char cbuf[64]{};
        std::snprintf(cbuf, sizeof(cbuf), "%.5f, %.5f", data.gps_lat, data.gps_lon);
        gps_copy_payload_ = cbuf;
        char ubuf[128]{};
        std::snprintf(ubuf, sizeof(ubuf), "https://www.bing.com/maps?q=%.5f,%.5f", data.gps_lat, data.gps_lon);
        gps_map_url_ = ubuf;
    } else {
        gps_copy_payload_.clear();
        gps_map_url_.clear();
    }
    if (!panel_rect_.Contains(x_px, y_px)) return act;

    act.consumed = true;
    act.needs_redraw = true;

    if (close_btn_rect_.Contains(x_px, y_px)) {
        SetMode(InfoPanelMode::Hidden);
        act.closed_panel = true;
        return act;
    }
    if (toggle_btn_rect_.Contains(x_px, y_px)) {
        SetMode(mode_ == InfoPanelMode::Compact ? InfoPanelMode::Full : InfoPanelMode::Compact);
        return act;
    }

    dragging_ = true;
    drag_moved_ = false;
    drag_start_x_ = x_px;
    drag_start_y_ = y_px;
    drag_origin_rect_x_ = panel_rect_.x;
    drag_origin_rect_y_ = panel_rect_.y;
    drag_live_x_ = panel_rect_.x;
    drag_live_y_ = panel_rect_.y;
    return act;
}

InfoPanelAction InfoPanel::OnPointerUp(float x_px, float y_px,
                                       float viewport_w_px, float viewport_h_px, float dpi_scale,
                                       float top_inset_px,
                                       float raw_dpi_scale) noexcept {
    (void)raw_dpi_scale;
    InfoPanelAction act{};
    if (!dragging_) return act;

    const float s = (dpi_scale > 0.25f) ? dpi_scale : 1.0f;
    const bool moved = drag_moved_;
    dragging_ = false;
    drag_moved_ = false;
    act.consumed = true;
    act.needs_redraw = true;

    if (moved) {
        const float cx = panel_rect_.CenterX();
        const float cy = panel_rect_.CenterY();
        align_x_ = (cx > viewport_w_px * 0.5f) ? 1u : 0u;
        align_y_ = (cy > viewport_h_px * 0.5f) ? 1u : 0u;
        const float raw_ox = (align_x_ == 0u) ? panel_rect_.x : (viewport_w_px - panel_rect_.Right());
        const float raw_oy = (align_y_ == 0u) ? (panel_rect_.y - std::max(0.0f, top_inset_px))
                                              : (viewport_h_px - panel_rect_.Bottom());
        offset_x_dp_ = std::max(8.0f, raw_ox / s);
        offset_y_dp_ = std::max(8.0f, raw_oy / s);
        act.dock_changed = true;
        act.new_align_x = align_x_;
        act.new_align_y = align_y_;
        act.new_offset_x_dp = offset_x_dp_;
        act.new_offset_y_dp = offset_y_dp_;
        return act;
    }

    if (mode_ == InfoPanelMode::Full) {
        if (gps_link_rect_.Contains(x_px, y_px) && !gps_map_url_.empty()) {
            act.open_url_utf8 = gps_map_url_;
            return act;
        }
        if (gps_coord_rect_.Contains(x_px, y_px) && !gps_copy_payload_.empty()) {
            act.copy_text_utf8 = gps_copy_payload_;
            act.copy_osd_utf8.assign(GetString(language_, StringId::OSD_CoordinatesCopied));
            return act;
        }
        for (const auto& r : rows_) {
            if (!r.rect_px.Contains(x_px, y_px)) continue;
            if (r.is_hdr_pro_toggle) {
                hdr_pro_expanded_ = !hdr_pro_expanded_;
                break;
            }
            if (!r.copy_payload.empty()) {
                act.copy_text_utf8 = r.copy_payload;
                act.copy_osd_utf8.assign(GetString(language_, r.copy_osd_id));
                break;
            }
        }
    }
    return act;
}

void InfoPanel::OnPointerLeave() noexcept {
    dragging_ = false;
    drag_moved_ = false;
    toggle_hovered_ = false;
    close_hovered_ = false;
    gps_coord_hovered_ = false;
    gps_link_hovered_ = false;
    hovered_row_ = -1;
}

void InfoPanel::Emit(qv::rhi::ISdfUiBatcher& batcher,
                     const UiTokens& tokens,
                     float viewport_w_px,
                     float viewport_h_px,
                     float top_inset_px,
                     const InfoPanelData& data) noexcept {
    if (!IsVisible()) {
        panel_rect_ = Rect{};
        return;
    }

    language_ = tokens.resolved_language;
    const float base_s = (tokens.dpi_scale > 0.25f) ? tokens.dpi_scale : 1.0f;
    const float raw_s = (tokens.raw_dpi_scale > 0.25f) ? tokens.raw_dpi_scale : base_s;
    const float s = ResolveEffectiveScale(raw_s, base_s);
    const float font_px = tokens.font_caption_dip * s;
    UiTokens panel_tokens = tokens;
    panel_tokens.dpi_scale = s;
    panel_rect_ = ComputePanelRect(viewport_w_px, viewport_h_px, base_s, top_inset_px, data, &batcher, raw_s);
    if (panel_rect_.Empty()) return;

    if (mode_ == InfoPanelMode::Compact) {
        hist_rect_ = Rect{};
        gps_coord_rect_ = Rect{};
        gps_link_rect_ = Rect{};
        // v6 DrawCompactInfo: single FrostedPanel 22dp bar with 8dp radius
        widgets::DrawSurface(batcher, panel_tokens, SurfaceVariant::FrostedPanel,
                             panel_rect_, DpToPx(8.0f, s), 1.0f);

        const float btn_sz = DpToPx(16.0f, s);
        const float btn_y = panel_rect_.y + std::floor((panel_rect_.h - btn_sz) * 0.5f + 0.5f);
        close_btn_rect_ = Rect{panel_rect_.Right() - DpToPx(10.0f, s) - btn_sz, btn_y, btn_sz, btn_sz};
        toggle_btn_rect_ = Rect{close_btn_rect_.x - DpToPx(6.0f, s) - btn_sz, btn_y, btn_sz, btn_sz};

        const float text_x = panel_rect_.x + DpToPx(12.0f, s);
        const float text_w = std::max(DpToPx(20.0f, s), toggle_btn_rect_.x - text_x - DpToPx(8.0f, s));
        const std::string line = BuildCompactLine(data, text_w, font_px, &batcher);
        const float text_y = panel_rect_.y + std::floor((panel_rect_.h - font_px) * 0.5f + 0.5f);

        batcher.PushTextRun(line, text_x, text_y, text_w, font_px,
                            tokens.fg_normal, tokens.locale_bcp47, false);

        widgets::ButtonOpts plus_opt{};
        plus_opt.variant = widgets::ButtonVariant::IconGhost;
        plus_opt.icon_id = "ui.plus";
        plus_opt.icon_size_dp = 9.0f;
        plus_opt.hovered = toggle_hovered_;
        widgets::DrawButton(batcher, panel_tokens, toggle_btn_rect_, plus_opt);

        widgets::ButtonOpts close_opt{};
        close_opt.variant = widgets::ButtonVariant::IconGhost;
        close_opt.icon_id = "ui.close";
        close_opt.icon_size_dp = 8.5f;
        close_opt.hovered = close_hovered_;
        widgets::DrawButton(batcher, panel_tokens, close_btn_rect_, close_opt);
        return;
    }

    // Full mode: liquid-glass FrostedPanel with compact v6 layout (no title header bar or divider).
    widgets::DrawSurface(batcher, panel_tokens, SurfaceVariant::FrostedPanel,
                         panel_rect_, DpToPx(10.0f, s), 1.0f);

    const float pad = DpToPx(8.0f, s);
    const float btn_sz = DpToPx(16.0f, s);
    const float btn_y = panel_rect_.y + DpToPx(5.0f, s);
    close_btn_rect_ = Rect{panel_rect_.Right() - DpToPx(5.0f, s) - btn_sz, btn_y, btn_sz, btn_sz};
    toggle_btn_rect_ = Rect{close_btn_rect_.x - DpToPx(3.0f, s) - btn_sz, btn_y, btn_sz, btn_sz};

    // Key-value grid: icon(18dp) + label(54dp) + value, compact 18dp rows starting directly at File.
    const float icon_col_w = DpToPx(18.0f, s);
    const float label_col_w = DpToPx(54.0f, s);
    const float row_h = DpToPx(18.0f, s);
    const float value_x = panel_rect_.x + pad + icon_col_w + label_col_w;
    const float value_max_w = std::max(DpToPx(40.0f, s), panel_rect_.Right() - pad - value_x);
    BuildRows(data, value_max_w, font_px, &batcher, s);

    float cur_y = panel_rect_.y + DpToPx(6.0f, s);
    const float icon_sz = DpToPx(12.0f, s);
    const uint32_t icon_col = ScaleColorAlpha(tokens.fg_muted, 0.88f);
    for (size_t i = 0; i < rows_.size(); ++i) {
        auto& row = rows_[i];
        row.rect_px = Rect{panel_rect_.x + pad * 0.5f, cur_y, panel_rect_.w - pad, row_h};
        if (static_cast<int32_t>(i) == hovered_row_) {
            qv::rhi::SdfPrimitive hl{};
            row.rect_px.ToArray(hl.rect);
            hl.corner_radius = DpToPx(4.0f, s);
            hl.fill_rgba8 = tokens.bg_hover;
            batcher.PushPrimitive(hl);
        }
        if (!row.icon_id.empty()) {
            const float ix = panel_rect_.x + pad + std::floor((icon_col_w - DpToPx(4.0f, s) - icon_sz) * 0.5f);
            const float iy = cur_y + std::floor((row_h - icon_sz) * 0.5f + 0.5f);
            (void)batcher.PushVectorIcon(row.icon_id, ix, iy, icon_sz, icon_col);
        }
        const float ty = cur_y + DpToPx(2.0f, s);
        batcher.PushTextRun(row.label, panel_rect_.x + pad + icon_col_w, ty, label_col_w - DpToPx(3.0f, s),
                            font_px, tokens.fg_muted, tokens.locale_bcp47, false);

        const float row_val_w = (i == 0u) ? std::max(DpToPx(12.0f, s), value_max_w - DpToPx(38.0f, s)) : value_max_w;
        const uint32_t val_col = row.is_hdr_pro_toggle ? tokens.accent : tokens.fg_normal;
        const uint32_t sub_col = row.is_hdr_pro_toggle ? tokens.accent : tokens.fg_muted;
        if (row.display_sub.empty()) {
            batcher.PushTextRun(row.display_value, value_x, ty, row_val_w,
                                font_px, val_col, tokens.locale_bcp47, false);
        } else {
            const float main_w = detail::MeasureUtf8WidthInfo(row.display_value, font_px, &batcher);
            const float gap = DpToPx(5.0f, s);
            batcher.PushTextRun(row.display_value, value_x, ty, std::min(row_val_w, main_w + DpToPx(4.0f, s)),
                                font_px, val_col, tokens.locale_bcp47, false);
            const float sub_x = value_x + main_w + gap;
            const float sub_w = std::max(DpToPx(10.0f, s), value_x + row_val_w - sub_x);
            if (sub_x < value_x + row_val_w - DpToPx(8.0f, s)) {
                batcher.PushTextRun(row.display_sub, sub_x, ty, sub_w,
                                    font_px, sub_col, tokens.locale_bcp47, false);
            }
        }
        cur_y += row_h;
    }

    // Top-right ultra-lightweight 16x16dp '-' and 'x' buttons (subtle idle, hover highlight / red close).
    if (toggle_hovered_) {
        qv::rhi::SdfPrimitive th{};
        toggle_btn_rect_.ToArray(th.rect);
        th.corner_radius = DpToPx(4.0f, s);
        th.fill_rgba8 = tokens.bg_hover;
        batcher.PushPrimitive(th);
    }
    const float ctl_ic = DpToPx(8.5f, s);
    const Rect min_ic = CenterIn(toggle_btn_rect_, ctl_ic, ctl_ic);
    const uint32_t min_col = toggle_hovered_ ? tokens.fg_normal : ScaleColorAlpha(tokens.fg_muted, 0.72f);
    (void)batcher.PushVectorIcon("ui.minus", min_ic.x, min_ic.y, ctl_ic, min_col);

    if (close_hovered_) {
        qv::rhi::SdfPrimitive ch{};
        close_btn_rect_.ToArray(ch.rect);
        ch.corner_radius = DpToPx(4.0f, s);
        ch.fill_rgba8 = 0xD9E53935u;
        batcher.PushPrimitive(ch);
    }
    const Rect cls_ic = CenterIn(close_btn_rect_, ctl_ic, ctl_ic);
    const uint32_t cls_col = close_hovered_ ? 0xFFFFFFFFu : ScaleColorAlpha(tokens.fg_muted, 0.72f);
    (void)batcher.PushVectorIcon("ui.close", cls_ic.x, cls_ic.y, ctl_ic, cls_col);

    // Frameless 256-bin RGB overlaid GPU histogram fused at panel bottom (64dp height, 6dp top gap).
    hist_rect_ = Rect{};
    if (data.has_histogram && ShouldShowHistogram()) {
        const float hist_h = DpToPx(64.0f, s);
        const float hy = cur_y + DpToPx(6.0f, s);
        if (hy + hist_h <= panel_rect_.Bottom() - DpToPx(2.0f, s)) {
            hist_rect_ = Rect{panel_rect_.x + pad, hy, panel_rect_.w - pad * 2.0f, hist_h};
            EmitRgbHistogram256(batcher, panel_tokens, hist_rect_, data.hist_tex,
                                data.hist_r, data.hist_g, data.hist_b,
                                data.hist_map_range, 1.0f);
            cur_y = hist_rect_.Bottom() + DpToPx(4.0f, s);
        }
    }

    // Dedicated 2-line GPS footer strictly below histogram (R1).
    gps_coord_rect_ = Rect{};
    gps_link_rect_ = Rect{};
    if (data.has_gps && ShouldShowGps()) {
        char cbuf[64]{};
        std::snprintf(cbuf, sizeof(cbuf), "%.5f, %.5f", data.gps_lat, data.gps_lon);
        gps_copy_payload_ = cbuf;
        char ubuf[128]{};
        std::snprintf(ubuf, sizeof(ubuf), "https://www.bing.com/maps?q=%.5f,%.5f",
                      data.gps_lat, data.gps_lon);
        gps_map_url_ = ubuf;

        const float gps_y = cur_y + DpToPx(4.0f, s);
        const float line_h = DpToPx(18.0f, s);
        const float line2_y = gps_y + DpToPx(20.0f, s);
        if (line2_y + line_h <= panel_rect_.Bottom() - DpToPx(2.0f, s)) {
            gps_coord_rect_ = Rect{panel_rect_.x + pad, gps_y, panel_rect_.w - pad * 2.0f, line_h};
            if (gps_coord_hovered_) {
                qv::rhi::SdfPrimitive hl{};
                gps_coord_rect_.ToArray(hl.rect);
                hl.corner_radius = DpToPx(4.0f, s);
                hl.fill_rgba8 = tokens.bg_hover;
                batcher.PushPrimitive(hl);
            }
            char gline[96]{};
            std::snprintf(gline, sizeof(gline), "GPS: %.5f, %.5f", data.gps_lat, data.gps_lon);
            batcher.PushTextRun(gline, gps_coord_rect_.x, gps_y + DpToPx(2.0f, s),
                                gps_coord_rect_.w, font_px, tokens.fg_normal, tokens.locale_bcp47, false);

            const float link_w = std::min(DpToPx(85.0f, s), std::max(DpToPx(32.0f, s), panel_rect_.w - pad * 2.0f));
            gps_link_rect_ = Rect{panel_rect_.Right() - pad - link_w, line2_y, link_w, line_h};
            if (data.has_gps_alt) {
                const float alt_w = std::max(DpToPx(16.0f, s), panel_rect_.w - pad * 2.0f - DpToPx(90.0f, s));
                char aline[64]{};
                std::snprintf(aline, sizeof(aline), "Alt: %.1fm", data.gps_alt_m);
                batcher.PushTextRun(aline, panel_rect_.x + pad, line2_y + DpToPx(2.0f, s),
                                    alt_w, font_px, tokens.fg_muted, tokens.locale_bcp47, false);
            }
            if (gps_link_hovered_) {
                qv::rhi::SdfPrimitive hl{};
                gps_link_rect_.ToArray(hl.rect);
                hl.corner_radius = DpToPx(4.0f, s);
                hl.fill_rgba8 = tokens.bg_hover;
                batcher.PushPrimitive(hl);
            }
            const uint32_t link_col = gps_link_hovered_ ? tokens.accent_hover : tokens.accent;
            batcher.PushTextRun("OpenMap", gps_link_rect_.x, line2_y + DpToPx(2.0f, s),
                                gps_link_rect_.w, font_px, link_col, tokens.locale_bcp47, false);
        }
    } else {
        gps_copy_payload_.clear();
        gps_map_url_.clear();
    }
}

bool InfoPanel::GetHoveredTooltip(Rect& out_anchor_rect, std::string_view& out_text) const noexcept {
    if (!IsVisible() || mode_ != InfoPanelMode::Full) return false;
    if (hovered_row_ >= 0 && static_cast<size_t>(hovered_row_) < rows_.size()) {
        const auto& r = rows_[static_cast<size_t>(hovered_row_)];
        if (!r.tooltip_text.empty()) {
            out_anchor_rect = r.rect_px;
            out_text = r.tooltip_text;
            return true;
        }
    }
    return false;
}

} // namespace qv::ui
