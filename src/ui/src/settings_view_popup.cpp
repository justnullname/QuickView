#include "qv_ui/settings_view.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cmath>

namespace qv::ui {

namespace {

void PushPopupRect(qv::rhi::ISdfUiBatcher& b, const Rect& r, float radius, uint32_t fill) noexcept {
    if (r.Empty()) return;
    qv::rhi::SdfPrimitive p{};
    r.ToArray(p.rect);
    p.corner_radius = std::min(radius, std::min(r.w, r.h) * 0.5f);
    p.squircle_n = 2.0f;
    p.fill_rgba8 = fill;
    p.glass_strength = 0.0f;
    b.PushPrimitive(p);
}

} // namespace

Rect SettingsView::ComputeDropdownPopupRect(float dpi) const noexcept {
    if (open_dropdown_idx_ < 0) return {};
    const auto schema = GetSettingsSchema();
    if (static_cast<size_t>(open_dropdown_idx_) >= schema.size()) return {};
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    const auto& d = schema[static_cast<size_t>(open_dropdown_idx_)];
    const float item_h = DpToPx(26.0f, s);
    const float pad = DpToPx(4.0f, s);
    const float max_h = DpToPx(260.0f, s);
    const float pop_h = std::min(max_h, static_cast<float>(d.option_count) * item_h + pad * 2.0f);
    const float pop_w = std::max(dropdown_anchor_rect_.w, DpToPx(170.0f, s));
    float px = std::min(dropdown_anchor_rect_.x, panel_rect_.Right() - pop_w - DpToPx(8.0f, s));
    px = std::max(panel_rect_.x + DpToPx(8.0f, s), px);
    float py = dropdown_anchor_rect_.Bottom() + DpToPx(3.0f, s);
    if (py + pop_h > panel_rect_.Bottom() - DpToPx(8.0f, s)) {
        py = std::max(panel_rect_.y + DpToPx(8.0f, s), dropdown_anchor_rect_.y - pop_h - DpToPx(3.0f, s));
    }
    return Rect{px, py, pop_w, pop_h};
}

void SettingsView::EmitDropdownPopup(qv::rhi::ISdfUiBatcher& b, const UiTokens& tok,
                                     const qv::core::AppConfig& cfg) noexcept {
    if (open_dropdown_idx_ < 0) return;
    const auto schema = GetSettingsSchema();
    if (static_cast<size_t>(open_dropdown_idx_) >= schema.size()) return;
    const auto& d = schema[static_cast<size_t>(open_dropdown_idx_)];
    const float s = tok.dpi_scale;
    const Rect pop = ComputeDropdownPopupRect(s);
    if (pop.Empty()) return;

    // Opaque-grade elevated popup (~98% alpha) prevents underlying text bleed-through in Dark & Light modes.
    const float bw1 = std::max(1.0f, DpToPx(1.0f, s));
    qv::rhi::SdfPrimitive pp{};
    pop.ToArray(pp.rect);
    pp.corner_radius = DpToPx(10.0f, s);
    pp.squircle_n = 4.0f;
    pp.fill_rgba8 = tok.is_dark ? 0xFA1B1E26u : 0xFAF7F9FCu;
    pp.border_rgba8 = tok.border_strong;
    pp.border_width = bw1;
    pp.shadow_sigma = DpToPx(10.0f, s);
    pp.shadow_alpha = tok.is_dark ? 0.38f : 0.18f;
    pp.glass_strength = 0.0f;
    b.PushPrimitive(pp);

    const float pad = DpToPx(4.0f, s);
    const float item_h = DpToPx(26.0f, s);
    const float font_px = tok.font_body_dip * s;
    const int32_t cur_val = d.get_int ? d.get_int(cfg) : 0;
    const int32_t opt_cnt = static_cast<int32_t>(d.option_count);
    const int32_t max_vis = static_cast<int32_t>(std::max(1.0f, std::floor((pop.h - pad * 2.0f) / item_h)));
    const int32_t max_off = std::max(0, opt_cnt - max_vis);
    dropdown_scroll_off_ = std::clamp(dropdown_scroll_off_, 0, max_off);
    const float sb_pad = (max_off > 0) ? DpToPx(8.0f, s) : 0.0f;
    for (int32_t k = 0; k < max_vis && (dropdown_scroll_off_ + k) < opt_cnt; ++k) {
        const int32_t oi = dropdown_scroll_off_ + k;
        const Rect ir{pop.x + pad, pop.y + pad + static_cast<float>(k) * item_h, pop.w - pad * 2.0f - sb_pad, item_h};
        const bool sel = (oi == cur_val);
        const bool hov = (oi == hover_dropdown_opt_);
        if (sel) PushPopupRect(b, ir, DpToPx(6.0f, s), tok.accent);
        else if (hov) PushPopupRect(b, ir, DpToPx(6.0f, s), tok.bg_hover);
        const float ty = ir.CenterY() - font_px * 0.65f;
        const std::string_view lbl = ResolveOptionLabel(tok.resolved_language, d.options[oi]);
        b.PushTextRun(lbl, ir.x + DpToPx(10.0f, s), ty, ir.w - DpToPx(20.0f, s),
                      font_px, sel ? tok.accent_fg : tok.fg_normal, tok.locale_bcp47, sel);
    }
    if (max_off > 0) {
        widgets::ScrollBarOpts sbo{};
        sbo.content_ratio = static_cast<float>(max_vis) / static_cast<float>(opt_cnt);
        sbo.scroll_pos_01 = static_cast<float>(dropdown_scroll_off_) / static_cast<float>(max_off);
        const Rect sb_r{pop.Right() - DpToPx(7.0f, s), pop.y + pad, DpToPx(5.0f, s), std::max(8.0f, pop.h - pad * 2.0f)};
        widgets::DrawScrollBar(b, tok, sb_r, sbo);
    }
}

void SettingsView::EmitControlsSubTabBar(qv::rhi::ISdfUiBatcher& b, const UiTokens& tok) const noexcept {
    if (controls_subtab_rect_.Empty()) return;
    const auto lang = tok.resolved_language;
    const std::string_view items[4] = {
        GetString(lang, StringId::Settings_ControlSub_Mouse),
        GetString(lang, StringId::Settings_Group_GestureWheel),
        GetString(lang, StringId::Settings_Tab_Shortcuts),
        GetString(lang, StringId::Settings_ControlSub_Behavior)
    };
    widgets::SegmentedOpts so{};
    so.items = std::span<const std::string_view>(items, 4u);
    so.selected_index = controls_subtab_;
    so.hovered_index = hover_controls_subtab_;
    widgets::DrawSegmentedControl(b, tok, controls_subtab_rect_, so);
}

void SettingsView::InitDropdownScroll(int32_t cur_val, int32_t opt_cnt, float pop_h, float dpi) noexcept {
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    const float pad = DpToPx(4.0f, s), item_h = DpToPx(26.0f, s);
    const int32_t max_vis = static_cast<int32_t>(std::max(1.0f, std::floor((pop_h - pad * 2.0f) / item_h)));
    const int32_t max_off = std::max(0, opt_cnt - max_vis);
    dropdown_scroll_off_ = (cur_val >= max_vis) ? std::clamp(cur_val - max_vis + 1, 0, max_off) : 0;
}

void SettingsView::EnsureDropdownItemVisible(int32_t idx, int32_t opt_cnt, float pop_h, float dpi) noexcept {
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    const float pad = DpToPx(4.0f, s), item_h = DpToPx(26.0f, s);
    const int32_t max_vis = static_cast<int32_t>(std::max(1.0f, std::floor((pop_h - pad * 2.0f) / item_h)));
    const int32_t max_off = std::max(0, opt_cnt - max_vis);
    if (idx < dropdown_scroll_off_) dropdown_scroll_off_ = std::max(0, idx);
    else if (idx >= dropdown_scroll_off_ + max_vis) dropdown_scroll_off_ = std::min(max_off, idx - max_vis + 1);
    dropdown_scroll_off_ = std::clamp(dropdown_scroll_off_, 0, max_off);
}

bool SettingsView::HandleDropdownWheel(float delta_y, float dpi, const qv::core::AppConfig& cfg,
                                       SettingsActionResult& out) noexcept {
    int32_t opt_cnt = 0;
    Rect pop{};
    if (open_pl_enum_card_ >= 0) return HandlePluginDropdownWheel(delta_y, dpi, out);
    if (open_wheel_slot_ >= 0) {
        opt_cnt = static_cast<int32_t>(GetGestureCommandOptions().size());
        pop = ComputeWheelDropdownRect(dpi);
    } else if (open_gesture_preset_dd_ || open_gesture_col_ >= 0) {
        opt_cnt = CountGestureDropdownOptions(cfg);
        pop = ComputeGestureDropdownRect(dpi, cfg);
    } else if (open_dropdown_idx_ >= 0) {
        const auto schema = GetSettingsSchema();
        if (static_cast<size_t>(open_dropdown_idx_) < schema.size()) {
            opt_cnt = static_cast<int32_t>(schema[static_cast<size_t>(open_dropdown_idx_)].option_count);
            pop = ComputeDropdownPopupRect(dpi);
        }
    } else {
        return false;
    }
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    const float pad = DpToPx(4.0f, s), item_h = DpToPx(26.0f, s);
    const int32_t max_vis = static_cast<int32_t>(std::max(1.0f, std::floor((pop.h - pad * 2.0f) / item_h)));
    const int32_t max_off = std::max(0, opt_cnt - max_vis);
    if (max_off > 0) {
        const int32_t step = (delta_y > 0.0f) ? -2 : ((delta_y < 0.0f) ? 2 : 0);
        const int32_t next = std::clamp(dropdown_scroll_off_ + step, 0, max_off);
        if (next != dropdown_scroll_off_) {
            dropdown_scroll_off_ = next;
            out.needs_redraw = true;
        }
    }
    return true;
}

void SettingsView::EmitHoverTooltips(qv::rhi::ISdfUiBatcher& b, const UiTokens& tok) const noexcept {
    if (open_dropdown_idx_ >= 0 || open_wheel_slot_ >= 0 || IsGestureDropdownOpen()) return;
    const auto schema = GetSettingsSchema();
    const auto lang = tok.resolved_language;
    if (hover_info_schema_ >= 0 && static_cast<size_t>(hover_info_schema_) < schema.size()) {
        const auto& d = schema[static_cast<size_t>(hover_info_schema_)];
        if (d.tooltip_id != StringId::Count) {
            for (const auto& lr : rows_) {
                if (lr.schema_idx == hover_info_schema_ && !lr.info_rect.Empty()) {
                    widgets::DrawTooltip(b, tok, lr.info_rect, panel_rect_,
                                         GetString(lang, d.tooltip_id), 1.0f);
                    return;
                }
            }
        }
    }
    if (hover_reset_schema_ >= 0) {
        for (const auto& lr : rows_) {
            if (lr.schema_idx == hover_reset_schema_ && !lr.reset_rect.Empty()) {
                widgets::DrawTooltip(b, tok, lr.reset_rect, panel_rect_,
                                     GetString(lang, StringId::Settings_Action_Restore), 1.0f);
                return;
            }
        }
    }
    if (open_pl_enum_card_ < 0 && hover_pl_info_card_ >= 0 &&
        static_cast<size_t>(hover_pl_info_card_) < plugin_cards_.size()) {
        const auto& cs = plugin_cards_[static_cast<size_t>(hover_pl_info_card_)];
        const size_t pi = static_cast<size_t>(hover_pl_info_param_);
        if (hover_pl_info_param_ >= 0 && pi < cs.params.size() && pi < cs.info_rects.size() &&
            !cs.info_rects[pi].Empty() && !cs.params[pi].tooltip_utf8.empty()) {
            widgets::DrawTooltip(b, tok, cs.info_rects[pi], panel_rect_, cs.params[pi].tooltip_utf8, 1.0f);
            return;
        }
    }
    if (open_pl_enum_card_ < 0 && hover_pl_reset_card_ >= 0 &&
        static_cast<size_t>(hover_pl_reset_card_) < plugin_cards_.size()) {
        const auto& cs = plugin_cards_[static_cast<size_t>(hover_pl_reset_card_)];
        const size_t pi = static_cast<size_t>(hover_pl_reset_param_);
        if (hover_pl_reset_param_ >= 0 && pi < cs.reset_rects.size() && !cs.reset_rects[pi].Empty()) {
            widgets::DrawTooltip(b, tok, cs.reset_rects[pi], panel_rect_,
                                 GetString(lang, StringId::Settings_Action_Restore), 1.0f);
            return;
        }
    }
}

bool SettingsView::NeedsAnimTick() const noexcept {
    if (!open_) return false;
    return sb_ripple_t_ < 0.999f || ctrl_ripple_t_ < 0.999f ||
           (hover_section_ >= 0 && (!sb_lens_init_ || sb_lens_alpha_ < 0.995f || std::fabs(sb_lens_vy_) >= 1.5f)) ||
           (hover_section_ < 0 && sb_lens_alpha_ > 0.005f);
}

bool SettingsView::Update(uint64_t now_ms, float dpi_scale, bool anim_enabled) noexcept {
    if (!open_) return false;
    const float s = (dpi_scale > 0.25f) ? dpi_scale : 1.0f;
    const float dt = (last_anim_ms_ > 0u && now_ms > last_anim_ms_)
                         ? std::clamp(static_cast<float>(now_ms - last_anim_ms_) * 0.001f, 0.001f, 0.05f) : 0.016f;
    last_anim_ms_ = now_ms;
    bool busy = false;
    auto step_r = [&](float& t) noexcept {
        if (t >= 1.0f) return;
        if (!anim_enabled) { t = 1.0f; return; }
        t = std::min(1.0f, t + dt / 0.26f);
        if (t < 0.999f) busy = true; else t = 1.0f;
    };
    step_r(sb_ripple_t_); step_r(ctrl_ripple_t_);
    const bool has_hov = (hover_section_ >= 0 && static_cast<size_t>(hover_section_) < static_cast<size_t>(SettingsSection::Count));
    if (!anim_enabled) {
        sb_lens_vy_ = 0.0f; sb_lens_alpha_ = has_hov ? 1.0f : 0.0f; sb_lens_init_ = has_hov;
        if (has_hov) sb_lens_cy_ = section_rects_[static_cast<size_t>(hover_section_)].CenterY();
        return false;
    }
    if (has_hov) {
        const float ty = section_rects_[static_cast<size_t>(hover_section_)].CenterY();
        if (!sb_lens_init_ || sb_lens_alpha_ <= 0.01f) { sb_lens_cy_ = ty; sb_lens_vy_ = 0.0f; sb_lens_init_ = true; }
        else { sb_lens_vy_ += (340.0f * (ty - sb_lens_cy_) - 32.5f * sb_lens_vy_) * dt; sb_lens_cy_ += sb_lens_vy_ * dt; }
        sb_lens_alpha_ = std::min(1.0f, sb_lens_alpha_ + dt * 9.5f);
        if (std::fabs(ty - sb_lens_cy_) < 0.25f * s && std::fabs(sb_lens_vy_) < 1.5f && sb_lens_alpha_ >= 0.995f) {
            sb_lens_cy_ = ty; sb_lens_vy_ = 0.0f; sb_lens_alpha_ = 1.0f;
        } else busy = true;
    } else if (sb_lens_alpha_ > 0.0f) {
        sb_lens_alpha_ = std::max(0.0f, sb_lens_alpha_ - dt * 9.0f);
        sb_lens_vy_ *= std::max(0.0f, 1.0f - 12.0f * dt); sb_lens_cy_ += sb_lens_vy_ * dt;
        if (sb_lens_alpha_ <= 0.005f) { sb_lens_alpha_ = 0.0f; sb_lens_vy_ = 0.0f; sb_lens_init_ = false; }
        else busy = true;
    }
    return busy;
}

void SettingsView::Open(SettingsSection initial_section) noexcept {
    open_ = true;
    active_section_ = initial_section;
    scroll_y_px_ = 0.0f;
    open_dropdown_idx_ = -1;
    hover_dropdown_opt_ = -1;
    dropdown_scroll_off_ = 0;
    hover_controls_subtab_ = -1;
    hover_info_schema_ = -1;
    hover_wheel_sector_ = -1;
    open_wheel_slot_ = -1;
    ClearGesturePopupState();
    ClearPluginPopupState();
    CancelPluginStringEdit();
    capturing_hotkey_schema_ = -1;
    conflict_schema_ = -1;
    hover_hotkey_chip_idx_ = -2;
    CancelInlineEdit();
    search_field_.SetAllowClearButton(true);
    search_field_.SetPillStyle(true);
    search_field_.SetFocused(false);
    inline_num_field_.SetNumericOnly(true);
    inline_num_field_.SetAllowClearButton(false);
    inline_num_field_.SetPillStyle(true);
    inline_num_field_.SetMaxBytes(16u);
}

void SettingsView::Close() noexcept {
    open_ = false;
    open_dropdown_idx_ = -1;
    open_wheel_slot_ = -1;
    ClearGesturePopupState();
    ClearPluginPopupState();
    CancelPluginStringEdit();
    capturing_hotkey_schema_ = -1;
    conflict_schema_ = -1;
    hover_hotkey_chip_idx_ = -2;
    drag_slider_schema_ = -1;
    drag_slider_moved_ = false;
    drag_scrollbar_ = false;
    sb_lens_alpha_ = 0.0f; sb_lens_vy_ = 0.0f; sb_lens_init_ = false;
    sb_ripple_t_ = 1.0f; ctrl_ripple_t_ = 1.0f; last_anim_ms_ = 0u;
    CancelInlineEdit();
    search_field_.SetFocused(false);
    OnPointerLeave();
}

void SettingsView::SetActiveSection(SettingsSection sec) noexcept {
    active_section_ = sec;
    scroll_y_px_ = 0.0f;
    open_dropdown_idx_ = -1;
    open_wheel_slot_ = -1;
    ClearGesturePopupState();
    dropdown_scroll_off_ = 0;
    capturing_hotkey_schema_ = -1;
    conflict_schema_ = -1;
    hover_hotkey_chip_idx_ = -2;
    hover_info_schema_ = -1;
    CancelInlineEdit();
}

void SettingsView::SetControlsSubTab(int32_t idx) noexcept {
    controls_subtab_ = std::clamp(idx, 0, 3);
    scroll_y_px_ = 0.0f;
    open_dropdown_idx_ = -1;
    open_wheel_slot_ = -1;
    ClearGesturePopupState();
    dropdown_scroll_off_ = 0;
    capturing_hotkey_schema_ = -1;
    conflict_schema_ = -1;
    hover_hotkey_chip_idx_ = -2;
    CancelInlineEdit();
}

} // namespace qv::ui
