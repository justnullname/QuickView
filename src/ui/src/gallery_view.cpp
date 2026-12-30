#include "qv_ui/gallery_view.h"
#include "qv_ui/info_panel.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cmath>

namespace qv::ui {

GalleryView::GridMetrics GalleryView::ComputeGridMetrics(float vp_w, float vp_h, float dpi,
                                                         size_t count) const noexcept {
    GridMetrics gm{};
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    gm.pad_px = DpToPx(24.0f, s);
    gm.bar_h = DpToPx(kBottomBarHeightDp, s);
    gm.checkbox_hit_px = DpToPx(26.0f, s);
    const float sb_w = DpToPx(12.0f, s);
    gm.grid_rect = Rect{0.0f, 0.0f, vp_w, vp_h};
    const bool has_msel = (MultiSelectedCount() > 0u);
    const float bar_w = std::min(std::max(DpToPx(180.0f, s), vp_w - DpToPx(32.0f, s)),
                                 DpToPx(has_msel ? 430.0f : 350.0f, s));
    const float bar_bottom_m = DpToPx(14.0f, s);
    gm.bar_rect = Rect{std::floor((vp_w - bar_w) * 0.5f + 0.5f),
                       std::max(0.0f, vp_h - gm.bar_h - bar_bottom_m),
                       bar_w, gm.bar_h};
    gm.scrollbar_rect = Rect{std::max(0.0f, vp_w - sb_w - DpToPx(2.0f, s)), DpToPx(6.0f, s),
                             sb_w, std::max(0.0f, gm.grid_rect.h - DpToPx(12.0f, s))};

    gm.avail_w_px = std::max(DpToPx(100.0f, s), vp_w - gm.pad_px * 2.0f - sb_w);
    if (view_style_ == GalleryViewStyle::Detail) {
        gm.cols = ComputeDetailColumnCount(gm.avail_w_px, s, cfg_.detail_columns_mask);
        gm.min_cols = 1;
        gm.max_cols = 4;
        gm.gap_px = DpToPx(10.0f, s);
        gm.cell_w = (gm.avail_w_px - gm.gap_px * static_cast<float>(gm.cols - 1)) / static_cast<float>(gm.cols);
        gm.cell_h = DpToPx(std::clamp(preferred_thumb_px_ * 0.54f, 70.0f, 112.0f), s);
    } else {
        gm.gap_px = DpToPx(12.0f, s);
        const float target_w = auto_cols_ ? DpToPx(kThumbAutoResetPx, s) : DpToPx(preferred_thumb_px_, s);
        gm.min_cols = std::clamp<int32_t>(
            static_cast<int32_t>(std::floor((gm.avail_w_px + gm.gap_px) / (DpToPx(kThumbMaxPx, s) + gm.gap_px))),
            2, 24);
        gm.max_cols = std::clamp<int32_t>(
            static_cast<int32_t>(std::floor((gm.avail_w_px + gm.gap_px) / (DpToPx(kThumbMinPx, s) + gm.gap_px))),
            gm.min_cols, 64);
        gm.cols = std::clamp<int32_t>(
            static_cast<int32_t>(std::lround((gm.avail_w_px + gm.gap_px) / std::max(1.0f, target_w + gm.gap_px))),
            gm.min_cols, gm.max_cols);
        gm.cell_w = (gm.avail_w_px - gm.gap_px * static_cast<float>(gm.cols - 1)) / static_cast<float>(gm.cols);
        gm.cell_h = gm.cell_w;
    }

    gm.rows = (count > 0u) ? static_cast<int32_t>((count + static_cast<size_t>(gm.cols) - 1u) / static_cast<size_t>(gm.cols)) : 0;
    gm.content_h = gm.pad_px * 2.0f + DpToPx(56.0f, s) +
                   ((gm.rows > 0) ? (static_cast<float>(gm.rows) * (gm.cell_h + gm.gap_px) - gm.gap_px) : 0.0f);

    const float bar_cy = gm.bar_rect.CenterY();
    const float mode_hit = DpToPx(22.0f, s);
    const float mode_y = bar_cy - mode_hit * 0.5f;
    gm.grid_btn_rect = Rect{gm.bar_rect.x + DpToPx(14.0f, s), mode_y, mode_hit, mode_hit};
    gm.detail_btn_rect = Rect{gm.bar_rect.x + DpToPx(42.0f, s), mode_y, mode_hit, mode_hit};

    const float close_hit = DpToPx(22.0f, s);
    gm.close_rect = Rect{gm.bar_rect.Right() - DpToPx(14.0f, s) - close_hit, bar_cy - close_hit * 0.5f, close_hit, close_hit};

    const float center_left = gm.detail_btn_rect.Right() + DpToPx(12.0f, s);
    const float center_right = gm.close_rect.x - DpToPx(12.0f, s) - (has_msel ? DpToPx(64.0f, s) : 0.0f);
    const float auto_w = DpToPx(36.0f, s);
    const float auto_h = DpToPx(22.0f, s);
    const float auto_gap = DpToPx(8.0f, s);
    const float plus_reserve = DpToPx(18.0f, s);
    const float slider_w = std::clamp(center_right - center_left - auto_w - auto_gap - plus_reserve,
                                      DpToPx(60.0f, s), DpToPx(120.0f, s));
    const float group_w = auto_w + auto_gap + slider_w + plus_reserve;
    const float group_x = std::floor((center_left + center_right - group_w) * 0.5f + 0.5f);
    const float slider_h = DpToPx(20.0f, s);
    gm.auto_rect = Rect{group_x, bar_cy - auto_h * 0.5f, auto_w, auto_h};
    gm.slider_rect = Rect{gm.auto_rect.Right() + auto_gap, bar_cy - slider_h * 0.5f, slider_w, slider_h};
    return gm;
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
    if (mode_ == GalleryMode::Hidden) {
        return UpdateHotspotOnMove(x_px, y_px, now_ms, vp_w, vp_h, dpi, src);
    }
    if (mode_ == GalleryMode::FullGrid) {
        return OnGridPointerMove(x_px, y_px, now_ms, vp_w, vp_h, dpi, src);
    }

    GalleryAction act{};
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    const FilmMetrics fm = ComputeFilmMetrics(vp_w, vp_h, s, src);

    if (resizing_filmstrip_) {
        const float dy_dp = (y_px - resize_start_y_) / s;
        cfg_.filmstrip_height_dp = std::clamp(resize_start_height_dp_ + dy_dp, 80.0f, 300.0f);
        pending_writeback_.filmstrip_height_dirty = true;
        pending_writeback_.filmstrip_height_dp = cfg_.filmstrip_height_dp;
        act.consumed = true;
        act.needs_redraw = true;
        act.cursor = qv::core::CursorShape::SizeNS;
        return act;
    }

    if (dragging_handle_) {
        if (y_px - handle_drag_start_y_ > DpToPx(48.0f, s)) {
            dragging_handle_ = false;
            Open(GalleryMode::FullGrid, selected_index_, now_ms);
        }
        act.consumed = true;
        act.needs_redraw = true;
        return act;
    }

    if (body_drag_pending_ || body_dragging_h_ || body_dragging_v_) {
        const float dx = x_px - body_drag_start_x_;
        const float dy = y_px - body_drag_start_y_;
        const float lock_px = DpToPx(8.0f, s);
        if (body_drag_pending_ && (std::fabs(dx) > lock_px || std::fabs(dy) > lock_px)) {
            body_drag_pending_ = false;
            body_drag_moved_ = true;
            if (std::fabs(dy) > std::fabs(dx) && dy > 0.0f) {
                body_dragging_v_ = true;
            } else {
                body_dragging_h_ = true;
            }
        }
        if (body_dragging_v_ && dy > 50.0f) {
            CancelDrag();
            Open(GalleryMode::FullGrid, selected_index_, now_ms);
            act.consumed = true;
            act.needs_redraw = true;
            return act;
        }
        if (body_dragging_h_) {
            const float step_x = x_px - body_drag_last_x_;
            film_scroll_x_ = std::clamp(film_scroll_x_ - step_x, 0.0f, film_max_scroll_x_);
            if (now_ms > body_drag_last_ms_) {
                const float dt = static_cast<float>(now_ms - body_drag_last_ms_) * 0.001f;
                if (dt > 0.001f) {
                    const float inst_v = -step_x / dt;
                    film_velocity_x_ = film_velocity_x_ * 0.5f + inst_v * 0.5f;
                }
            }
            body_drag_last_x_ = x_px;
            body_drag_last_ms_ = now_ms;
            last_user_scroll_ms_ = now_ms;
            recenter_pending_ = true;
        }
        act.consumed = true;
        act.needs_redraw = true;
        return act;
    }

    // 40dp expanded leave tolerance band below filmstrip edge with exit_delay_sec grace.
    const float leave_limit_y = fm.strip_rect.Bottom() + DpToPx(kLeaveToleranceDp, s);
    if (!pinned_ && y_px > leave_limit_y) {
        expand_hover_enter_ms_ = 0u;
        if (filmstrip_leave_ms_ == 0u) filmstrip_leave_ms_ = now_ms;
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
    const bool prev_br = border_resize_hovered_;
    const int32_t prev_idx = hovered_index_;

    pin_hovered_ = fm.pin_rect.Contains(x_px, y_px);
    arrow_left_hovered_ = (film_scroll_x_ > 1.0f) && fm.left_arrow_rect.Contains(x_px, y_px);
    arrow_right_hovered_ = (film_scroll_x_ < film_max_scroll_x_ - 1.0f) && fm.right_arrow_rect.Contains(x_px, y_px);
    handle_hovered_ = fm.handle_rect.Contains(x_px, y_px);
    const float resize_tol = DpToPx(kResizeBorderHitDp, s);
    border_resize_hovered_ = !handle_hovered_ &&
                             x_px >= fm.strip_rect.x && x_px <= fm.strip_rect.Right() &&
                             std::fabs(y_px - fm.strip_rect.Bottom()) <= resize_tol;
    hovered_index_ = (!pin_hovered_ && !arrow_left_hovered_ && !arrow_right_hovered_ && !handle_hovered_ && !border_resize_hovered_)
                         ? HitTestFilmstripItem(x_px, y_px, fm, src.items.size())
                         : -1;
    if (hovered_index_ >= 0) {
        const float stride = fm.cell_px + fm.gap_px;
        last_hovered_item_rect_ = Rect{fm.side_margin_px + static_cast<float>(hovered_index_) * stride - film_scroll_x_,
                                       fm.cell_y_px, fm.cell_px, fm.cell_px};
    } else {
        last_hovered_item_rect_ = Rect{};
    }

    if (handle_hovered_ && !cfg_.expand_on_click_only && cfg_.trigger_mode != 3) {
        if (expand_hover_enter_ms_ == 0u) expand_hover_enter_ms_ = now_ms;
    } else {
        expand_hover_enter_ms_ = 0u;
    }

    if (border_resize_hovered_) {
        act.cursor = qv::core::CursorShape::SizeNS;
    } else if (pin_hovered_ || arrow_left_hovered_ || arrow_right_hovered_ || handle_hovered_) {
        act.cursor = qv::core::CursorShape::Hand;
    }

    act.consumed = fm.strip_rect.Contains(x_px, y_px) || handle_hovered_ || border_resize_hovered_;
    act.needs_redraw = (pin_hovered_ != prev_pin) || (arrow_left_hovered_ != prev_l) ||
                       (arrow_right_hovered_ != prev_r) || (handle_hovered_ != prev_h) ||
                       (border_resize_hovered_ != prev_br) || (hovered_index_ != prev_idx);
    return act;
}

GalleryAction GalleryView::OnPointerDown(float x_px, float y_px, uint64_t now_ms,
                                         bool ctrl_down, bool shift_down, bool is_double_click,
                                         float vp_w, float vp_h, float dpi,
                                         const GalleryDataSource& src) noexcept {
    if (mode_ == GalleryMode::Hidden) {
        return TryClickHotspot(x_px, y_px, now_ms, vp_w, vp_h, dpi, src);
    }
    if (mode_ == GalleryMode::FullGrid) {
        return OnGridPointerDown(x_px, y_px, now_ms, ctrl_down, shift_down, is_double_click,
                                 vp_w, vp_h, dpi, src);
    }

    GalleryAction act{};
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    const FilmMetrics fm = ComputeFilmMetrics(vp_w, vp_h, s, src);
    const float resize_tol = DpToPx(kResizeBorderHitDp, s);
    const bool on_handle = fm.handle_rect.Contains(x_px, y_px);
    const bool on_resize_border = !on_handle &&
                                  x_px >= fm.strip_rect.x && x_px <= fm.strip_rect.Right() &&
                                  std::fabs(y_px - fm.strip_rect.Bottom()) <= resize_tol;
    if (!fm.strip_rect.Contains(x_px, y_px) && !on_handle && !on_resize_border) {
        return act;
    }
    act.consumed = true;
    act.needs_redraw = true;

    if (on_handle) {
        expand_hover_enter_ms_ = 0u;
        Open(GalleryMode::FullGrid, selected_index_, now_ms);
        return act;
    }
    if (on_resize_border) {
        resizing_filmstrip_ = true;
        resize_start_y_ = y_px;
        resize_start_height_dp_ = cfg_.filmstrip_height_dp;
        act.cursor = qv::core::CursorShape::SizeNS;
        return act;
    }
    if (fm.pin_rect.Contains(x_px, y_px)) {
        SetPinned(!pinned_);
        pending_writeback_.pin_dirty = true;
        pending_writeback_.always_show_filmstrip = pinned_;
        return act;
    }
    if (film_scroll_x_ > 1.0f && fm.left_arrow_rect.Contains(x_px, y_px)) {
        film_scroll_x_ = std::max(0.0f, film_scroll_x_ - (fm.cell_px + fm.gap_px) * 3.0f);
        film_velocity_x_ = 0.0f;
        last_user_scroll_ms_ = now_ms;
        recenter_pending_ = true;
        return act;
    }
    if (film_scroll_x_ < film_max_scroll_x_ - 1.0f && fm.right_arrow_rect.Contains(x_px, y_px)) {
        film_scroll_x_ = std::min(film_max_scroll_x_, film_scroll_x_ + (fm.cell_px + fm.gap_px) * 3.0f);
        film_velocity_x_ = 0.0f;
        last_user_scroll_ms_ = now_ms;
        recenter_pending_ = true;
        return act;
    }

    film_velocity_x_ = 0.0f;
    body_drag_pending_ = true;
    body_drag_moved_ = false;
    body_drag_start_x_ = x_px;
    body_drag_start_y_ = y_px;
    body_drag_last_x_ = x_px;
    body_drag_last_ms_ = now_ms;
    body_drag_down_idx_ = HitTestFilmstripItem(x_px, y_px, fm, src.items.size());
    return act;
}

GalleryAction GalleryView::OnPointerUp(float x_px, float y_px, uint64_t now_ms,
                                       float vp_w, float vp_h, float dpi,
                                       const GalleryDataSource& src) noexcept {
    if (mode_ == GalleryMode::FullGrid) {
        return OnGridPointerUp(x_px, y_px, now_ms);
    }
    GalleryAction act{};
    if (resizing_filmstrip_) {
        resizing_filmstrip_ = false;
        act.consumed = true;
        act.needs_redraw = true;
    }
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
    if (body_drag_pending_ || body_dragging_h_ || body_dragging_v_) {
        const bool was_click = !body_drag_moved_;
        const bool was_h = body_dragging_h_;
        const int32_t down_idx = body_drag_down_idx_;
        body_drag_pending_ = false;
        body_dragging_h_ = false;
        body_dragging_v_ = false;
        body_drag_moved_ = false;
        body_drag_down_idx_ = -1;
        if (was_click && down_idx >= 0) {
            selected_index_ = down_idx;
            act.open_index = down_idx;
            if (!pinned_ && !cfg_.keep_visible_on_thumb_click) {
                Close(false);
                act.closed_overlay = true;
            }
        } else if (was_h && std::fabs(film_velocity_x_) > 15.0f) {
            film_last_inertia_ms_ = now_ms;
        }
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
    } else if (IsTopHotspotVisualVisible()) {
        EmitTopHotspot(batcher, tokens, vp_w, vp_h);
    }
}

void GalleryView::EmitFullGrid(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens,
                               float vp_w, float vp_h, const GalleryDataSource& src) noexcept {
    const float s = (tokens.dpi_scale > 0.25f) ? tokens.dpi_scale : 1.0f;
    const size_t count = src.items.size();
    const GridMetrics gm = ComputeGridMetrics(vp_w, vp_h, s, count);
    grid_max_scroll_y_ = std::max(0.0f, gm.content_h - gm.grid_rect.h);
    grid_scroll_y_ = std::clamp(grid_scroll_y_, 0.0f, grid_max_scroll_y_);

    widgets::DrawSurface(batcher, tokens, SurfaceVariant::AmbientCloud, Rect{0.0f, 0.0f, vp_w, vp_h}, 0.0f,
                         BackdropOpacityScale());

    if (count == 0u) EmitEmptyState(batcher, tokens, gm.grid_rect);
    if (count > 0u) {
        const float sy = gm.cell_h + gm.gap_px;
        const int32_t first_row = std::max<int32_t>(0, static_cast<int32_t>(std::floor((grid_scroll_y_ - gm.pad_px) / sy)));
        const int32_t last_row = std::min<int32_t>(gm.rows - 1, static_cast<int32_t>(std::floor((grid_scroll_y_ + gm.grid_rect.h) / sy)) + 1);
        const size_t first_idx = static_cast<size_t>(first_row) * static_cast<size_t>(gm.cols);
        const size_t last_idx = std::min(count - 1u, static_cast<size_t>(last_row + 1) * static_cast<size_t>(gm.cols) - 1u);
        if (src.notify_visible_range) {
            src.notify_visible_range(src.user_ctx, first_idx, last_idx, (first_idx + last_idx) / 2u, applied_thumb_tier_);
        }

        const bool any_msel = (MultiSelectedCount() > 0u);
        const float cell_r = DpToPx(6.0f, s);
        const float border_w = (s >= 1.5f) ? 3.0f : 2.0f;
        const float border_off = border_w * 0.5f;

        auto draw_card = [&](size_t i) {
            Rect cell = ComputeGridCellRect(gm, i);
            if (cell.Bottom() < 0.0f || cell.y > gm.grid_rect.Bottom()) return;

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
                thumb_rect = ComputeDetailThumbRect(cell, s);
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
                EmitDetailCardText(batcher, tokens, cell, thumb_rect, src.items[i], src.local_utc_offset_minutes);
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

            if (is_hov || is_msel || any_msel || view_style_ == GalleryViewStyle::Detail) {
                const float cb_y = (view_style_ == GalleryViewStyle::Detail)
                                       ? (cell.CenterY() - DpToPx(8.0f, s))
                                       : (cell.y + DpToPx(6.0f, s));
                const Rect cb_r{cell.x + DpToPx(6.0f, s), cb_y, DpToPx(16.0f, s), DpToPx(16.0f, s)};
                widgets::ToggleOpts cb{};
                cb.variant = widgets::ToggleVariant::Checkbox;
                cb.checked = is_msel;
                cb.hovered = is_hov;
                widgets::DrawToggle(batcher, tokens, cb_r, cb);
            }

            // Lightweight hover preview button (bottom-right 24x24dp, zero glass-on-glass).
            if (is_hov) {
                const Rect pr = ComputeCardPreviewBtnRect(cell, s);
                qv::rhi::SdfPrimitive pb{};
                pr.ToArray(pb.rect);
                gm.grid_rect.ToBoundsArray(pb.clip_rect);
                pb.corner_radius = DpToPx(6.0f, s);
                pb.fill_rgba8 = preview_btn_hovered_ ? tokens.accent : ScaleColorAlpha(tokens.bg_hover, 0.90f);
                batcher.PushPrimitive(pb);
                const float ic_sz = DpToPx(14.0f, s);
                const Rect ir = CenterIn(pr, ic_sz, ic_sz);
                (void)batcher.PushVectorIcon("gallery.preview", ir.x, ir.y, ic_sz,
                                             preview_btn_hovered_ ? tokens.accent_fg : tokens.fg_normal);
            }
        };

        // 3 Z-order passes: normal -> selected -> hovered so focus/hover rings never clip behind neighbors.
        for (int pass = 0; pass < 3; ++pass) {
            for (size_t i = first_idx; i <= last_idx; ++i) {
                const bool is_hov = (static_cast<int32_t>(i) == hovered_index_);
                const bool is_sel = (static_cast<int32_t>(i) == selected_index_) || IsMultiSelected(i);
                const int p = is_hov ? 2 : (is_sel ? 1 : 0);
                if (p == pass) draw_card(i);
            }
        }
    }

    if (gm.content_h > gm.grid_rect.h + 1.0f) {
        widgets::ScrollBarOpts sb{};
        sb.content_ratio = gm.grid_rect.h / gm.content_h;
        sb.scroll_pos_01 = (grid_max_scroll_y_ > 0.0f) ? (grid_scroll_y_ / grid_max_scroll_y_) : 0.0f;
        sb.vertical = true;
        sb.hovered = scrollbar_hovered_;
        sb.dragging = scrollbar_dragging_;
        widgets::DrawScrollBar(batcher, tokens, gm.scrollbar_rect, sb);
    }
    EmitGridBottomBar(batcher, tokens, vp_w, gm);
}

} // namespace qv::ui
