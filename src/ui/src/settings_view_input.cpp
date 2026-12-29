#include "qv_ui/settings_view.h"
#include "qv_core/input_arbiter.h"
#include "qv_core/str_util.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace qv::ui {

namespace {

constexpr uint32_t kVkTab = 0x09u;
constexpr uint32_t kVkReturn = 0x0Du;
constexpr uint32_t kVkEscape = 0x1Bu;
constexpr uint32_t kVkPageUp = 0x21u;
constexpr uint32_t kVkPageDown = 0x22u;
constexpr uint32_t kVkEnd = 0x23u;
constexpr uint32_t kVkHome = 0x24u;
constexpr uint32_t kVkUp = 0x26u;
constexpr uint32_t kVkDown = 0x28u;

bool IsSwatchKind(SettingControlKind k) noexcept {
    return k == SettingControlKind::AccentSwatches ||
           k == SettingControlKind::GlassTintSwatches ||
           k == SettingControlKind::CanvasBgSwatches;
}

std::span<const AccentSwatch> SwatchesForKind(SettingControlKind k) noexcept {
    if (k == SettingControlKind::GlassTintSwatches) return GetGlassTintSwatches();
    if (k == SettingControlKind::CanvasBgSwatches) return GetCanvasBgSwatches();
    return GetAccentSwatches();
}

int32_t HitTestSwatchRow(float x, float y, float dpi, const Rect& ctrl_rect,
                         std::span<const AccentSwatch> sws) noexcept {
    if (sws.empty()) return -1;
    const float sw_d = DpToPx(20.0f, dpi), gap = DpToPx(6.0f, dpi);
    float sx = ctrl_rect.Right() - (static_cast<float>(sws.size()) * sw_d +
                                    static_cast<float>(sws.size() - 1u) * gap);
    for (size_t k = 0; k < sws.size(); ++k) {
        if (Rect{sx, ctrl_rect.CenterY() - sw_d * 0.5f, sw_d, sw_d}.Contains(x, y)) {
            return static_cast<int32_t>(k);
        }
        sx += sw_d + gap;
    }
    return -1;
}

} // namespace

void SettingsView::CancelInlineEdit() noexcept {
    inline_edit_idx_ = -1;
    inline_num_field_.SetFocused(false);
    inline_num_field_.Clear();
}

void SettingsView::BeginInlineNumericEdit(int32_t schema_idx, const qv::core::AppConfig& cfg) noexcept {
    const auto schema = GetSettingsSchema();
    if (schema_idx < 0 || static_cast<size_t>(schema_idx) >= schema.size()) return;
    const auto& d = schema[static_cast<size_t>(schema_idx)];
    if (!d.get_float) return;
    char buf[32]{};
    const float v = d.get_float(cfg);
    if (d.is_int_slider || d.decimals == 0u) std::snprintf(buf, sizeof(buf), "%.0f", static_cast<double>(v));
    else if (d.decimals == 1u) std::snprintf(buf, sizeof(buf), "%.1f", static_cast<double>(v));
    else std::snprintf(buf, sizeof(buf), "%.2f", static_cast<double>(v));
    inline_edit_idx_ = schema_idx;
    inline_num_field_.SetNumericOnly(true);
    inline_num_field_.SetText(buf);
    inline_num_field_.SetFocused(true);
    inline_num_field_.SelectAll();
}

void SettingsView::CommitInlineEdit(qv::core::AppConfig& cfg, SettingsActionResult& out) noexcept {
    if (inline_edit_idx_ < 0) return;
    const auto schema = GetSettingsSchema();
    if (static_cast<size_t>(inline_edit_idx_) < schema.size()) {
        const auto& d = schema[static_cast<size_t>(inline_edit_idx_)];
        if (auto parsed = qv::core::ParseFloat(inline_num_field_.Text()); parsed && d.set_float) {
            float v = std::clamp(*parsed, d.min_val, d.max_val);
            if (d.is_int_slider) v = std::round(v);
            d.set_float(cfg, v);
            out.config_changed = true;
            out.dirty_domain_mask |= d.domain_mask;
        }
    }
    CancelInlineEdit();
    out.focus_changed = true;
    out.needs_redraw = true;
}

void SettingsView::ApplySliderNormalized(int32_t schema_idx, float value_01,
                                         qv::core::AppConfig& cfg, SettingsActionResult& out) noexcept {
    const auto schema = GetSettingsSchema();
    if (schema_idx < 0 || static_cast<size_t>(schema_idx) >= schema.size()) return;
    const auto& d = schema[static_cast<size_t>(schema_idx)];
    if (!d.set_float) return;
    const float raw = d.min_val + std::clamp(value_01, 0.0f, 1.0f) * (d.max_val - d.min_val);
    float snapped = raw;
    if (d.step_val > 0.0f) {
        snapped = d.min_val + std::round((raw - d.min_val) / d.step_val) * d.step_val;
    }
    snapped = std::clamp(snapped, d.min_val, d.max_val);
    if (d.is_int_slider) snapped = std::round(snapped);
    const float prev = d.get_float ? d.get_float(cfg) : snapped - 1.0f;
    if (std::fabs(snapped - prev) > 0.0005f) {
        d.set_float(cfg, snapped);
        out.config_changed = true;
        out.dirty_domain_mask |= d.domain_mask;
        out.needs_redraw = true;
    }
}

void SettingsView::StepSlider(int32_t schema_idx, float dir,
                              qv::core::AppConfig& cfg, SettingsActionResult& out) noexcept {
    const auto schema = GetSettingsSchema();
    if (schema_idx < 0 || static_cast<size_t>(schema_idx) >= schema.size()) return;
    const auto& d = schema[static_cast<size_t>(schema_idx)];
    if (!d.get_float || !d.set_float) return;
    float next = std::clamp(d.get_float(cfg) + dir * std::max(0.01f, d.step_val), d.min_val, d.max_val);
    if (d.is_int_slider) next = std::round(next);
    d.set_float(cfg, next);
    out.config_changed = true;
    out.dirty_domain_mask |= d.domain_mask;
    out.needs_redraw = true;
}

SettingsActionResult SettingsView::OnPointerMove(float x, float y, float vp_w, float vp_h,
                                                 const UiTokens& tok, qv::core::AppConfig& cfg) noexcept {
    SettingsActionResult out{};
    if (!open_) return out;
    out.consumed = true;
    if (rows_.empty()) (void)ComputeLayout(vp_w, vp_h, tok.dpi_scale, cfg, tok.resolved_language);

    if (HandlePluginSliderDrag(x, cfg, out)) return out;
    if (drag_slider_schema_ >= 0) {
        if (!drag_slider_moved_ && std::fabs(x - drag_slider_start_x_) >= 4.0f) {
            drag_slider_moved_ = true;
        }
        if (drag_slider_moved_) {
            ApplySliderNormalized(drag_slider_schema_, widgets::SliderValueFromX(drag_slider_rect_, x), cfg, out);
        }
        return out;
    }
    if (drag_scrollbar_) {
        const float max_s = std::max(0.0f, content_total_h_px_ - content_rect_.h);
        if (scrollbar_rect_.h > 1.0f && max_s > 0.0f) {
            const float dy = y - drag_scroll_anchor_y_;
            scroll_y_px_ = std::clamp(drag_scroll_start_y_ + dy * (content_total_h_px_ / scrollbar_rect_.h), 0.0f, max_s);
            out.needs_redraw = true;
        }
        return out;
    }
    if (search_field_.IsFocused()) {
        const auto pr = search_field_.OnPointerMove(x, y, tok);
        out.needs_redraw = out.needs_redraw || pr.needs_redraw;
    }
    if (inline_edit_idx_ >= 0) {
        const auto pr = inline_num_field_.OnPointerMove(x, y, tok);
        out.needs_redraw = out.needs_redraw || pr.needs_redraw;
    }

    if (HandleWheelDropdownPointerMove(x, y, tok.dpi_scale, cfg, out)) return out;
    if (HandleGestureDropdownPointerMove(x, y, tok.dpi_scale, cfg, out)) return out;
    if (HandlePluginPopupMove(x, y, tok.dpi_scale, out)) return out;
    if (open_dropdown_idx_ >= 0) {
        const Rect pop = ComputeDropdownPopupRect(tok.dpi_scale);
        int32_t new_opt = -1;
        if (pop.Contains(x, y)) {
            const auto& d = GetSettingsSchema()[static_cast<size_t>(open_dropdown_idx_)];
            const float pad = DpToPx(4.0f, tok.dpi_scale), item_h = DpToPx(26.0f, tok.dpi_scale);
            const int32_t opt_cnt = static_cast<int32_t>(d.option_count);
            const int32_t max_vis = static_cast<int32_t>(std::max(1.0f, std::floor((pop.h - pad * 2.0f) / item_h)));
            const int32_t scroll_off = std::clamp(dropdown_scroll_off_, 0, std::max(0, opt_cnt - max_vis));
            const int32_t rel = static_cast<int32_t>((y - pop.y - pad) / item_h);
            if (rel >= 0 && rel < max_vis && (scroll_off + rel) < opt_cnt) new_opt = scroll_off + rel;
        }
        if (new_opt != hover_dropdown_opt_) { hover_dropdown_opt_ = new_opt; out.needs_redraw = true; }
        return out;
    }

    const bool h_close = close_rect_.Contains(x, y), h_sb = scrollbar_rect_.Contains(x, y);
    const int32_t h_subtab = controls_subtab_rect_.Empty() ? -1 : widgets::HitTestSegmentedControl(controls_subtab_rect_, 4u, x, y);
    int32_t h_sec = -1;
    for (size_t i = 0; i < static_cast<size_t>(SettingsSection::Count); ++i) {
        if (section_rects_[i].Contains(x, y)) { h_sec = static_cast<int32_t>(i); break; }
    }

    int32_t h_row = -1, h_ctrl = -1, h_seg = -1, h_rst = -1, h_info = -1, h_sub = 0, h_sw = -1, h_ws = -1, h_hk = -2;
    bool gesture_hov_changed = false;
    SettingsActionResult pl_hov{};
    const auto schema = GetSettingsSchema();
    if (content_rect_.Contains(x, y)) {
        for (const auto& lr : rows_) {
            if (lr.schema_idx >= static_cast<int32_t>(schema.size())) {
                if (lr.row_rect.y < content_rect_.y - 1.0f || lr.row_rect.Bottom() > content_rect_.Bottom() + 1.0f || !lr.row_rect.Contains(x, y)) continue;
                h_row = lr.schema_idx; if (!lr.ctrl_rect.Empty() && lr.ctrl_rect.Contains(x, y)) h_ctrl = lr.schema_idx;
                if (!lr.reset_rect.Empty() && lr.reset_rect.Contains(x, y)) h_rst = lr.schema_idx;
                h_hk = HitTestHotkeyChip(lr.schema_idx, lr.ctrl_rect, x, y); break;
            }
            const auto& d = schema[static_cast<size_t>(lr.schema_idx)];
            const bool is_tall = (d.kind == SettingControlKind::GestureWheelEditor ||
                                  d.kind == SettingControlKind::MouseGestureList ||
                                  d.kind == SettingControlKind::PluginList);
            if (!is_tall && (lr.row_rect.y < content_rect_.y - 1.0f || lr.row_rect.Bottom() > content_rect_.Bottom() + 1.0f)) continue;
            if (!lr.row_rect.Contains(x, y)) continue;
            h_row = lr.schema_idx;
            if (d.kind == SettingControlKind::PluginList) { (void)HandlePluginListMove(x, y, tok.dpi_scale, lr.row_rect, cfg, pl_hov); break; }
            if (d.kind == SettingControlKind::MouseGestureList) {
                HandleMouseGestureListHover(x, y, tok.dpi_scale, lr.row_rect, cfg, gesture_hov_changed);
                break;
            }
            if (d.kind == SettingControlKind::GestureWheelEditor) { h_ws = HitTestWheelSector(x, y); break; }
            if (!lr.ctrl_rect.Empty() && lr.ctrl_rect.Contains(x, y)) h_ctrl = lr.schema_idx;
            if (!lr.reset_rect.Empty() && lr.reset_rect.Contains(x, y)) h_rst = lr.schema_idx;
            if (!lr.info_rect.Empty() && lr.info_rect.Contains(x, y)) h_info = lr.schema_idx;
            if (d.kind == SettingControlKind::Segmented) {
                h_seg = widgets::HitTestSegmentedControl(lr.ctrl_rect, d.option_count, x, y);
            } else if (d.kind == SettingControlKind::Slider && lr.ctrl_rect.Contains(x, y)) {
                const float sw = std::min(DpToPx(22.0f, tok.dpi_scale), lr.ctrl_rect.w * 0.35f);
                h_sub = (x < lr.ctrl_rect.x + sw) ? 1 : (x > lr.ctrl_rect.Right() - sw ? 3 : 2);
            } else if (IsSwatchKind(d.kind)) {
                h_sw = HitTestSwatchRow(x, y, tok.dpi_scale, lr.ctrl_rect, SwatchesForKind(d.kind));
            } else if (d.kind == SettingControlKind::HotkeyBind) {
                h_hk = HitTestHotkeyChip(lr.schema_idx, lr.ctrl_rect, x, y);
            }
            break;
        }
    }

    if (pl_hov.needs_redraw || gesture_hov_changed || h_hk != hover_hotkey_chip_idx_ || h_close != hover_close_ || h_sec != hover_section_ || h_subtab != hover_controls_subtab_ || h_sb != hover_scrollbar_ ||
        h_row != hover_row_schema_ || h_ctrl != hover_ctrl_schema_ || h_seg != hover_seg_idx_ ||
        h_rst != hover_reset_schema_ || h_info != hover_info_schema_ || h_sub != hover_slider_sub_ ||
        h_sw != hover_swatch_idx_ || h_ws != hover_wheel_sector_) {
        hover_close_ = h_close; hover_section_ = h_sec; hover_controls_subtab_ = h_subtab; hover_scrollbar_ = h_sb;
        hover_row_schema_ = h_row; hover_ctrl_schema_ = h_ctrl; hover_seg_idx_ = h_seg;
        hover_reset_schema_ = h_rst; hover_info_schema_ = h_info; hover_slider_sub_ = h_sub;
        hover_swatch_idx_ = h_sw; hover_wheel_sector_ = h_ws; hover_hotkey_chip_idx_ = h_hk;
        out.needs_redraw = true;
    }
    return out;
}

SettingsActionResult SettingsView::OnPointerDown(float x, float y, float vp_w, float vp_h,
                                                 const UiTokens& tok, qv::core::AppConfig& cfg,
                                                 bool is_double_click, bool is_right_button) noexcept {
    SettingsActionResult out{};
    if (!open_) return out;
    out.consumed = true;
    (void)ComputeLayout(vp_w, vp_h, tok.dpi_scale, cfg, tok.resolved_language);

    if (capturing_hotkey_schema_ >= 0) { capturing_hotkey_schema_ = -1; out.needs_redraw = true; }
    if (HandleWheelDropdownPointerDown(x, y, tok.dpi_scale, cfg, out)) return out;
    if (HandleGestureDropdownPointerDown(x, y, tok.dpi_scale, cfg, out)) return out;
    if (HandlePluginPopupDown(x, y, tok.dpi_scale, cfg, out)) return out;
    if (open_dropdown_idx_ >= 0) {
        const Rect pop = ComputeDropdownPopupRect(tok.dpi_scale);
        const auto& d = GetSettingsSchema()[static_cast<size_t>(open_dropdown_idx_)];
        if (!is_right_button && pop.Contains(x, y)) {
            const float pad = DpToPx(4.0f, tok.dpi_scale), item_h = DpToPx(26.0f, tok.dpi_scale);
            const int32_t opt_cnt = static_cast<int32_t>(d.option_count);
            const int32_t max_vis = static_cast<int32_t>(std::max(1.0f, std::floor((pop.h - pad * 2.0f) / item_h)));
            const int32_t scroll_off = std::clamp(dropdown_scroll_off_, 0, std::max(0, opt_cnt - max_vis));
            const int32_t rel = static_cast<int32_t>((y - pop.y - pad) / item_h), pick = scroll_off + rel;
            if (rel >= 0 && rel < max_vis && pick >= 0 && pick < opt_cnt && d.set_int) {
                d.set_int(cfg, pick); out.config_changed = true; out.dirty_domain_mask |= d.domain_mask;
            }
        }
        open_dropdown_idx_ = -1; hover_dropdown_opt_ = -1; dropdown_scroll_off_ = 0; out.needs_redraw = true;
        return out;
    }
    if (!is_right_button) {
        if (!panel_rect_.Contains(x, y)) {
            Close(); out.closed = true; out.focus_changed = true; out.needs_redraw = true; return out;
        }
        if (edit_pl_card_ >= 0) {
            if (edit_pl_rect_.Contains(x, y)) {
                plugin_str_field_.SetLastRectPx(edit_pl_rect_);
                const auto pr = plugin_str_field_.OnPointerDown(x, y, tok, is_double_click);
                out.needs_redraw = pr.needs_redraw; out.focus_changed = pr.focus_changed; return out;
            }
            (void)CommitPluginStringEdit(cfg, out);
        }
        if (inline_edit_idx_ >= 0) {
            if (inline_edit_rect_.Contains(x, y)) {
                inline_num_field_.SetLastRectPx(inline_edit_rect_);
                const auto pr = inline_num_field_.OnPointerDown(x, y, tok, is_double_click);
                out.needs_redraw = pr.needs_redraw; out.focus_changed = pr.focus_changed; return out;
            }
            CommitInlineEdit(cfg, out);
        }
        if (close_rect_.Contains(x, y)) {
            Close(); out.closed = true; out.focus_changed = true; out.needs_redraw = true; return out;
        }
        search_field_.SetLastRectPx(search_rect_);
        const auto spr = search_field_.OnPointerDown(x, y, tok, is_double_click);
        if (spr.focus_changed) out.focus_changed = true;
        if (spr.changed) { scroll_y_px_ = 0.0f; out.needs_redraw = true; }
        if (spr.consumed) { out.needs_redraw = true; return out; }

        for (size_t i = 0; i < static_cast<size_t>(SettingsSection::Count); ++i) {
            if (section_rects_[i].Contains(x, y)) {
                if (!search_field_.Text().empty()) search_field_.Clear();
                search_field_.SetFocused(false);
                SetActiveSection(static_cast<SettingsSection>(i));
                sb_ripple_t_ = 0.0f; sb_ripple_xy_[0] = x; sb_ripple_xy_[1] = y;
                out.focus_changed = true; out.needs_redraw = true; return out;
            }
        }
        if (const int32_t sub = controls_subtab_rect_.Empty() ? -1 : widgets::HitTestSegmentedControl(controls_subtab_rect_, 4u, x, y); sub >= 0) {
            SetControlsSubTab(sub); out.focus_changed = true; out.needs_redraw = true; return out;
        }
        if (scrollbar_rect_.Contains(x, y) && content_total_h_px_ > content_rect_.h + 1.0f) {
            drag_scrollbar_ = true; drag_scroll_anchor_y_ = y; drag_scroll_start_y_ = scroll_y_px_;
            out.needs_redraw = true; return out;
        }
    }

    // 7. Interactive rows inside content_rect_.
    if (!content_rect_.Contains(x, y)) return out;
    const auto schema = GetSettingsSchema();
    for (const auto& lr : rows_) {
        if (lr.schema_idx >= static_cast<int32_t>(schema.size())) {
            if (is_right_button || lr.row_rect.y < content_rect_.y - 1.0f || lr.row_rect.Bottom() > content_rect_.Bottom() + 1.0f || !lr.row_rect.Contains(x, y)) continue;
            HandleExtHotkeyRowClick(x, y, lr, cfg, out);
            return out;
        }
        const auto& d = schema[static_cast<size_t>(lr.schema_idx)];
        if (d.kind == SettingControlKind::PluginList) {
            if (is_right_button || !lr.row_rect.Contains(x, y)) continue;
            (void)HandlePluginListClick(x, y, tok.dpi_scale, lr.row_rect, cfg, out);
            return out;
        }
        if (d.kind == SettingControlKind::MouseGestureList) {
            if (is_right_button || !lr.row_rect.Contains(x, y)) continue;
            HandleMouseGestureListClick(x, y, tok.dpi_scale, lr.row_rect, cfg, out);
            return out;
        }
        if (d.kind == SettingControlKind::GestureWheelEditor) {
            if (lr.row_rect.Bottom() < content_rect_.y - 1.0f || lr.row_rect.y > content_rect_.Bottom() + 1.0f) continue;
            if (!lr.row_rect.Contains(x, y)) continue;
            HandleWheelEditorClick(x, y, is_right_button, cfg, out);
            return out;
        }
        if (is_right_button) continue;
        if (lr.row_rect.y < content_rect_.y - 1.0f || lr.row_rect.Bottom() > content_rect_.Bottom() + 1.0f || !lr.row_rect.Contains(x, y)) continue;
        if (!lr.reset_rect.Empty() && lr.reset_rect.Contains(x, y) && d.reset_default) {
            d.reset_default(cfg); out.config_changed = out.needs_redraw = true; out.dirty_domain_mask |= d.domain_mask; return out;
        }
        if (d.kind == SettingControlKind::Toggle && lr.ctrl_rect.Contains(x, y) && d.get_bool && d.set_bool) {
            d.set_bool(cfg, !d.get_bool(cfg)); out.config_changed = out.needs_redraw = true; out.dirty_domain_mask |= d.domain_mask; return out;
        }
        if (d.kind == SettingControlKind::CycleDropdown) {
            if (lr.ctrl_rect.Contains(x, y)) {
                open_dropdown_idx_ = lr.schema_idx; dropdown_anchor_rect_ = lr.ctrl_rect;
                hover_dropdown_opt_ = d.get_int ? d.get_int(cfg) : 0;
                InitDropdownScroll(hover_dropdown_opt_, static_cast<int32_t>(d.option_count), ComputeDropdownPopupRect(tok.dpi_scale).h, tok.dpi_scale);
                ctrl_ripple_t_ = 0.0f; ctrl_ripple_xy_[0] = x; ctrl_ripple_xy_[1] = y; out.needs_redraw = true;
            }
            return out;
        }
        if (d.kind == SettingControlKind::Toggle) return out;
        switch (d.kind) {
            case SettingControlKind::Segmented:
                if (const int32_t seg = widgets::HitTestSegmentedControl(lr.ctrl_rect, d.option_count, x, y); seg >= 0 && d.set_int) {
                    d.set_int(cfg, seg); out.config_changed = out.needs_redraw = true; out.dirty_domain_mask |= d.domain_mask;
                }
                return out;
            case SettingControlKind::Slider:
                if (lr.ctrl_rect.Contains(x, y)) {
                    ctrl_ripple_t_ = 0.0f; ctrl_ripple_xy_[0] = x; ctrl_ripple_xy_[1] = y;
                    const float step_w = std::min(DpToPx(22.0f, tok.dpi_scale), lr.ctrl_rect.w * 0.35f);
                    if (x < lr.ctrl_rect.x + step_w) StepSlider(lr.schema_idx, -1.0f, cfg, out);
                    else if (x > lr.ctrl_rect.Right() - step_w) StepSlider(lr.schema_idx, +1.0f, cfg, out);
                    else {
                        drag_slider_schema_ = lr.schema_idx;
                        drag_slider_rect_ = lr.ctrl_rect;
                        drag_slider_start_x_ = x;
                        drag_slider_moved_ = false;
                        out.needs_redraw = true;
                    }
                }
                return out;
            case SettingControlKind::ActionButton:
                if (lr.ctrl_rect.Contains(x, y)) {
                    ctrl_ripple_t_ = 0.0f; ctrl_ripple_xy_[0] = x; ctrl_ripple_xy_[1] = y;
                    out.action_id = d.action_id;
                    out.needs_redraw = true;
                }
                return out;
            case SettingControlKind::AccentSwatches:
            case SettingControlKind::GlassTintSwatches:
            case SettingControlKind::CanvasBgSwatches: {
                const auto sws = SwatchesForKind(d.kind);
                const int32_t k = HitTestSwatchRow(x, y, tok.dpi_scale, lr.ctrl_rect, sws);
                if (k >= 0) {
                    const auto& sw = sws[static_cast<size_t>(k)];
                    if (d.kind == SettingControlKind::AccentSwatches) {
                        cfg.theme_custom_accent_r = sw.r; cfg.theme_custom_accent_g = sw.g; cfg.theme_custom_accent_b = sw.b;
                    } else if (d.kind == SettingControlKind::GlassTintSwatches) {
                        cfg.glass_custom_tint_r = sw.r; cfg.glass_custom_tint_g = sw.g; cfg.glass_custom_tint_b = sw.b;
                    } else {
                        cfg.bg_color_rgba8 = sw.argb8;
                    }
                    out.config_changed = true;
                    out.dirty_domain_mask |= d.domain_mask;
                    out.needs_redraw = true;
                }
                return out;
            }
            case SettingControlKind::HotkeyBind:
                if (lr.ctrl_rect.Contains(x, y)) {
                    HandleHotkeyBindClick(x, y, lr.schema_idx, d, lr.ctrl_rect, cfg, out);
                }
                return out;
            default: break;
        }
    }
    return out;
}

SettingsActionResult SettingsView::OnPointerUp(qv::core::AppConfig* cfg) noexcept {
    SettingsActionResult out{};
    if (!open_) return out;
    if (drag_pl_card_ >= 0) { drag_pl_card_ = -1; drag_pl_param_ = -1; out.consumed = true; out.needs_redraw = true; }
    if (drag_slider_schema_ >= 0) {
        if (!drag_slider_moved_ && cfg) {
            BeginInlineNumericEdit(drag_slider_schema_, *cfg);
            inline_edit_rect_ = drag_slider_rect_;
            out.focus_changed = true;
        }
        drag_slider_schema_ = -1;
        drag_slider_moved_ = false;
        out.consumed = true;
        out.needs_redraw = true;
    }
    if (drag_scrollbar_) { drag_scrollbar_ = false; out.consumed = true; out.needs_redraw = true; }
    (void)search_field_.OnPointerUp();
    (void)inline_num_field_.OnPointerUp();
    return out;
}

SettingsActionResult SettingsView::OnWheel(float x, float y, float delta_y, float vp_w, float vp_h,
                                           const UiTokens& tok, const qv::core::AppConfig& cfg) noexcept {
    SettingsActionResult out{};
    if (!open_) return out;
    out.consumed = true;
    (void)x; (void)y;
    (void)ComputeLayout(vp_w, vp_h, tok.dpi_scale, cfg, tok.resolved_language);
    if (HandleDropdownWheel(delta_y, tok.dpi_scale, cfg, out)) return out;
    capturing_hotkey_schema_ = -1;
    hover_info_schema_ = -1;
    hover_reset_schema_ = -1;
    const float prev = scroll_y_px_;
    scroll_y_px_ -= delta_y * DpToPx(44.0f, tok.dpi_scale);
    ClampScroll(tok.dpi_scale);
    out.needs_redraw = (std::fabs(scroll_y_px_ - prev) > 0.5f) || out.needs_redraw;
    return out;
}

SettingsActionResult SettingsView::OnKeyDown(uint32_t vk, uint8_t mods, const UiTokens&,
                                             qv::core::AppConfig& cfg) noexcept {
    SettingsActionResult out{};
    if (!open_) return out;
    out.consumed = true;
    const bool ctrl = (mods & qv::core::MOD_CTRL) != 0;
    const bool shift = (mods & qv::core::MOD_SHIFT) != 0;

    // Priority 1: Active IME composition consumes every key (never closes anything!).
    if (TextField* tf = ActiveTextField(); tf && tf->IsComposing()) {
        out.needs_redraw = true;
        return out;
    }

    // Priority 1.5: Hotkey recorder strictly captures Esc (cancels capture, never closes Settings!).
    if (HandleHotkeyBindKeyDown(vk, mods, cfg, out)) return out;
    if (HandleWheelDropdownKeyDown(vk, cfg, out)) return out;
    if (HandleGestureDropdownKeyDown(vk, cfg, out)) return out;
    if (HandlePluginPopupKeyDown(vk, cfg, out)) return out;
    if (HandlePluginListKeyDown(vk, mods, cfg, out)) return out;
    // Priority 2: Inline numeric editor owns keys until Enter/Esc.
    if (inline_edit_idx_ >= 0 && inline_num_field_.IsFocused()) {
        const auto kr = inline_num_field_.OnKeyDown(vk, mods);
        if (kr.submitted) CommitInlineEdit(cfg, out);
        else if (kr.cancelled) { CancelInlineEdit(); out.focus_changed = out.needs_redraw = true; }
        else if (kr.needs_redraw) out.needs_redraw = true;
        return out;
    }

    // Priority 3: Open dropdown popup.
    if (open_dropdown_idx_ >= 0) {
        const auto& d = GetSettingsSchema()[static_cast<size_t>(open_dropdown_idx_)];
        const int32_t cnt = static_cast<int32_t>(d.option_count);
        if (vk == kVkEscape) { open_dropdown_idx_ = -1; dropdown_scroll_off_ = 0; out.needs_redraw = true; }
        else if (vk == kVkUp && cnt > 0) {
            hover_dropdown_opt_ = std::max(0, hover_dropdown_opt_ - 1);
            EnsureDropdownItemVisible(hover_dropdown_opt_, cnt, ComputeDropdownPopupRect(last_dpi_).h, last_dpi_);
            out.needs_redraw = true;
        } else if (vk == kVkDown && cnt > 0) {
            hover_dropdown_opt_ = std::min(cnt - 1, hover_dropdown_opt_ + 1);
            EnsureDropdownItemVisible(hover_dropdown_opt_, cnt, ComputeDropdownPopupRect(last_dpi_).h, last_dpi_);
            out.needs_redraw = true;
        } else if (vk == kVkReturn && hover_dropdown_opt_ >= 0 && d.set_int) {
            d.set_int(cfg, hover_dropdown_opt_);
            open_dropdown_idx_ = -1; dropdown_scroll_off_ = 0;
            out.config_changed = true; out.dirty_domain_mask |= d.domain_mask; out.needs_redraw = true;
        }
        return out;
    }

    // Priority 4: Ctrl+F focuses search; Ctrl+Tab / Ctrl+Shift+Tab cycles sections.
    if (ctrl && vk == 'F') {
        search_field_.SetFocused(true);
        search_field_.SelectAll();
        out.focus_changed = out.needs_redraw = true;
        return out;
    }
    if (ctrl && vk == kVkTab) {
        constexpr int32_t kSecCount = static_cast<int32_t>(SettingsSection::Count);
        const int32_t cur = static_cast<int32_t>(active_section_);
        const int32_t next = (cur + (shift ? (kSecCount - 1) : 1)) % kSecCount;
        if (!search_field_.Text().empty()) search_field_.Clear();
        search_field_.SetFocused(false);
        SetActiveSection(static_cast<SettingsSection>(next));
        out.focus_changed = out.needs_redraw = true;
        return out;
    }

    // Priority 5: Focused search TextField.
    if (search_field_.IsFocused()) {
        const auto kr = search_field_.OnKeyDown(vk, mods);
        if (kr.cancelled) {
            if (!search_field_.Text().empty()) { search_field_.Clear(); scroll_y_px_ = 0.0f; }
            else { search_field_.SetFocused(false); out.focus_changed = true; }
            out.needs_redraw = true;
            return out;
        }
        if (kr.changed) scroll_y_px_ = 0.0f;
        out.needs_redraw = kr.needs_redraw || kr.changed;
        return out;
    }

    // Priority 6: Unfocused Esc clears non-empty search first, else closes Settings!
    if (vk == kVkEscape) {
        if (!search_field_.Text().empty()) {
            search_field_.Clear();
            scroll_y_px_ = 0.0f;
            out.needs_redraw = true;
        } else {
            Close();
            out.closed = true;
            out.focus_changed = true;
            out.needs_redraw = true;
        }
        return out;
    }

    // Keyboard scroll.
    const float page = std::max(80.0f, content_rect_.h * 0.85f);
    const float step = DpToPx(44.0f, last_dpi_);
    const float prev = scroll_y_px_;
    if (vk == kVkDown) scroll_y_px_ += step;
    else if (vk == kVkUp) scroll_y_px_ -= step;
    else if (vk == kVkPageDown) scroll_y_px_ += page;
    else if (vk == kVkPageUp) scroll_y_px_ -= page;
    else if (vk == kVkHome) scroll_y_px_ = 0.0f;
    else if (vk == kVkEnd) scroll_y_px_ = content_total_h_px_;
    ClampScroll(last_dpi_);
    out.needs_redraw = (std::fabs(scroll_y_px_ - prev) > 0.5f);
    return out;
}

SettingsActionResult SettingsView::OnCharInput(uint32_t cp, qv::core::AppConfig& cfg) noexcept {
    SettingsActionResult out{};
    (void)cfg;
    if (!open_) return out;
    TextField* tf = ActiveTextField();
    if (!tf) return out;
    out.consumed = true;
    if (tf->InsertCodepoint(cp)) {
        if (tf == &search_field_) scroll_y_px_ = 0.0f;
        out.needs_redraw = true;
    }
    return out;
}

void SettingsView::OnPointerLeave() noexcept {
    hover_close_ = false; hover_section_ = -1; hover_controls_subtab_ = -1; hover_row_schema_ = -1; hover_ctrl_schema_ = -1;
    hover_seg_idx_ = -1; hover_reset_schema_ = -1; hover_info_schema_ = -1; hover_slider_sub_ = 0;
    hover_swatch_idx_ = -1; hover_scrollbar_ = false; hover_dropdown_opt_ = -1; hover_wheel_sector_ = -1;
    hover_hotkey_chip_idx_ = -2; hover_gesture_bar_btn_ = -1; hover_gesture_rule_ = -1; hover_gesture_col_ = -1;
    search_field_.OnPointerLeave();
    inline_num_field_.OnPointerLeave();
}

} // namespace qv::ui
