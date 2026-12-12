#include "qv_ui/gallery_view.h"
#include "qv_ui/info_panel.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace qv::ui {

GalleryView::GridMetrics GalleryView::ComputeGridMetrics(float vp_w, float vp_h, float dpi,
                                                         size_t count) const noexcept {
    GridMetrics gm{};
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    // v6 GalleryOverlay.h: PADDING = 24dp, BOTTOM_BAR_HEIGHT = 32dp, gapRatio = 0.10
    gm.pad_px = DpToPx(24.0f, s);
    gm.bar_h = DpToPx(kBottomBarHeightDp, s);
    gm.checkbox_hit_px = DpToPx(26.0f, s);
    const float sb_w = DpToPx(12.0f, s);
    gm.grid_rect = Rect{0.0f, 0.0f, vp_w, std::max(0.0f, vp_h - gm.bar_h)};
    gm.bar_rect = Rect{0.0f, std::max(0.0f, vp_h - gm.bar_h), vp_w, gm.bar_h};
    gm.scrollbar_rect = Rect{std::max(0.0f, vp_w - sb_w - DpToPx(2.0f, s)), DpToPx(6.0f, s),
                             sb_w, std::max(0.0f, gm.grid_rect.h - DpToPx(12.0f, s))};

    const float avail_w = std::max(DpToPx(100.0f, s), vp_w - gm.pad_px * 2.0f - sb_w);
    if (view_style_ == GalleryViewStyle::Detail) {
        const float min_col_w = DpToPx(320.0f, s);
        gm.cols = std::max<int32_t>(1, static_cast<int32_t>(avail_w / min_col_w));
        gm.gap_px = DpToPx(10.0f, s);
        gm.cell_w = (avail_w - gm.gap_px * static_cast<float>(gm.cols - 1)) / static_cast<float>(gm.cols);
        gm.cell_h = DpToPx(std::clamp(preferred_thumb_px_ * 0.54f, 64.0f, 112.0f), s);
    } else {
        const float target_w = auto_cols_ ? DpToPx(150.0f, s) : DpToPx(preferred_thumb_px_, s);
        const int32_t min_cols = std::clamp<int32_t>(static_cast<int32_t>(avail_w / DpToPx(kThumbMaxPx, s)), 2, 12);
        const int32_t max_cols = std::clamp<int32_t>(static_cast<int32_t>(avail_w / DpToPx(kThumbMinPx, s)), min_cols, 24);
        gm.cols = std::clamp<int32_t>(static_cast<int32_t>(std::lround(avail_w / std::max(1.0f, target_w))), min_cols, max_cols);
        gm.gap_px = DpToPx(12.0f, s);
        gm.cell_w = (avail_w - gm.gap_px * static_cast<float>(gm.cols - 1)) / static_cast<float>(gm.cols);
        gm.cell_h = gm.cell_w;
    }

    gm.rows = (count > 0u) ? static_cast<int32_t>((count + static_cast<size_t>(gm.cols) - 1u) / static_cast<size_t>(gm.cols)) : 0;
    gm.content_h = gm.pad_px * 2.0f + ((gm.rows > 0) ? (static_cast<float>(gm.rows) * (gm.cell_h + gm.gap_px) - gm.gap_px) : 0.0f);

    // v6 GalleryOverlay bottom bar layout (32dp height):
    // Left: two 16dp pure-icon toggles (14dp gap) | Center: "auto" + 120dp slim slider + "+" | Right: 14dp close icon
    const float bar_cy = gm.bar_rect.CenterY();
    const float mode_hit = DpToPx(22.0f, s);
    const float mode_y = bar_cy - mode_hit * 0.5f;
    gm.grid_btn_rect = Rect{DpToPx(15.0f, s), mode_y, mode_hit, mode_hit};
    gm.detail_btn_rect = Rect{DpToPx(45.0f, s), mode_y, mode_hit, mode_hit};

    const float slider_w = DpToPx(120.0f, s);
    const float slider_h = DpToPx(20.0f, s);
    gm.slider_rect = Rect{std::floor(vp_w * 0.5f - slider_w * 0.5f + 0.5f), bar_cy - slider_h * 0.5f, slider_w, slider_h};

    const float auto_w = DpToPx(36.0f, s);
    const float auto_h = DpToPx(22.0f, s);
    gm.auto_rect = Rect{gm.slider_rect.x - auto_w - DpToPx(8.0f, s), bar_cy - auto_h * 0.5f, auto_w, auto_h};

    const float close_hit = DpToPx(22.0f, s);
    gm.close_rect = Rect{vp_w - DpToPx(16.0f, s) - close_hit, bar_cy - close_hit * 0.5f, close_hit, close_hit};
    return gm;
}

int32_t GalleryView::HitTestGridItem(float x_px, float y_px, const GridMetrics& gm, size_t count,
                                     bool& out_hit_checkbox) const noexcept {
    out_hit_checkbox = false;
    if (count == 0u || !gm.grid_rect.Contains(x_px, y_px) || x_px >= gm.scrollbar_rect.x) return -1;
    const float rel_x = x_px - gm.pad_px;
    const float rel_y = y_px - gm.pad_px + grid_scroll_y_;
    if (rel_x < 0.0f || rel_y < 0.0f) return -1;
    const float sx = gm.cell_w + gm.gap_px;
    const float sy = gm.cell_h + gm.gap_px;
    const int32_t col = static_cast<int32_t>(std::floor(rel_x / sx));
    const int32_t row = static_cast<int32_t>(std::floor(rel_y / sy));
    if (col < 0 || col >= gm.cols || row < 0) return -1;
    const float in_x = rel_x - static_cast<float>(col) * sx;
    const float in_y = rel_y - static_cast<float>(row) * sy;
    if (in_x > gm.cell_w || in_y > gm.cell_h) return -1;
    const size_t idx = static_cast<size_t>(row) * static_cast<size_t>(gm.cols) + static_cast<size_t>(col);
    if (idx >= count) return -1;
    // Top-left 26x26dp checkbox hit region inside cell.
    if (in_x <= gm.checkbox_hit_px && in_y <= gm.checkbox_hit_px) {
        out_hit_checkbox = true;
    }
    return static_cast<int32_t>(idx);
}

void GalleryView::EnsureSelectionVisibleGrid(const GridMetrics& gm, size_t count) noexcept {
    if (selected_index_ < 0 || static_cast<size_t>(selected_index_) >= count || gm.cols <= 0) return;
    grid_max_scroll_y_ = std::max(0.0f, gm.content_h - gm.grid_rect.h);
    const int32_t row = selected_index_ / gm.cols;
    const float top = gm.pad_px + static_cast<float>(row) * (gm.cell_h + gm.gap_px);
    const float bot = top + gm.cell_h;
    if (top < grid_scroll_y_) {
        grid_scroll_y_ = std::clamp(top - gm.pad_px * 0.5f, 0.0f, grid_max_scroll_y_);
    } else if (bot > grid_scroll_y_ + gm.grid_rect.h) {
        grid_scroll_y_ = std::clamp(bot - gm.grid_rect.h + gm.pad_px * 0.5f, 0.0f, grid_max_scroll_y_);
    }
}

GalleryAction GalleryView::OnPointerMove(float x_px, float y_px, uint64_t now_ms,
                                         float vp_w, float vp_h, float dpi,
                                         const GalleryDataSource& src) noexcept {
    GalleryAction act{};
    const float s = (dpi > 0.25f) ? dpi : 1.0f;

    if (mode_ == GalleryMode::Hidden) {
        if (!policy_.IsSuspended() && !src.items.empty()) {
            const float cx = vp_w * 0.5f;
            const float hw = DpToPx(kHotspotWidthDp * 0.5f, s);
            const float hh = DpToPx(std::max(5.0f, cfg_.trigger_area_height_dp), s);
            const bool in_hot = (y_px >= 0.0f && y_px <= hh && x_px >= cx - hw && x_px <= cx + hw);
            if (in_hot != hovering_hotspot_) {
                hovering_hotspot_ = in_hot;
                hotspot_enter_ms_ = in_hot ? now_ms : 0u;
                act.needs_redraw = true;
            }
            if (in_hot && cfg_.trigger_mode == 0) {
                Open(GalleryMode::Filmstrip, src.active_nav_index, now_ms);
                act.needs_redraw = true;
            }
        }
        return act;
    }

    if (mode_ == GalleryMode::Filmstrip) {
        const FilmMetrics fm = ComputeFilmMetrics(vp_w, vp_h, s, src);
        if (dragging_handle_) {
            if (y_px - handle_drag_start_y_ > DpToPx(48.0f, s)) {
                dragging_handle_ = false;
                Open(GalleryMode::FullGrid, selected_index_, now_ms);
            }
            act.consumed = true;
            act.needs_redraw = true;
            return act;
        }

        // 40dp expanded leave tolerance band below filmstrip edge with exit_delay_sec grace.
        const float leave_limit_y = fm.strip_h_px + DpToPx(kLeaveToleranceDp, s);
        if (!pinned_ && y_px > leave_limit_y) {
            if (filmstrip_leave_ms_ == 0u) {
                filmstrip_leave_ms_ = now_ms;
            }
            const uint64_t delay_ms = static_cast<uint64_t>(std::max(0.0f, cfg_.exit_delay_sec) * 1000.0f);
            if (delay_ms <= 50u || now_ms >= filmstrip_leave_ms_ + delay_ms) {
                Close(false);
                act.closed_overlay = true;
                act.needs_redraw = true;
            }
            return act;
        }
        filmstrip_leave_ms_ = 0u;

        const bool prev_pin = pin_hovered_;
        const bool prev_l = arrow_left_hovered_;
        const bool prev_r = arrow_right_hovered_;
        const bool prev_h = handle_hovered_;
        const int32_t prev_idx = hovered_index_;

        pin_hovered_ = fm.pin_rect.Contains(x_px, y_px);
        arrow_left_hovered_ = fm.left_arrow_rect.Contains(x_px, y_px);
        arrow_right_hovered_ = fm.right_arrow_rect.Contains(x_px, y_px);
        handle_hovered_ = fm.handle_rect.Contains(x_px, y_px);
        hovered_index_ = (!pin_hovered_ && !arrow_left_hovered_ && !arrow_right_hovered_)
                             ? HitTestFilmstripItem(x_px, y_px, fm, src.items.size())
                             : -1;

        act.consumed = fm.strip_rect.Contains(x_px, y_px) || handle_hovered_;
        act.needs_redraw = (pin_hovered_ != prev_pin) || (arrow_left_hovered_ != prev_l) ||
                           (arrow_right_hovered_ != prev_r) || (handle_hovered_ != prev_h) ||
                           (hovered_index_ != prev_idx);
        return act;
    }

    // FullGrid mode
    const GridMetrics gm = ComputeGridMetrics(vp_w, vp_h, s, src.items.size());
    act.consumed = true;
    if (slider_dragging_) {
        const float v01 = widgets::SliderValueFromX(gm.slider_rect, x_px);
        auto_cols_ = false;
        SetPreferredThumbSizePx(kThumbMinPx + v01 * (kThumbMaxPx - kThumbMinPx), now_ms);
        act.needs_redraw = true;
        return act;
    }
    if (scrollbar_dragging_) {
        grid_max_scroll_y_ = std::max(0.0f, gm.content_h - gm.grid_rect.h);
        const float ratio = (gm.scrollbar_rect.h > 1.0f)
                                ? std::clamp((y_px - gm.scrollbar_rect.y - scrollbar_drag_offset_y_) / gm.scrollbar_rect.h, 0.0f, 1.0f)
                                : 0.0f;
        grid_scroll_y_ = ratio * grid_max_scroll_y_;
        act.needs_redraw = true;
        return act;
    }

    const int32_t prev_seg = seg_hovered_;
    const bool prev_auto = auto_hovered_;
    const bool prev_sl = slider_hovered_;
    const bool prev_cl = close_hovered_;
    const bool prev_sb = scrollbar_hovered_;
    const int32_t prev_idx = hovered_index_;

    seg_hovered_ = gm.grid_btn_rect.Contains(x_px, y_px)
                       ? 0
                       : (gm.detail_btn_rect.Contains(x_px, y_px) ? 1 : -1);
    auto_hovered_ = gm.auto_rect.Contains(x_px, y_px);
    slider_hovered_ = gm.slider_rect.Contains(x_px, y_px);
    close_hovered_ = gm.close_rect.Contains(x_px, y_px);
    scrollbar_hovered_ = gm.scrollbar_rect.Contains(x_px, y_px);
    bool dummy_cb = false;
    hovered_index_ = HitTestGridItem(x_px, y_px, gm, src.items.size(), dummy_cb);

    act.needs_redraw = (seg_hovered_ != prev_seg) || (auto_hovered_ != prev_auto) ||
                       (slider_hovered_ != prev_sl) || (close_hovered_ != prev_cl) ||
                       (scrollbar_hovered_ != prev_sb) || (hovered_index_ != prev_idx);
    return act;
}

GalleryAction GalleryView::OnPointerDown(float x_px, float y_px, uint64_t now_ms,
                                         bool ctrl_down, bool shift_down, bool is_double_click,
                                         float vp_w, float vp_h, float dpi,
                                         const GalleryDataSource& src) noexcept {
    GalleryAction act{};
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    if (mode_ == GalleryMode::Hidden) {
        if (cfg_.trigger_mode == 2 && !policy_.IsSuspended() && !src.items.empty()) {
            const float cx = vp_w * 0.5f;
            const float hw = DpToPx(kHotspotWidthDp * 0.5f, s);
            const float hh = DpToPx(std::max(5.0f, cfg_.trigger_area_height_dp), s);
            if (y_px >= 0.0f && y_px <= hh && x_px >= cx - hw && x_px <= cx + hw) {
                Open(GalleryMode::Filmstrip, src.active_nav_index, now_ms);
                act.consumed = true;
                act.needs_redraw = true;
            }
        }
        return act;
    }

    if (mode_ == GalleryMode::Filmstrip) {
        const FilmMetrics fm = ComputeFilmMetrics(vp_w, vp_h, s, src);
        if (!fm.strip_rect.Contains(x_px, y_px) && !fm.handle_rect.Contains(x_px, y_px)) {
            return act;
        }
        act.consumed = true;
        act.needs_redraw = true;

        if (fm.pin_rect.Contains(x_px, y_px)) {
            SetPinned(!pinned_);
            pending_writeback_.pin_dirty = true;
            pending_writeback_.always_show_filmstrip = pinned_;
            return act;
        }
        if (fm.handle_rect.Contains(x_px, y_px)) {
            if (cfg_.expand_on_click_only) {
                Open(GalleryMode::FullGrid, selected_index_, now_ms);
            } else {
                dragging_handle_ = true;
                handle_drag_start_y_ = y_px;
            }
            return act;
        }
        if (fm.left_arrow_rect.Contains(x_px, y_px)) {
            film_scroll_x_ = std::max(0.0f, film_scroll_x_ - (fm.cell_px + fm.gap_px) * 3.0f);
            last_user_scroll_ms_ = now_ms;
            return act;
        }
        if (fm.right_arrow_rect.Contains(x_px, y_px)) {
            film_scroll_x_ = std::min(film_max_scroll_x_, film_scroll_x_ + (fm.cell_px + fm.gap_px) * 3.0f);
            last_user_scroll_ms_ = now_ms;
            return act;
        }
        const int32_t idx = HitTestFilmstripItem(x_px, y_px, fm, src.items.size());
        if (idx >= 0) {
            selected_index_ = idx;
            act.open_index = idx;
            if (!pinned_ && !cfg_.keep_visible_on_thumb_click) {
                Close(false);
                act.closed_overlay = true;
            }
        }
        return act;
    }

    // FullGrid mode
    const GridMetrics gm = ComputeGridMetrics(vp_w, vp_h, s, src.items.size());
    act.consumed = true;
    act.needs_redraw = true;

    if (gm.bar_rect.Contains(x_px, y_px)) {
        if (gm.grid_btn_rect.Contains(x_px, y_px)) {
            view_style_ = GalleryViewStyle::Grid;
            pending_writeback_.view_style_dirty = true;
            pending_writeback_.view_style = 0;
            return act;
        }
        if (gm.detail_btn_rect.Contains(x_px, y_px)) {
            view_style_ = GalleryViewStyle::Detail;
            pending_writeback_.view_style_dirty = true;
            pending_writeback_.view_style = 1;
            return act;
        }
        if (gm.auto_rect.Contains(x_px, y_px)) {
            auto_cols_ = !auto_cols_;
            pending_writeback_.thumb_size_dirty = true;
            pending_writeback_.thumb_size_px = auto_cols_ ? 0 : static_cast<int32_t>(std::lround(preferred_thumb_px_));
            return act;
        }
        if (gm.slider_rect.Contains(x_px, y_px)) {
            slider_dragging_ = true;
            auto_cols_ = false;
            const float v01 = widgets::SliderValueFromX(gm.slider_rect, x_px);
            SetPreferredThumbSizePx(kThumbMinPx + v01 * (kThumbMaxPx - kThumbMinPx), now_ms);
            return act;
        }
        if (gm.close_rect.Contains(x_px, y_px)) {
            if (pinned_) {
                Open(GalleryMode::Filmstrip, selected_index_, now_ms);
            } else {
                Close(true);
                act.closed_overlay = true;
            }
            return act;
        }
        return act;
    }

    if (gm.scrollbar_rect.Contains(x_px, y_px) && gm.content_h > gm.grid_rect.h) {
        scrollbar_dragging_ = true;
        scrollbar_drag_offset_y_ = 0.0f;
        return act;
    }

    bool hit_cb = false;
    const int32_t idx = HitTestGridItem(x_px, y_px, gm, src.items.size(), hit_cb);
    if (idx < 0) {
        // Clicking empty grid whitespace yields window dragging!
        act.allow_window_drag = true;
        return act;
    }

    selected_index_ = idx;
    if (hit_cb || ctrl_down || shift_down) {
        ToggleMultiSelect(static_cast<size_t>(idx), src.items.size(), shift_down);
    } else if (is_double_click) {
        act.open_index = idx;
        if (pinned_) {
            Open(GalleryMode::Filmstrip, idx, now_ms);
        } else {
            Close(true);
            act.closed_overlay = true;
        }
    } else {
        ClearMultiSelection();
        multi_anchor_ = idx;
    }
    return act;
}

GalleryAction GalleryView::OnPointerUp(float x_px, float y_px, uint64_t now_ms,
                                       float vp_w, float vp_h, float dpi,
                                       const GalleryDataSource& src) noexcept {
    GalleryAction act{};
    if (dragging_handle_) {
        dragging_handle_ = false;
        if (mode_ == GalleryMode::Filmstrip) {
            const float s = (dpi > 0.25f) ? dpi : 1.0f;
            const FilmMetrics fm = ComputeFilmMetrics(vp_w, vp_h, s, src);
            if (fm.handle_rect.Contains(x_px, y_px) || (y_px - handle_drag_start_y_) > DpToPx(12.0f, s)) {
                Open(GalleryMode::FullGrid, selected_index_, now_ms);
            }
        }
        act.consumed = true;
        act.needs_redraw = true;
    }
    if (slider_dragging_) {
        slider_dragging_ = false;
        slider_last_change_ms_ = now_ms;
        act.consumed = true;
        act.needs_redraw = true;
    }
    if (scrollbar_dragging_) {
        scrollbar_dragging_ = false;
        act.consumed = true;
        act.needs_redraw = true;
    }
    return act;
}

void GalleryView::Emit(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens,
                       float vp_w, float vp_h, const GalleryDataSource& src) noexcept {
    if (mode_ == GalleryMode::Filmstrip) {
        EmitFilmstrip(batcher, tokens, vp_w, vp_h, src);
    } else if (mode_ == GalleryMode::FullGrid) {
        EmitFullGrid(batcher, tokens, vp_w, vp_h, src);
    }
}

void GalleryView::EmitFullGrid(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens,
                               float vp_w, float vp_h, const GalleryDataSource& src) noexcept {
    const float s = (tokens.dpi_scale > 0.25f) ? tokens.dpi_scale : 1.0f;
    const size_t count = src.items.size();
    const GridMetrics gm = ComputeGridMetrics(vp_w, vp_h, s, count);
    grid_max_scroll_y_ = std::max(0.0f, gm.content_h - gm.grid_rect.h);
    grid_scroll_y_ = std::clamp(grid_scroll_y_, 0.0f, grid_max_scroll_y_);

    // Single full-viewport DockedEdgeBar backdrop (opacity driven by ConfigStore gallery_backdrop_opacity).
    widgets::DrawSurface(batcher, tokens, SurfaceVariant::DockedEdgeBar, Rect{0.0f, 0.0f, vp_w, vp_h}, 0.0f,
                         BackdropOpacityScale());

    if (count == 0u) {
        EmitEmptyState(batcher, tokens, gm.grid_rect);
    }
    if (count > 0u) {
        const float sy = gm.cell_h + gm.gap_px;
        const int32_t first_row = std::max<int32_t>(0, static_cast<int32_t>(std::floor((grid_scroll_y_ - gm.pad_px) / sy)));
        const int32_t last_row = std::min<int32_t>(gm.rows - 1, static_cast<int32_t>(std::floor((grid_scroll_y_ + gm.grid_rect.h) / sy)) + 1);
        const size_t first_idx = static_cast<size_t>(first_row) * static_cast<size_t>(gm.cols);
        const size_t last_idx = std::min(count - 1u, static_cast<size_t>(last_row + 1) * static_cast<size_t>(gm.cols) - 1u);
        const size_t center_idx = (first_idx + last_idx) / 2u;
        if (src.notify_visible_range) {
            src.notify_visible_range(src.user_ctx, first_idx, last_idx, center_idx, applied_thumb_tier_);
        }

        const float cell_r = DpToPx(6.0f, s);
        const float border_w = (s >= 1.5f) ? 3.0f : 2.0f;
        const float border_off = border_w * 0.5f;
        for (size_t i = first_idx; i <= last_idx; ++i) {
            const int32_t row = static_cast<int32_t>(i) / gm.cols;
            const int32_t col = static_cast<int32_t>(i) % gm.cols;
            Rect cell{
                gm.pad_px + static_cast<float>(col) * (gm.cell_w + gm.gap_px),
                gm.pad_px + static_cast<float>(row) * sy - grid_scroll_y_,
                gm.cell_w, gm.cell_h
            };
            if (cell.Bottom() < 0.0f || cell.y > gm.grid_rect.Bottom()) continue;

            const bool is_sel = (static_cast<int32_t>(i) == selected_index_);
            const bool is_hov = (static_cast<int32_t>(i) == hovered_index_);
            const bool is_msel = IsMultiSelected(i);

            if (view_style_ == GalleryViewStyle::Grid && (is_hov || is_sel)) {
                const float exp_px = is_hov ? std::min(cell.w * 0.04f, gm.gap_px * 0.42f)
                                            : std::min(cell.w * 0.015f, gm.gap_px * 0.15f);
                cell = Rect{std::floor(cell.x - exp_px + 0.5f), std::floor(cell.y - exp_px + 0.5f),
                            std::floor(cell.w + exp_px * 2.0f + 0.5f), std::floor(cell.h + exp_px * 2.0f + 0.5f)};
            }

            Rect thumb_rect = cell;
            if (view_style_ == GalleryViewStyle::Detail) {
                widgets::DrawSurface(batcher, tokens, SurfaceVariant::SubCard, cell, DpToPx(7.0f, s), 1.0f);
                const float th_sz = std::max(DpToPx(36.0f, s), cell.h - DpToPx(12.0f, s));
                thumb_rect = Rect{cell.x + DpToPx(6.0f, s), cell.y + DpToPx(6.0f, s), th_sz, th_sz};
            }

            GalleryThumbInfo th{};
            if (src.lookup_thumb && !src.items[i].is_cloud_placeholder) {
                th = src.lookup_thumb(src.user_ctx, i, applied_thumb_tier_);
            }
            if (th.tex_handle != qv::rhi::kInvalidTexture) {
                EmitThumbQuadAspectFill(batcher, th, thumb_rect, gm.grid_rect,
                                        view_style_ == GalleryViewStyle::Detail ? DpToPx(5.0f, s) : cell_r, 1.0f);
            } else if (view_style_ == GalleryViewStyle::Grid) {
                widgets::DrawSurface(batcher, tokens, SurfaceVariant::SubCard, thumb_rect, cell_r, 1.0f);
            }

            if (view_style_ == GalleryViewStyle::Detail) {
                EmitDetailCardText(batcher, tokens, cell, thumb_rect, src.items[i]);
            }

            if (is_sel || is_msel || is_hov) {
                qv::rhi::SdfPrimitive br{};
                const bool accent_on = (is_sel || is_msel);
                const Rect br_r = (accent_on && view_style_ == GalleryViewStyle::Grid)
                                      ? Rect{cell.x - border_off, cell.y - border_off,
                                             cell.w + border_off * 2.0f, cell.h + border_off * 2.0f}
                                      : cell;
                br_r.ToArray(br.rect);
                gm.grid_rect.ToBoundsArray(br.clip_rect);
                br.corner_radius = accent_on ? (cell_r + border_off) : cell_r;
                br.squircle_n = 2.0f;
                br.border_rgba8 = accent_on ? tokens.accent : tokens.border_strong;
                br.border_width = accent_on ? border_w : std::max(1.0f, DpToPx(1.0f, s));
                batcher.PushPrimitive(br);
            }

            if (is_hov || is_msel) {
                const Rect cb_r{cell.x + DpToPx(6.0f, s), cell.y + DpToPx(6.0f, s), DpToPx(16.0f, s), DpToPx(16.0f, s)};
                widgets::ToggleOpts cb{};
                cb.variant = widgets::ToggleVariant::Checkbox;
                cb.checked = is_msel;
                cb.hovered = is_hov;
                widgets::DrawToggle(batcher, tokens, cb_r, cb);
            }
        }
    }

    // Vertical ScrollBar
    if (gm.content_h > gm.grid_rect.h + 1.0f) {
        widgets::ScrollBarOpts sb{};
        sb.content_ratio = gm.grid_rect.h / gm.content_h;
        sb.scroll_pos_01 = (grid_max_scroll_y_ > 0.0f) ? (grid_scroll_y_ / grid_max_scroll_y_) : 0.0f;
        sb.vertical = true;
        sb.hovered = scrollbar_hovered_;
        sb.dragging = scrollbar_dragging_;
        widgets::DrawScrollBar(batcher, tokens, gm.scrollbar_rect, sb);
    }

    // Bottom bar (mode toggles, localized auto/selected labels, slim slider, close icon).
    EmitGridBottomBar(batcher, tokens, vp_w, gm);
}

} // namespace qv::ui
