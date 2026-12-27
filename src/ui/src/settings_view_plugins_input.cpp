#include "qv_ui/settings_view.h"
#include "qv_core/plugin_host.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cmath>

namespace qv::ui {

namespace {

constexpr uint32_t kVkReturn = 0x0Du;
constexpr uint32_t kVkEscape = 0x1Bu;
constexpr uint32_t kVkUp = 0x26u;
constexpr uint32_t kVkDown = 0x28u;

Rect ComputeEnumPopupRect(const Rect& panel_rect, const Rect& anchor,
                          size_t option_count, float dpi) noexcept {
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    const float pad = DpToPx(4.0f, s), item_h = DpToPx(26.0f, s);
    const float pop_h = std::min(DpToPx(240.0f, s), static_cast<float>(option_count) * item_h + pad * 2.0f);
    float py = anchor.Bottom() + DpToPx(3.0f, s);
    if (py + pop_h > panel_rect.Bottom() - DpToPx(8.0f, s)) {
        py = std::max(panel_rect.y + DpToPx(8.0f, s), anchor.y - pop_h - DpToPx(3.0f, s));
    }
    return Rect{anchor.x, py, std::max(anchor.w, DpToPx(160.0f, s)), pop_h};
}

} // namespace

bool SettingsView::HandlePluginListMove(float x, float y, float, const Rect&,
                                        const qv::core::AppConfig&, SettingsActionResult& out) noexcept {
    int32_t hb = -1, hc = -1, hp = -1;
    if (pl_open_dir_rect_.Contains(x, y)) hb = 0;
    else if (pl_rescan_rect_.Contains(x, y)) hb = 1;
    else {
        for (size_t ci = 0; ci < plugin_cards_.size(); ++ci) {
            const auto& cs = plugin_cards_[ci];
            if (cs.header_rect.Contains(x, y)) { hc = static_cast<int32_t>(ci); break; }
            if (cs.expanded) {
                for (size_t pi = 0; pi < cs.ctrl_rects.size(); ++pi) {
                    if (cs.ctrl_rects[pi].Contains(x, y)) { hc = static_cast<int32_t>(ci); hp = static_cast<int32_t>(pi); break; }
                }
                if (hc >= 0) break;
            }
        }
    }
    if (hb != hover_pl_bar_btn_ || hc != hover_pl_card_ || hp != hover_pl_param_) {
        hover_pl_bar_btn_ = hb; hover_pl_card_ = hc; hover_pl_param_ = hp; out.needs_redraw = true;
    }
    return true;
}

bool SettingsView::HandlePluginSliderDrag(float x, qv::core::AppConfig& cfg, SettingsActionResult& out) noexcept {
    if (drag_pl_card_ < 0 || drag_pl_param_ < 0) return false;
    auto& cs = plugin_cards_[static_cast<size_t>(drag_pl_card_)];
    const auto& pr = cs.params[static_cast<size_t>(drag_pl_param_)];
    const bool is_i = (pr.type == QVX_PARAM_TYPE_INT);
    const float mn = is_i ? static_cast<float>(pr.int_min) : pr.float_min;
    const float mx = is_i ? static_cast<float>(pr.int_max) : pr.float_max;
    const float st = is_i ? static_cast<float>(std::max<int32_t>(1, pr.int_step)) : std::max(0.001f, pr.float_step);
    const float raw = mn + widgets::SliderValueFromX(drag_pl_rect_, x) * (mx - mn);
    float val = std::clamp(mn + std::round((raw - mn) / st) * st, mn, mx);
    if (is_i) val = std::round(val);
    cfg.SetPluginParamNumber(cs.plugin_id, pr.id, val);
    if (plugin_host_) (void)plugin_host_->ApplyPluginParamNumber(cs.plugin_id, pr.id, val);
    out.config_changed = true; out.dirty_domain_mask |= qv::core::kDomPlugins; out.needs_redraw = true;
    return true;
}

bool SettingsView::HandlePluginListClick(float x, float y, float, const Rect&,
                                         qv::core::AppConfig& cfg, SettingsActionResult& out) noexcept {
    if (pl_open_dir_rect_.Contains(x, y)) {
        out.action_id = SettingsActionId::OpenPluginsDir;
        out.needs_redraw = true;
        return true;
    }
    if (pl_rescan_rect_.Contains(x, y)) {
        out.action_id = SettingsActionId::RescanPlugins;
        out.needs_redraw = true;
        return true;
    }
    if (!plugin_host_) return false;
    for (size_t ci = 0; ci < plugin_cards_.size(); ++ci) {
        auto& cs = plugin_cards_[ci];
        if (cs.header_rect.Contains(x, y)) {
            if (!cs.expanded) {
                (void)plugin_host_->EnsurePluginLoaded(cs.plugin_id);
                (void)plugin_host_->QueryPluginParams(cs.plugin_id, cs.params);
                cs.expanded = true;
            } else {
                cs.expanded = false;
                if (edit_pl_card_ == static_cast<int32_t>(ci)) CancelPluginStringEdit();
            }
            out.needs_redraw = true;
            return true;
        }
        if (!cs.expanded) continue;
        for (size_t pi = 0; pi < cs.ctrl_rects.size(); ++pi) {
            if (!cs.ctrl_rects[pi].Contains(x, y)) continue;
            const auto& pr = cs.params[pi];
            if (pr.type == QVX_PARAM_TYPE_BOOL) {
                float val = pr.bool_default ? 1.0f : 0.0f;
                (void)cfg.GetPluginParamNumber(cs.plugin_id, pr.id, val);
                const float nv = (val >= 0.5f) ? 0.0f : 1.0f;
                cfg.SetPluginParamNumber(cs.plugin_id, pr.id, nv);
                (void)plugin_host_->ApplyPluginParamNumber(cs.plugin_id, pr.id, nv);
                out.config_changed = true; out.dirty_domain_mask |= qv::core::kDomPlugins; out.needs_redraw = true;
            } else if (pr.type == QVX_PARAM_TYPE_INT || pr.type == QVX_PARAM_TYPE_FLOAT) {
                drag_pl_card_ = static_cast<int32_t>(ci); drag_pl_param_ = static_cast<int32_t>(pi);
                drag_pl_rect_ = cs.ctrl_rects[pi];
                (void)HandlePluginSliderDrag(x, cfg, out);
            } else if (pr.type == QVX_PARAM_TYPE_ENUM) {
                open_pl_enum_card_ = static_cast<int32_t>(ci); open_pl_enum_param_ = static_cast<int32_t>(pi);
                pl_enum_anchor_ = cs.ctrl_rects[pi]; dropdown_scroll_off_ = 0; hover_dropdown_opt_ = 0;
                out.needs_redraw = true;
            } else if (pr.type == QVX_PARAM_TYPE_STRING) {
                std::string sv = pr.str_default;
                (void)cfg.GetPluginParamString(cs.plugin_id, pr.id, sv);
                edit_pl_card_ = static_cast<int32_t>(ci); edit_pl_param_ = static_cast<int32_t>(pi);
                edit_pl_rect_ = cs.ctrl_rects[pi];
                plugin_str_field_.SetNumericOnly(false);
                plugin_str_field_.SetMaxBytes(pr.str_max_len);
                plugin_str_field_.SetPillStyle(true);
                plugin_str_field_.SetText(sv);
                plugin_str_field_.SetFocused(true);
                plugin_str_field_.SelectAll();
                out.focus_changed = true; out.needs_redraw = true;
            }
            return true;
        }
    }
    return false;
}

bool SettingsView::HandlePluginPopupMove(float x, float y, float dpi, SettingsActionResult& out) noexcept {
    if (open_pl_enum_card_ < 0 || open_pl_enum_param_ < 0) return false;
    const auto& pr = plugin_cards_[static_cast<size_t>(open_pl_enum_card_)].params[static_cast<size_t>(open_pl_enum_param_)];
    const float s = (dpi > 0.25f) ? dpi : 1.0f, pad = DpToPx(4.0f, s), item_h = DpToPx(26.0f, s);
    const Rect pop = ComputeEnumPopupRect(panel_rect_, pl_enum_anchor_, pr.enum_options.size(), s);
    int32_t ho = -1;
    if (pop.Contains(x, y)) {
        const int32_t max_vis = static_cast<int32_t>(std::max(1.0f, std::floor((pop.h - pad * 2.0f) / item_h)));
        const int32_t rel = static_cast<int32_t>((y - pop.y - pad) / item_h);
        if (rel >= 0 && rel < max_vis && (dropdown_scroll_off_ + rel) < static_cast<int32_t>(pr.enum_options.size())) ho = dropdown_scroll_off_ + rel;
    }
    if (ho != hover_dropdown_opt_) { hover_dropdown_opt_ = ho; out.needs_redraw = true; }
    return true;
}

bool SettingsView::HandlePluginPopupDown(float x, float y, float dpi, qv::core::AppConfig& cfg,
                                         SettingsActionResult& out) noexcept {
    if (open_pl_enum_card_ < 0 || open_pl_enum_param_ < 0) return false;
    const auto& cs = plugin_cards_[static_cast<size_t>(open_pl_enum_card_)];
    const auto& pr = cs.params[static_cast<size_t>(open_pl_enum_param_)];
    const float s = (dpi > 0.25f) ? dpi : 1.0f, pad = DpToPx(4.0f, s), item_h = DpToPx(26.0f, s);
    const Rect pop = ComputeEnumPopupRect(panel_rect_, pl_enum_anchor_, pr.enum_options.size(), s);
    if (pop.Contains(x, y)) {
        const int32_t max_vis = static_cast<int32_t>(std::max(1.0f, std::floor((pop.h - pad * 2.0f) / item_h)));
        const int32_t rel = static_cast<int32_t>((y - pop.y - pad) / item_h), pick = dropdown_scroll_off_ + rel;
        if (rel >= 0 && rel < max_vis && pick >= 0 && pick < static_cast<int32_t>(pr.enum_options.size())) {
            const float nv = static_cast<float>(pr.enum_options[static_cast<size_t>(pick)].value);
            cfg.SetPluginParamNumber(cs.plugin_id, pr.id, nv);
            if (plugin_host_) (void)plugin_host_->ApplyPluginParamNumber(cs.plugin_id, pr.id, nv);
            out.config_changed = true; out.dirty_domain_mask |= qv::core::kDomPlugins;
        }
    }
    open_pl_enum_card_ = -1; open_pl_enum_param_ = -1; hover_dropdown_opt_ = -1; dropdown_scroll_off_ = 0;
    out.needs_redraw = true;
    return true;
}

bool SettingsView::HandlePluginPopupKeyDown(uint32_t vk, qv::core::AppConfig& cfg, SettingsActionResult& out) noexcept {
    if (open_pl_enum_card_ < 0 || open_pl_enum_param_ < 0) return false;
    const auto& cs = plugin_cards_[static_cast<size_t>(open_pl_enum_card_)];
    const auto& pr = cs.params[static_cast<size_t>(open_pl_enum_param_)];
    const int32_t cnt = static_cast<int32_t>(pr.enum_options.size());
    if (vk == kVkEscape) { open_pl_enum_card_ = -1; open_pl_enum_param_ = -1; dropdown_scroll_off_ = 0; out.needs_redraw = true; }
    else if (vk == kVkUp && cnt > 0) {
        hover_dropdown_opt_ = std::max(0, hover_dropdown_opt_ - 1);
        EnsureDropdownItemVisible(hover_dropdown_opt_, cnt, ComputeEnumPopupRect(panel_rect_, pl_enum_anchor_, pr.enum_options.size(), last_dpi_).h, last_dpi_);
        out.needs_redraw = true;
    } else if (vk == kVkDown && cnt > 0) {
        hover_dropdown_opt_ = std::min(cnt - 1, hover_dropdown_opt_ + 1);
        EnsureDropdownItemVisible(hover_dropdown_opt_, cnt, ComputeEnumPopupRect(panel_rect_, pl_enum_anchor_, pr.enum_options.size(), last_dpi_).h, last_dpi_);
        out.needs_redraw = true;
    }
    else if (vk == kVkReturn && hover_dropdown_opt_ >= 0 && hover_dropdown_opt_ < cnt) {
        const float nv = static_cast<float>(pr.enum_options[static_cast<size_t>(hover_dropdown_opt_)].value);
        cfg.SetPluginParamNumber(cs.plugin_id, pr.id, nv);
        if (plugin_host_) (void)plugin_host_->ApplyPluginParamNumber(cs.plugin_id, pr.id, nv);
        open_pl_enum_card_ = -1; open_pl_enum_param_ = -1;
        out.config_changed = true; out.dirty_domain_mask |= qv::core::kDomPlugins; out.needs_redraw = true;
    }
    return true;
}

bool SettingsView::HandlePluginListKeyDown(uint32_t vk, uint8_t mods, qv::core::AppConfig& cfg,
                                           SettingsActionResult& out) noexcept {
    if (edit_pl_card_ < 0 || !plugin_str_field_.IsFocused()) return false;
    const auto kr = plugin_str_field_.OnKeyDown(vk, mods);
    if (kr.submitted) (void)CommitPluginStringEdit(cfg, out);
    else if (kr.cancelled) { CancelPluginStringEdit(); out.focus_changed = out.needs_redraw = true; }
    else if (kr.needs_redraw) out.needs_redraw = true;
    return true;
}

bool SettingsView::HandlePluginDropdownWheel(float delta_y, float dpi, SettingsActionResult& out) noexcept {
    if (open_pl_enum_card_ < 0 || open_pl_enum_param_ < 0) return false;
    const auto& pr = plugin_cards_[static_cast<size_t>(open_pl_enum_card_)].params[static_cast<size_t>(open_pl_enum_param_)];
    const float s = (dpi > 0.25f) ? dpi : 1.0f, pad = DpToPx(4.0f, s), item_h = DpToPx(26.0f, s);
    const Rect pop = ComputeEnumPopupRect(panel_rect_, pl_enum_anchor_, pr.enum_options.size(), s);
    const int32_t max_vis = static_cast<int32_t>(std::max(1.0f, std::floor((pop.h - pad * 2.0f) / item_h)));
    const int32_t max_off = std::max(0, static_cast<int32_t>(pr.enum_options.size()) - max_vis);
    const int32_t step = (delta_y > 0.0f) ? -2 : ((delta_y < 0.0f) ? 2 : 0);
    dropdown_scroll_off_ = std::clamp(dropdown_scroll_off_ + step, 0, max_off);
    out.needs_redraw = true;
    return true;
}

} // namespace qv::ui
