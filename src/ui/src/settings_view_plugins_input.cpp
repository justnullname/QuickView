#include "qv_ui/settings_view.h"
#include "qv_core/plugin_host.h"
#include "qv_ui/widgets.h"
#include "qvx_processor.h"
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

bool MatchesPresetCsv(std::string_view filter_csv, std::string_view active_preset) noexcept {
    if (filter_csv.empty()) return true;
    if (active_preset.empty()) return false;
    size_t pos = 0u;
    while (pos < filter_csv.size()) {
        const size_t comma = filter_csv.find(',', pos);
        std::string_view tok = (comma == std::string_view::npos)
                                   ? filter_csv.substr(pos)
                                   : filter_csv.substr(pos, comma - pos);
        while (!tok.empty() && tok.front() == ' ') tok.remove_prefix(1u);
        while (!tok.empty() && tok.back() == ' ') tok.remove_suffix(1u);
        if (tok == active_preset) return true;
        if (comma == std::string_view::npos) break;
        pos = comma + 1u;
    }
    return false;
}

} // namespace

void SettingsView::PopulatePluginCardParams(PluginCardState& cs, Language lang) noexcept {
    cs.params.clear();
    if (!plugin_host_) return;

    std::vector<qv::core::PluginPresetReflect> presets;
    qv::core::PluginSlotCaps caps{};
    (void)plugin_host_->QueryPluginPresets(cs.plugin_id, presets, &caps);

    std::vector<qv::core::PluginParamReflect> native;
    (void)plugin_host_->QueryPluginParams(cs.plugin_id, native);

    bool added_host_rows = false;
    // Universal Model / Preset selector for ANY Processor / Analyzer / Indexer plugin.
    if (!presets.empty()) {
        qv::core::PluginParamReflect pr{};
        pr.id = "__active_preset";
        pr.label_utf8 = std::string(GetString(lang, StringId::Settings_Label_SrModel));
        pr.type = QVX_PARAM_TYPE_ENUM;
        pr.binding = qv::core::PluginParamBinding::ActivePreset;
        pr.enum_default = 0;
        const std::string_view not_inst = GetString(lang, StringId::Settings_Label_PluginNotInstalled);
        for (size_t i = 0u; i < presets.size(); ++i) {
            std::string lbl = presets[i].display_name_utf8;
            if (!presets[i].is_installed && !not_inst.empty()) {
                lbl += " (";
                lbl.append(not_inst);
                lbl += ")";
            }
            pr.enum_options.push_back({static_cast<int32_t>(i), std::move(lbl)});
            pr.enum_keys.push_back(presets[i].preset_id);
        }
        cs.params.push_back(std::move(pr));
        added_host_rows = true;
    }

    // Native QVX_ParamDesc reflected parameters (BOOL/INT/FLOAT/ENUM/STRING/ACTION + visible_if).
    const std::string param_grp(GetString(lang, StringId::Settings_Header_PluginParams));
    for (auto& pr : native) {
        if (added_host_rows && pr.group_utf8.empty()) pr.group_utf8 = param_grp;
        cs.params.push_back(std::move(pr));
    }
}

namespace {

bool EvalSingleVisibleIfClause(const qv::core::AppConfig& cfg,
                               std::string_view plugin_id,
                               const std::vector<qv::core::PluginParamReflect>& all_params,
                               std::string_view clause) noexcept {
    while (!clause.empty() && clause.front() == ' ') clause.remove_prefix(1u);
    while (!clause.empty() && clause.back() == ' ') clause.remove_suffix(1u);
    if (clause.empty()) return true;
    bool negate = false;
    size_t op = clause.find("!=");
    size_t op_len = 2u;
    if (op != std::string_view::npos) {
        negate = true;
    } else {
        op = clause.find('=');
        op_len = 1u;
    }
    if (op == std::string_view::npos) return true;
    std::string_view key = clause.substr(0u, op);
    std::string_view rhs = clause.substr(op + op_len);
    while (!key.empty() && key.back() == ' ') key.remove_suffix(1u);
    while (!rhs.empty() && rhs.front() == ' ') rhs.remove_prefix(1u);

    const qv::core::PluginParamReflect* target = nullptr;
    for (const auto& p : all_params) if (p.id == key) { target = &p; break; }
    if (!target) return true;

    bool eq = false;
    if (target->type == QVX_PARAM_TYPE_STRING) {
        std::string cur = target->str_default;
        (void)cfg.GetPluginParamString(plugin_id, key, cur);
        eq = (cur == rhs);
    } else {
        float def_v = (target->type == QVX_PARAM_TYPE_BOOL) ? (target->bool_default ? 1.0f : 0.0f)
                    : (target->type == QVX_PARAM_TYPE_INT)  ? static_cast<float>(target->int_default)
                    : (target->type == QVX_PARAM_TYPE_ENUM) ? static_cast<float>(target->enum_default)
                                                            : target->float_default;
        float cur = def_v;
        (void)cfg.GetPluginParamNumber(plugin_id, key, cur);
        const int32_t cur_i = static_cast<int32_t>(std::lround(cur));
        int32_t rhs_i = 0;
        if (rhs == "true") rhs_i = 1;
        else if (rhs == "false") rhs_i = 0;
        else {
            bool neg_n = false;
            size_t p = 0u;
            if (!rhs.empty() && rhs[0] == '-') { neg_n = true; p = 1u; }
            for (; p < rhs.size() && rhs[p] >= '0' && rhs[p] <= '9'; ++p) rhs_i = rhs_i * 10 + (rhs[p] - '0');
            if (neg_n) rhs_i = -rhs_i;
        }
        eq = (cur_i == rhs_i);
    }
    return negate ? !eq : eq;
}

} // namespace

bool SettingsView::IsPluginParamVisible(const qv::core::AppConfig& cfg,
                                        std::string_view plugin_id,
                                        const std::vector<qv::core::PluginParamReflect>& all_params,
                                        const qv::core::PluginParamReflect& pr,
                                        std::string_view active_preset) noexcept {
    if (!MatchesPresetCsv(pr.visible_for_preset, active_preset)) return false;
    if (pr.visible_if.empty()) return true;
    size_t pos = 0u;
    while (pos < pr.visible_if.size()) {
        const size_t amp = pr.visible_if.find("&&", pos);
        const std::string_view part = (amp == std::string_view::npos)
                                          ? std::string_view(pr.visible_if).substr(pos)
                                          : std::string_view(pr.visible_if).substr(pos, amp - pos);
        if (!EvalSingleVisibleIfClause(cfg, plugin_id, all_params, part)) return false;
        if (amp == std::string_view::npos) break;
        pos = amp + 2u;
    }
    return true;
}

float SettingsView::ReadPluginParamNum(const qv::core::AppConfig& cfg,
                                       std::string_view plugin_id,
                                       const qv::core::PluginParamReflect& pr) noexcept {
    if (pr.binding == qv::core::PluginParamBinding::ActivePreset) {
        if (const auto* pc = cfg.FindPluginConfig(plugin_id); pc && !pc->active_preset.empty()) {
            for (size_t i = 0u; i < pr.enum_keys.size(); ++i) {
                if (pr.enum_keys[i] == pc->active_preset) return static_cast<float>(i);
            }
        }
        return static_cast<float>(pr.enum_default);
    }
    float val = (pr.type == QVX_PARAM_TYPE_BOOL) ? (pr.bool_default ? 1.0f : 0.0f)
              : (pr.type == QVX_PARAM_TYPE_INT)  ? static_cast<float>(pr.int_default)
              : (pr.type == QVX_PARAM_TYPE_ENUM) ? static_cast<float>(pr.enum_default)
                                                 : pr.float_default;
    (void)cfg.GetPluginParamNumber(plugin_id, pr.id, val);
    return val;
}

void SettingsView::WritePluginParamNum(qv::core::AppConfig& cfg,
                                       qv::core::IPluginHost* host,
                                       std::string_view plugin_id,
                                       const qv::core::PluginParamReflect& pr,
                                       float val) noexcept {
    if (pr.binding == qv::core::PluginParamBinding::ActivePreset) {
        const int32_t idx = static_cast<int32_t>(std::lround(val));
        if (idx >= 0 && static_cast<size_t>(idx) < pr.enum_keys.size()) {
            cfg.FindOrAddPluginConfig(plugin_id).active_preset = pr.enum_keys[static_cast<size_t>(idx)];
        }
        return;
    }
    cfg.SetPluginParamNumber(plugin_id, pr.id, val);
    if (host) (void)host->ApplyPluginParamNumber(plugin_id, pr.id, val);
}

bool SettingsView::IsPluginParamModified(const qv::core::AppConfig& cfg,
                                         std::string_view plugin_id,
                                         const qv::core::PluginParamReflect& pr) noexcept {
    if (pr.type == QVX_PARAM_TYPE_ACTION) return false;
    if (pr.binding == qv::core::PluginParamBinding::ActivePreset) {
        if (const auto* pc = cfg.FindPluginConfig(plugin_id); pc && !pc->active_preset.empty() && !pr.enum_keys.empty()) {
            const int32_t def_i = std::clamp<int32_t>(pr.enum_default, 0, static_cast<int32_t>(pr.enum_keys.size()) - 1);
            return pc->active_preset != pr.enum_keys[static_cast<size_t>(def_i)];
        }
        return false;
    }
    if (pr.type == QVX_PARAM_TYPE_STRING) {
        std::string cur = pr.str_default;
        return cfg.GetPluginParamString(plugin_id, pr.id, cur) && cur != pr.str_default;
    }
    float cur = 0.0f;
    if (!cfg.GetPluginParamNumber(plugin_id, pr.id, cur)) return false;
    const float def_v = (pr.type == QVX_PARAM_TYPE_BOOL) ? (pr.bool_default ? 1.0f : 0.0f)
                      : (pr.type == QVX_PARAM_TYPE_INT)  ? static_cast<float>(pr.int_default)
                      : (pr.type == QVX_PARAM_TYPE_ENUM) ? static_cast<float>(pr.enum_default)
                                                         : pr.float_default;
    return std::fabs(cur - def_v) > 0.0005f;
}

void SettingsView::ResetPluginParamToDefault(qv::core::AppConfig& cfg,
                                             qv::core::IPluginHost* host,
                                             std::string_view plugin_id,
                                             const qv::core::PluginParamReflect& pr) noexcept {
    if (pr.binding == qv::core::PluginParamBinding::ActivePreset) {
        if (!pr.enum_keys.empty()) {
            const int32_t def_i = std::clamp<int32_t>(pr.enum_default, 0, static_cast<int32_t>(pr.enum_keys.size()) - 1);
            cfg.FindOrAddPluginConfig(plugin_id).active_preset = pr.enum_keys[static_cast<size_t>(def_i)];
        }
        return;
    }
    if (pr.type == QVX_PARAM_TYPE_STRING) {
        cfg.SetPluginParamString(plugin_id, pr.id, pr.str_default);
        if (host) (void)host->ApplyPluginParamString(plugin_id, pr.id, pr.str_default);
        return;
    }
    const float def_v = (pr.type == QVX_PARAM_TYPE_BOOL) ? (pr.bool_default ? 1.0f : 0.0f)
                      : (pr.type == QVX_PARAM_TYPE_INT)  ? static_cast<float>(pr.int_default)
                      : (pr.type == QVX_PARAM_TYPE_ENUM) ? static_cast<float>(pr.enum_default)
                                                         : pr.float_default;
    WritePluginParamNum(cfg, host, plugin_id, pr, def_v);
}

void SettingsView::ClearPluginPopupState() noexcept {
    open_pl_enum_card_ = -1; open_pl_enum_param_ = -1; pl_enum_anchor_ = Rect{};
    drag_pl_card_ = -1; drag_pl_param_ = -1;
    hover_pl_bar_btn_ = -1; hover_pl_card_ = -1; hover_pl_param_ = -1;
    hover_pl_info_card_ = -1; hover_pl_info_param_ = -1;
    hover_pl_reset_card_ = -1; hover_pl_reset_param_ = -1;
    hover_pl_slider_sub_ = 0;
}

void SettingsView::CancelPluginStringEdit() noexcept {
    edit_pl_card_ = -1; edit_pl_param_ = -1;
    plugin_str_field_.SetFocused(false);
    plugin_str_field_.Clear();
}

bool SettingsView::CommitPluginStringEdit(qv::core::AppConfig& cfg, SettingsActionResult& out) noexcept {
    if (edit_pl_card_ < 0 || edit_pl_param_ < 0) return false;
    if (static_cast<size_t>(edit_pl_card_) < plugin_cards_.size()) {
        const auto& cs = plugin_cards_[static_cast<size_t>(edit_pl_card_)];
        if (static_cast<size_t>(edit_pl_param_) < cs.params.size()) {
            const auto& pr = cs.params[static_cast<size_t>(edit_pl_param_)];
            cfg.SetPluginParamString(cs.plugin_id, pr.id, plugin_str_field_.Text());
            if (plugin_host_) (void)plugin_host_->ApplyPluginParamString(cs.plugin_id, pr.id, plugin_str_field_.Text());
            out.config_changed = true; out.dirty_domain_mask |= qv::core::kDomPlugins;
        }
    }
    CancelPluginStringEdit();
    out.focus_changed = true; out.needs_redraw = true;
    return true;
}

bool SettingsView::HandlePluginListMove(float x, float y, float dpi, const Rect&,
                                        const qv::core::AppConfig&, SettingsActionResult& out) noexcept {
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    int32_t hb = -1, hc = -1, hp = -1, hic = -1, hip = -1, hrc = -1, hrp = -1;
    int8_t hsub = 0;
    if (pl_open_dir_rect_.Contains(x, y)) hb = 0;
    else if (pl_rescan_rect_.Contains(x, y)) hb = 1;
    else {
        for (size_t ci = 0; ci < plugin_cards_.size(); ++ci) {
            const auto& cs = plugin_cards_[ci];
            if (cs.enable_rect.Contains(x, y)) { hc = static_cast<int32_t>(ci); hp = -2; break; }
            if (cs.header_rect.Contains(x, y)) { hc = static_cast<int32_t>(ci); break; }
            if (cs.expanded) {
                for (size_t pi = 0; pi < cs.ctrl_rects.size(); ++pi) {
                    if (pi < cs.info_rects.size() && cs.info_rects[pi].Contains(x, y)) {
                        hic = static_cast<int32_t>(ci); hip = static_cast<int32_t>(pi); break;
                    }
                    if (pi < cs.reset_rects.size() && cs.reset_rects[pi].Contains(x, y)) {
                        hrc = static_cast<int32_t>(ci); hrp = static_cast<int32_t>(pi); break;
                    }
                    if (cs.ctrl_rects[pi].Contains(x, y)) {
                        hc = static_cast<int32_t>(ci); hp = static_cast<int32_t>(pi);
                        const auto& pr = cs.params[pi];
                        if (pr.type == QVX_PARAM_TYPE_INT || pr.type == QVX_PARAM_TYPE_FLOAT) {
                            const float sw = std::min(DpToPx(22.0f, s), cs.ctrl_rects[pi].w * 0.35f);
                            hsub = (x < cs.ctrl_rects[pi].x + sw) ? 1 : ((x > cs.ctrl_rects[pi].Right() - sw) ? 3 : 2);
                        }
                        break;
                    }
                }
                if (hc >= 0 || hic >= 0 || hrc >= 0) break;
            }
        }
    }
    if (hb != hover_pl_bar_btn_ || hc != hover_pl_card_ || hp != hover_pl_param_ ||
        hic != hover_pl_info_card_ || hip != hover_pl_info_param_ ||
        hrc != hover_pl_reset_card_ || hrp != hover_pl_reset_param_ || hsub != hover_pl_slider_sub_) {
        hover_pl_bar_btn_ = hb; hover_pl_card_ = hc; hover_pl_param_ = hp;
        hover_pl_info_card_ = hic; hover_pl_info_param_ = hip;
        hover_pl_reset_card_ = hrc; hover_pl_reset_param_ = hrp;
        hover_pl_slider_sub_ = hsub;
        out.needs_redraw = true;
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
    WritePluginParamNum(cfg, plugin_host_, cs.plugin_id, pr, val);
    out.config_changed = true; out.dirty_domain_mask |= qv::core::kDomPlugins; out.needs_redraw = true;
    return true;
}

bool SettingsView::HandlePluginListClick(float x, float y, float dpi, const Rect&,
                                         qv::core::AppConfig& cfg, SettingsActionResult& out) noexcept {
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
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
    const auto& descs = plugin_host_->Plugins();
    for (size_t ci = 0; ci < plugin_cards_.size(); ++ci) {
        auto& cs = plugin_cards_[ci];
        const bool is_incompat = (ci < descs.size() && descs[ci].incompatible_abi);
        if (cs.enable_rect.Contains(x, y)) {
            if (is_incompat) return true;
            auto& entry = cfg.FindOrAddPluginConfig(cs.plugin_id);
            entry.enabled = !entry.enabled;
            out.config_changed = true;
            out.dirty_domain_mask |= qv::core::kDomPlugins;
            out.needs_redraw = true;
            return true;
        }
        if (cs.header_rect.Contains(x, y)) {
            if (is_incompat) return true;
            if (!cs.expanded) {
                (void)plugin_host_->EnsurePluginLoaded(cs.plugin_id);
                const Language lang = (last_placeholder_lang_ != Language::Auto) ? last_placeholder_lang_ : Language::EnUs;
                PopulatePluginCardParams(cs, lang);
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
            if (pi < cs.reset_rects.size() && cs.reset_rects[pi].Contains(x, y)) {
                ResetPluginParamToDefault(cfg, plugin_host_, cs.plugin_id, cs.params[pi]);
                out.config_changed = true; out.dirty_domain_mask |= qv::core::kDomPlugins; out.needs_redraw = true;
                return true;
            }
            if (!cs.ctrl_rects[pi].Contains(x, y)) continue;
            const auto& pr = cs.params[pi];
            if (pr.type == QVX_PARAM_TYPE_BOOL) {
                const float val = ReadPluginParamNum(cfg, cs.plugin_id, pr);
                WritePluginParamNum(cfg, plugin_host_, cs.plugin_id, pr, (val >= 0.5f) ? 0.0f : 1.0f);
                out.config_changed = true; out.dirty_domain_mask |= qv::core::kDomPlugins; out.needs_redraw = true;
            } else if (pr.type == QVX_PARAM_TYPE_INT || pr.type == QVX_PARAM_TYPE_FLOAT) {
                const float sw = std::min(DpToPx(22.0f, s), cs.ctrl_rects[pi].w * 0.35f);
                const bool is_i = (pr.type == QVX_PARAM_TYPE_INT);
                const float mn = is_i ? static_cast<float>(pr.int_min) : pr.float_min;
                const float mx = is_i ? static_cast<float>(pr.int_max) : pr.float_max;
                const float st = is_i ? static_cast<float>(std::max<int32_t>(1, pr.int_step)) : std::max(0.001f, pr.float_step);
                if (x < cs.ctrl_rects[pi].x + sw || x > cs.ctrl_rects[pi].Right() - sw) {
                    const float dir = (x < cs.ctrl_rects[pi].x + sw) ? -1.0f : 1.0f;
                    float nv = std::clamp(ReadPluginParamNum(cfg, cs.plugin_id, pr) + dir * st, mn, mx);
                    if (is_i) nv = std::round(nv);
                    WritePluginParamNum(cfg, plugin_host_, cs.plugin_id, pr, nv);
                    out.config_changed = true; out.dirty_domain_mask |= qv::core::kDomPlugins; out.needs_redraw = true;
                } else {
                    drag_pl_card_ = static_cast<int32_t>(ci); drag_pl_param_ = static_cast<int32_t>(pi);
                    drag_pl_rect_ = cs.ctrl_rects[pi];
                    (void)HandlePluginSliderDrag(x, cfg, out);
                }
            } else if (pr.type == QVX_PARAM_TYPE_ENUM) {
                open_pl_enum_card_ = static_cast<int32_t>(ci); open_pl_enum_param_ = static_cast<int32_t>(pi);
                pl_enum_anchor_ = cs.ctrl_rects[pi]; dropdown_scroll_off_ = 0; hover_dropdown_opt_ = 0;
                out.needs_redraw = true;
            } else if (pr.type == QVX_PARAM_TYPE_ACTION) {
                if (plugin_host_ && plugin_host_->ExecuteContributedCommand(cs.plugin_id, pr.id, "{}") == QVX_E_NOTIMPL) {
                    (void)plugin_host_->ApplyPluginParamNumber(cs.plugin_id, pr.id, 1.0f);
                }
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
            WritePluginParamNum(cfg, plugin_host_, cs.plugin_id, pr, nv);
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
        WritePluginParamNum(cfg, plugin_host_, cs.plugin_id, pr, nv);
        open_pl_enum_card_ = -1; open_pl_enum_param_ = -1;
        out.config_changed = true; out.dirty_domain_mask |= qv::core::kDomPlugins; out.needs_redraw = true;
    }
    return true;
}

bool SettingsView::HandlePluginListKeyDown(uint32_t vk, uint8_t mods, qv::core::AppConfig& cfg,
                                           SettingsActionResult& out) noexcept {
    if (edit_pl_card_ < 0 || !plugin_str_field_.IsFocused()) return false;
    const auto kr = plugin_str_field_.OnKeyDown(vk, mods);
    if (kr.submitted) return CommitPluginStringEdit(cfg, out);
    if (kr.cancelled) { CancelPluginStringEdit(); out.focus_changed = true; out.needs_redraw = true; return true; }
    if (kr.needs_redraw) out.needs_redraw = true;
    return kr.consumed;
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
