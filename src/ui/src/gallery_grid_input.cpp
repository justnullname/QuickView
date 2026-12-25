#include "qv_ui/gallery_view.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cmath>

namespace qv::ui {

Rect GalleryView::ComputeGridCellRect(const GridMetrics& gm, size_t idx) const noexcept {
    if (gm.cols <= 0) return {};
    const int32_t row = static_cast<int32_t>(idx) / gm.cols;
    const int32_t col = static_cast<int32_t>(idx) % gm.cols;
    const float sy = gm.cell_h + gm.gap_px;
    return Rect{
        gm.pad_px + static_cast<float>(col) * (gm.cell_w + gm.gap_px),
        gm.pad_px + static_cast<float>(row) * sy - grid_scroll_y_,
        gm.cell_w,
        gm.cell_h
    };
}

Rect GalleryView::ComputeDetailThumbRect(const Rect& cell, float dpi) const noexcept {
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    const float cb_zone = DpToPx(26.0f, s);
    const float pad = DpToPx(6.0f, s);
    const float side = std::max(DpToPx(24.0f, s), cell.h - pad * 2.0f);
    return Rect{std::floor(cell.x + cb_zone + DpToPx(2.0f, s) + 0.5f),
                std::floor(cell.y + pad + 0.5f),
                std::floor(side + 0.5f),
                std::floor(side + 0.5f)};
}

Rect GalleryView::ComputeCardPreviewBtnRect(const Rect& cell, float dpi) const noexcept {
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    const float btn_sz = DpToPx(24.0f, s);
    const float margin = DpToPx(6.0f, s);
    return Rect{cell.Right() - margin - btn_sz,
                cell.Bottom() - margin - btn_sz,
                btn_sz,
                btn_sz};
}

int32_t GalleryView::HitTestGridItem(float x_px, float y_px, const GridMetrics& gm, size_t count,
                                     float dpi, bool& out_hit_checkbox, bool& out_hit_preview,
                                     bool& out_hit_detail_thumb) const noexcept {
    out_hit_checkbox = false;
    out_hit_preview = false;
    out_hit_detail_thumb = false;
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

    const Rect cell = ComputeGridCellRect(gm, idx);
    const Rect prev_r = ComputeCardPreviewBtnRect(cell, dpi);
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    const Rect prev_hit{prev_r.x - DpToPx(4.0f, s), prev_r.y - DpToPx(4.0f, s),
                        cell.Right() - (prev_r.x - DpToPx(4.0f, s)),
                        cell.Bottom() - (prev_r.y - DpToPx(4.0f, s))};

    if (view_style_ == GalleryViewStyle::Detail) {
        if (in_x <= gm.checkbox_hit_px) {
            out_hit_checkbox = true;
        }
        if (prev_hit.Contains(x_px, y_px)) {
            out_hit_preview = true;
        } else if (ComputeDetailThumbRect(cell, dpi).Contains(x_px, y_px)) {
            out_hit_detail_thumb = true;
        }
    } else {
        // Top-left 26x26dp checkbox hit region scaled by DPI.
        if (in_x <= gm.checkbox_hit_px && in_y <= gm.checkbox_hit_px) {
            out_hit_checkbox = true;
        }
        if (static_cast<int32_t>(idx) == hovered_index_ && prev_hit.Contains(x_px, y_px)) {
            out_hit_preview = true;
        }
    }
    return static_cast<int32_t>(idx);
}

float GalleryView::SnapGridSliderThumbPx(const GridMetrics& gm, float x_px) const noexcept {
    const float v01 = widgets::SliderValueFromX(gm.slider_rect, x_px);
    if (gm.max_cols > gm.min_cols && gm.avail_w_px > 1.0f) {
        const float span = static_cast<float>(gm.max_cols - gm.min_cols);
        const int32_t cols = gm.max_cols - static_cast<int32_t>(std::lround(v01 * span));
        const int32_t clamped_cols = std::clamp(cols, gm.min_cols, gm.max_cols);
        const float col_w = gm.avail_w_px / static_cast<float>(clamped_cols);
        return std::clamp(col_w, kThumbMinPx, kThumbMaxPx);
    }
    return kThumbMinPx + v01 * (kThumbMaxPx - kThumbMinPx);
}

GalleryAction GalleryView::OnGridPointerMove(float x_px, float y_px, uint64_t now_ms,
                                             float vp_w, float vp_h, float dpi,
                                             const GalleryDataSource& src) noexcept {
    GalleryAction act{};
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    const GridMetrics gm = ComputeGridMetrics(vp_w, vp_h, s, src.items.size());
    act.consumed = true;

    if (slider_dragging_) {
        auto_cols_ = false;
        SetPreferredThumbSizePx(SnapGridSliderThumbPx(gm, x_px), now_ms);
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
    const bool prev_pb = preview_btn_hovered_;

    seg_hovered_ = gm.grid_btn_rect.Contains(x_px, y_px)
                       ? 0
                       : (gm.detail_btn_rect.Contains(x_px, y_px) ? 1 : -1);
    auto_hovered_ = gm.auto_rect.Contains(x_px, y_px);
    slider_hovered_ = gm.slider_rect.Contains(x_px, y_px);
    close_hovered_ = gm.close_rect.Contains(x_px, y_px);
    scrollbar_hovered_ = gm.scrollbar_rect.Contains(x_px, y_px);

    bool dummy_cb = false;
    bool hit_prev = false;
    bool dummy_dt = false;
    hovered_index_ = HitTestGridItem(x_px, y_px, gm, src.items.size(), s, dummy_cb, hit_prev, dummy_dt);
    preview_btn_hovered_ = (hovered_index_ >= 0) && hit_prev;

    if (hovered_index_ >= 0) {
        last_hovered_item_rect_ = ComputeGridCellRect(gm, static_cast<size_t>(hovered_index_));
    } else {
        last_hovered_item_rect_ = Rect{};
    }

    if (seg_hovered_ >= 0 || auto_hovered_ || close_hovered_ || preview_btn_hovered_) {
        act.cursor = qv::core::CursorShape::Hand;
    }

    act.needs_redraw = (seg_hovered_ != prev_seg) || (auto_hovered_ != prev_auto) ||
                       (slider_hovered_ != prev_sl) || (close_hovered_ != prev_cl) ||
                       (scrollbar_hovered_ != prev_sb) || (hovered_index_ != prev_idx) ||
                       (preview_btn_hovered_ != prev_pb);
    return act;
}

GalleryAction GalleryView::OnGridPointerDown(float x_px, float y_px, uint64_t now_ms,
                                             bool ctrl_down, bool shift_down, bool is_double_click,
                                             float vp_w, float vp_h, float dpi,
                                             const GalleryDataSource& src) noexcept {
    GalleryAction act{};
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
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
            if (auto_cols_) {
                auto_cols_ = false;
                pending_writeback_.thumb_size_dirty = true;
                pending_writeback_.thumb_size_px = static_cast<int32_t>(std::lround(preferred_thumb_px_));
            } else {
                auto_cols_ = true;
                preferred_thumb_px_ = kThumbAutoResetPx;
                applied_thumb_tier_ = kThumbTierSmall;
                slider_tier_dirty_ = false;
                pending_writeback_.thumb_size_dirty = true;
                pending_writeback_.thumb_size_px = 0;
            }
            return act;
        }
        if (gm.slider_rect.Contains(x_px, y_px)) {
            slider_dragging_ = true;
            auto_cols_ = false;
            SetPreferredThumbSizePx(SnapGridSliderThumbPx(gm, x_px), now_ms);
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
        // Empty bottom bar space yields borderless window dragging!
        act.allow_window_drag = true;
        return act;
    }

    if (gm.scrollbar_rect.Contains(x_px, y_px) && gm.content_h > gm.grid_rect.h) {
        scrollbar_dragging_ = true;
        scrollbar_drag_offset_y_ = 0.0f;
        return act;
    }

    bool hit_cb = false;
    bool hit_preview = false;
    bool hit_detail_thumb = false;
    const int32_t idx = HitTestGridItem(x_px, y_px, gm, src.items.size(), s,
                                        hit_cb, hit_preview, hit_detail_thumb);
    if (idx < 0) {
        // Clicking empty grid whitespace yields borderless window dragging!
        act.allow_window_drag = true;
        return act;
    }

    selected_index_ = idx;
    const size_t uidx = static_cast<size_t>(idx);
    auto open_item = [&]() noexcept {
        act.open_index = idx;
        if (pinned_) {
            Open(GalleryMode::Filmstrip, idx, now_ms);
        } else {
            Close(true);
            act.closed_overlay = true;
        }
    };

    // Hover preview button opens immediately without clearing multi-selection.
    if (hit_preview) {
        open_item();
        return act;
    }

    if (view_style_ == GalleryViewStyle::Detail) {
        if (hit_detail_thumb && !hit_cb && !ctrl_down && !shift_down) {
            open_item();
            return act;
        }
        // In Detail mode, clicking row body or checkbox toggles multi-select.
        if (is_double_click && last_toggled_idx_ == idx &&
            now_ms >= last_toggled_ms_ && (now_ms - last_toggled_ms_) <= dblclick_window_ms_) {
            if (uidx < multi_selected_.size()) {
                multi_selected_[uidx] = last_toggled_prev_state_;
            }
            last_toggled_idx_ = -1;
            open_item();
            return act;
        }
        const uint8_t prev = IsMultiSelected(uidx) ? 1u : 0u;
        ToggleMultiSelect(uidx, src.items.size(), shift_down);
        last_toggled_idx_ = idx;
        last_toggled_prev_state_ = prev;
        last_toggled_ms_ = now_ms;
        return act;
    }

    // Grid mode:
    if (hit_cb || ctrl_down || shift_down) {
        ToggleMultiSelect(uidx, src.items.size(), shift_down);
        return act;
    }

    // Pending double-click revert must run before MultiSelectedCount()==0 check
    // (unchecking the sole selected item temporarily drops count to 0 on click 1).
    if (is_double_click && last_toggled_idx_ == idx &&
        now_ms >= last_toggled_ms_ && (now_ms - last_toggled_ms_) <= dblclick_window_ms_) {
        if (uidx < multi_selected_.size()) {
            multi_selected_[uidx] = last_toggled_prev_state_;
        }
        last_toggled_idx_ = -1;
        open_item();
        return act;
    }

    if (MultiSelectedCount() == 0u) {
        // Single-click card body opens immediately when not in multi-select mode.
        open_item();
        return act;
    }

    // Active multi-select mode: body click toggles and records state for potential double-click revert.
    const uint8_t prev = IsMultiSelected(uidx) ? 1u : 0u;
    ToggleMultiSelect(uidx, src.items.size(), false);
    last_toggled_idx_ = idx;
    last_toggled_prev_state_ = prev;
    last_toggled_ms_ = now_ms;
    return act;
}

GalleryAction GalleryView::OnGridPointerUp(float, float, uint64_t now_ms) noexcept {
    GalleryAction act{};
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

} // namespace qv::ui
