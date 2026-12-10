#include "qv_ui/info_panel.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace qv::ui {

namespace {

float MeasureUtf8Width(std::string_view text, float font_size_dip,
                       const qv::rhi::ISdfUiBatcher* batcher) noexcept {
    if (text.empty()) return 0.0f;
    if (batcher) return batcher->MeasureTextWidthPx(text, font_size_dip);
    float units = 0.0f;
    for (size_t i = 0; i < text.size();) {
        const uint8_t b = static_cast<uint8_t>(text[i]);
        if (b < 0x80u) {
            units += (b == ' ' || b == '.' || b == ':' || b == '/' || b == 'i' || b == 'l') ? 0.34f : 0.56f;
            i += 1u;
        } else if ((b & 0xE0u) == 0xC0u) {
            units += 0.62f;
            i += 2u;
        } else if ((b & 0xF0u) == 0xE0u) {
            units += 1.0f;
            i += 3u;
        } else {
            units += 1.0f;
            i += 4u;
        }
    }
    return units * font_size_dip;
}

} // namespace

void InfoPanel::SetMode(InfoPanelMode mode) noexcept {
    mode_ = mode;
    if (mode_ == InfoPanelMode::Hidden) {
        dragging_ = false;
        hovered_row_ = -1;
        toggle_hovered_ = false;
        close_hovered_ = false;
        hidden_by_hotspot_ = false;
    }
}

void InfoPanel::ToggleCompact() noexcept {
    if (mode_ == InfoPanelMode::Hidden) {
        SetMode(InfoPanelMode::Compact);
    } else {
        SetMode(InfoPanelMode::Hidden);
    }
}

void InfoPanel::ToggleFull() noexcept {
    if (mode_ == InfoPanelMode::Full) {
        SetMode(InfoPanelMode::Hidden);
    } else {
        SetMode(InfoPanelMode::Full);
    }
}

std::string InfoPanel::BuildCompactLine(const InfoPanelData& data,
                                        float avail_text_w_px,
                                        float font_size_dip,
                                        const qv::rhi::ISdfUiBatcher* batcher) const {
    std::string suffix;
    char buf[96]{};
    if (data.queue_total > 0u) {
        std::snprintf(buf, sizeof(buf), "  |  %u/%u",
                      static_cast<unsigned>(data.queue_index), static_cast<unsigned>(data.queue_total));
        suffix += buf;
    }
    if (data.image_width > 0u && data.image_height > 0u) {
        const int pct = std::max(1, static_cast<int>(std::lround(data.zoom_scale * 100.0f)));
        std::snprintf(buf, sizeof(buf), "  |  %ux%u  |  %d%%",
                      static_cast<unsigned>(data.image_width), static_cast<unsigned>(data.image_height), pct);
        suffix += buf;
    }
    if (data.file_size_bytes > 0u) {
        suffix += "  |  ";
        suffix += FormatByteSize(data.file_size_bytes);
    }

    const std::string_view fname = data.file_name_utf8.empty() ? "Untitled" : std::string_view(data.file_name_utf8);
    const float suffix_w = MeasureUtf8Width(suffix, font_size_dip, batcher);
    const float max_name_w = std::max(DpToPx(48.0f, 1.0f), avail_text_w_px - suffix_w);
    std::string line = MiddleEllipsizeUtf8(fname, max_name_w, font_size_dip, batcher);
    line += suffix;
    return line;
}

Rect InfoPanel::ComputePanelRect(float viewport_w_px,
                                 float viewport_h_px,
                                 float dpi_scale,
                                 float top_inset_px,
                                 const InfoPanelData& data,
                                 const qv::rhi::ISdfUiBatcher* batcher) const noexcept {
    if (mode_ == InfoPanelMode::Hidden || viewport_w_px <= 1.0f || viewport_h_px <= 1.0f) {
        return Rect{};
    }

    const float s = (dpi_scale > 0.25f) ? dpi_scale : 1.0f;
    const float margin = DpToPx(8.0f, s);
    const float win_ctrl_w = (align_y_ == 0u) ? DpToPx(kWindowControlsAvoidDp, s) : 0.0f;
    const float min_left = margin;
    const float max_right = std::max(min_left + DpToPx(120.0f, s), viewport_w_px - win_ctrl_w - margin);
    const float top_bound = std::max(0.0f, top_inset_px);

    float panel_w = 0.0f;
    float panel_h = 0.0f;
    if (mode_ == InfoPanelMode::Compact) {
        // v6 DrawCompactInfo blueprint: 22dp height, 12dp left/right padding, 16dp '+' and 'x' buttons
        panel_h = DpToPx(22.0f, s);
        const float non_text_w = DpToPx(70.0f, s);
        const float max_panel_w = std::max(DpToPx(120.0f, s), max_right - min_left);
        const std::string line = BuildCompactLine(data, std::max(40.0f, max_panel_w - non_text_w), 11.0f, batcher);
        panel_w = std::clamp(non_text_w + MeasureUtf8Width(line, 11.0f, batcher),
                             DpToPx(140.0f, s), max_panel_w);
    } else {
        // v6 compact InfoPanel blueprint: no title header bar, starts directly at Row 0 (File),
        // icon(18dp) + label(54dp) + value, 18dp compact row height, width clamped to 230..310dp.
        const float pad = DpToPx(8.0f, s);
        const float row_h = DpToPx(18.0f, s);
        const float icon_col_w = DpToPx(18.0f, s);
        const float label_col_w = DpToPx(54.0f, s);
        BuildRows(data, DpToPx(220.0f, s), 11.0f, batcher);

        float max_row_w = DpToPx(230.0f, s);
        for (size_t i = 0; i < rows_.size(); ++i) {
            const auto& r = rows_[i];
            float w = pad * 2.0f + icon_col_w + label_col_w + MeasureUtf8Width(r.value, 11.0f, batcher) + DpToPx(14.0f, s);
            if (!r.value_sub.empty()) {
                w += MeasureUtf8Width(r.value_sub, 11.0f, batcher) + DpToPx(8.0f, s);
            }
            if (i == 0u) w += DpToPx(38.0f, s); // Room for top-right '-' and 'x' buttons
            max_row_w = std::max(max_row_w, w);
        }
        panel_w = std::clamp(max_row_w, DpToPx(230.0f, s), std::min(DpToPx(310.0f, s), max_right - min_left));
        panel_h = DpToPx(6.0f, s) + static_cast<float>(rows_.size()) * row_h + DpToPx(8.0f, s);
        if (data.has_histogram) {
            panel_h += DpToPx(74.0f, s);
        }
        panel_h = std::min(panel_h, std::max(DpToPx(64.0f, s), viewport_h_px - top_bound - margin * 2.0f));
    }

    float px = 0.0f;
    float py = 0.0f;
    if (dragging_) {
        px = drag_live_x_;
        py = drag_live_y_;
    } else {
        px = (align_x_ == 0u) ? DpToPx(offset_x_dp_, s)
                              : (viewport_w_px - panel_w - DpToPx(offset_x_dp_, s));
        py = (align_y_ == 0u) ? (top_bound + DpToPx(offset_y_dp_, s))
                              : (viewport_h_px - panel_h - DpToPx(offset_y_dp_, s));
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
                                       const InfoPanelData& data) noexcept {
    const bool prev = hidden_by_hotspot_;
    if (mode_ == InfoPanelMode::Hidden || dragging_ || !top_hotspot_active) {
        hidden_by_hotspot_ = false;
        return hidden_by_hotspot_ != prev;
    }

    const Rect r = ComputePanelRect(viewport_w_px, viewport_h_px, dpi_scale, top_inset_px, data, nullptr);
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
                                         const InfoPanelData& data) noexcept {
    InfoPanelAction act{};
    if (!IsVisible()) return act;

    if (dragging_) {
        const float dx = x_px - drag_start_x_;
        const float dy = y_px - drag_start_y_;
        if (std::fabs(dx) > 3.0f || std::fabs(dy) > 3.0f) {
            drag_moved_ = true;
        }
        drag_live_x_ = drag_origin_rect_x_ + dx;
        drag_live_y_ = drag_origin_rect_y_ + dy;
        panel_rect_ = ComputePanelRect(viewport_w_px, viewport_h_px, dpi_scale, top_inset_px, data, nullptr);
        act.consumed = true;
        act.needs_redraw = true;
        return act;
    }

    const bool prev_t = toggle_hovered_;
    const bool prev_c = close_hovered_;
    const int32_t prev_r = hovered_row_;

    toggle_hovered_ = toggle_btn_rect_.Contains(x_px, y_px);
    close_hovered_ = close_btn_rect_.Contains(x_px, y_px);
    hovered_row_ = -1;
    if (mode_ == InfoPanelMode::Full && !toggle_hovered_ && !close_hovered_) {
        for (size_t i = 0; i < rows_.size(); ++i) {
            if (rows_[i].rect_px.Contains(x_px, y_px)) {
                hovered_row_ = static_cast<int32_t>(i);
                break;
            }
        }
    }

    act.consumed = panel_rect_.Contains(x_px, y_px);
    act.needs_redraw = (toggle_hovered_ != prev_t) || (close_hovered_ != prev_c) || (hovered_row_ != prev_r);
    return act;
}

InfoPanelAction InfoPanel::OnPointerDown(float x_px, float y_px,
                                         float viewport_w_px, float viewport_h_px, float dpi_scale,
                                         float top_inset_px,
                                         const InfoPanelData& data) noexcept {
    InfoPanelAction act{};
    if (!IsVisible()) return act;
    if (panel_rect_.Empty()) {
        panel_rect_ = ComputePanelRect(viewport_w_px, viewport_h_px, dpi_scale, top_inset_px, data, nullptr);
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
                                       float top_inset_px) noexcept {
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
        return act;
    }

    if (mode_ == InfoPanelMode::Full) {
        for (const auto& r : rows_) {
            if (r.rect_px.Contains(x_px, y_px) && !r.copy_payload.empty()) {
                act.copy_text_utf8 = r.copy_payload;
                act.copy_osd_utf8 = "Copied " + r.copy_label;
                break;
            }
        }
    }
    return act;
}

void InfoPanel::OnPointerLeave() noexcept {
    toggle_hovered_ = false;
    close_hovered_ = false;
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

    const float s = tokens.dpi_scale;
    panel_rect_ = ComputePanelRect(viewport_w_px, viewport_h_px, s, top_inset_px, data, &batcher);
    if (panel_rect_.Empty()) return;

    if (mode_ == InfoPanelMode::Compact) {
        // v6 DrawCompactInfo: single FrostedPanel 22dp bar with 8dp radius
        widgets::DrawSurface(batcher, tokens, SurfaceVariant::FrostedPanel,
                             panel_rect_, DpToPx(8.0f, s), 1.0f);

        const float btn_sz = DpToPx(16.0f, s);
        const float btn_y = panel_rect_.y + std::floor((panel_rect_.h - btn_sz) * 0.5f + 0.5f);
        close_btn_rect_ = Rect{panel_rect_.Right() - DpToPx(10.0f, s) - btn_sz, btn_y, btn_sz, btn_sz};
        toggle_btn_rect_ = Rect{close_btn_rect_.x - DpToPx(6.0f, s) - btn_sz, btn_y, btn_sz, btn_sz};

        const float text_x = panel_rect_.x + DpToPx(12.0f, s);
        const float text_w = std::max(20.0f, toggle_btn_rect_.x - text_x - DpToPx(8.0f, s));
        const std::string line = BuildCompactLine(data, text_w, tokens.font_caption_dip, &batcher);
        const float text_y = panel_rect_.y + std::floor((panel_rect_.h - DpToPx(tokens.font_caption_dip, s)) * 0.5f + 0.5f);

        batcher.PushTextRun(line, text_x, text_y, text_w, tokens.font_caption_dip,
                            tokens.fg_normal, tokens.locale_bcp47, false);

        widgets::ButtonOpts plus_opt{};
        plus_opt.variant = widgets::ButtonVariant::IconGhost;
        plus_opt.icon_id = "ui.plus";
        plus_opt.icon_size_dp = 9.0f;
        plus_opt.hovered = toggle_hovered_;
        widgets::DrawButton(batcher, tokens, toggle_btn_rect_, plus_opt);

        widgets::ButtonOpts close_opt{};
        close_opt.variant = widgets::ButtonVariant::IconGhost;
        close_opt.icon_id = "ui.close";
        close_opt.icon_size_dp = 8.5f;
        close_opt.hovered = close_hovered_;
        widgets::DrawButton(batcher, tokens, close_btn_rect_, close_opt);
        return;
    }

    // Full mode: liquid-glass FrostedPanel with compact v6 layout (no title header bar or divider).
    widgets::DrawSurface(batcher, tokens, SurfaceVariant::FrostedPanel,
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
    const float value_max_w = std::max(40.0f, panel_rect_.Right() - pad - value_x);
    BuildRows(data, value_max_w, tokens.font_caption_dip, &batcher);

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
                            tokens.font_caption_dip, tokens.fg_muted, tokens.locale_bcp47, false);

        const float row_val_w = (i == 0u) ? std::max(36.0f, value_max_w - DpToPx(38.0f, s)) : value_max_w;
        if (row.display_sub.empty()) {
            batcher.PushTextRun(row.display_value, value_x, ty, row_val_w,
                                tokens.font_caption_dip, tokens.fg_normal, tokens.locale_bcp47, false);
        } else {
            const float main_w = MeasureUtf8Width(row.display_value, tokens.font_caption_dip, &batcher);
            const float gap = DpToPx(5.0f, s);
            batcher.PushTextRun(row.display_value, value_x, ty, std::min(row_val_w, main_w + 4.0f),
                                tokens.font_caption_dip, tokens.fg_normal, tokens.locale_bcp47, false);
            const float sub_x = value_x + main_w + gap;
            const float sub_w = std::max(10.0f, value_x + row_val_w - sub_x);
            if (sub_x < value_x + row_val_w - 8.0f) {
                batcher.PushTextRun(row.display_sub, sub_x, ty, sub_w,
                                    tokens.font_caption_dip, tokens.fg_muted, tokens.locale_bcp47, false);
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
    if (data.has_histogram) {
        const float hist_h = DpToPx(64.0f, s);
        const float hy = cur_y + DpToPx(6.0f, s);
        if (hy + hist_h <= panel_rect_.Bottom() - DpToPx(2.0f, s)) {
            hist_rect_ = Rect{panel_rect_.x + pad, hy, panel_rect_.w - pad * 2.0f, hist_h};
            EmitRgbHistogram256(batcher, tokens, hist_rect_, data.hist_tex,
                                data.hist_r, data.hist_g, data.hist_b,
                                data.hist_map_range, 1.0f);
        }
    }
}

bool InfoPanel::GetHoveredTooltip(Rect& out_anchor_rect, std::string_view& out_text) const noexcept {
    if (!IsVisible() || mode_ != InfoPanelMode::Full) return false;
    if (hovered_row_ >= 0 && static_cast<size_t>(hovered_row_) < rows_.size()) {
        const auto& r = rows_[static_cast<size_t>(hovered_row_)];
        if (r.truncated && !r.value.empty()) {
            out_anchor_rect = r.rect_px;
            out_text = r.value;
            return true;
        }
    }
    return false;
}

} // namespace qv::ui
