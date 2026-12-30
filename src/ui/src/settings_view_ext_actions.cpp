#include "qv_ui/settings_view.h"
#include "qv_core/hotkey_table.h"
#include "qv_core/mouse_gesture_table.h"
#include "qv_core/plugin_host.h"
#include "qv_core/str_util.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cstring>

namespace qv::ui {

namespace {

bool ContainsAsciiFold(std::string_view hay, std::string_view needle) noexcept {
    if (needle.empty()) return true;
    if (hay.size() < needle.size()) return false;
    auto low = [](char c) noexcept {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    };
    for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        bool ok = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            const unsigned char hc = static_cast<unsigned char>(hay[i + j]), nc = static_cast<unsigned char>(needle[j]);
            if ((hc < 128u && nc < 128u) ? (low(static_cast<char>(hc)) != low(static_cast<char>(nc))) : (hc != nc)) { ok = false; break; }
        }
        if (ok) return true;
    }
    return false;
}

bool IsClickTrigLocal(uint8_t trig) noexcept {
    return !qv::core::IsMouseDragTrigger(trig) && !qv::core::IsMouseWheelTrigger(trig);
}

} // namespace

void SettingsView::RefreshExtBindableCommands(const qv::core::AppConfig& cfg) noexcept {
    ext_bindable_cmds_.clear();
    if (!plugin_host_) return;
    for (const auto& p : plugin_host_->Plugins()) {
        if (p.incompatible_abi) continue;
        if (const auto* pc = cfg.FindPluginConfig(p.id); pc && !pc->enabled) continue;
        for (const auto& c : p.commands) {
            if (!c.bindable || c.id.empty()) continue;
            ExtBindableCmd e{};
            e.command_id = c.id;
            e.title_utf8 = !c.title_utf8.empty() ? c.title_utf8 : c.id;
            e.icon_id = c.icon_id;
            ext_bindable_cmds_.push_back(std::move(e));
        }
    }
}

std::string_view SettingsView::ResolveExtHotkeyActionId(int32_t schema_idx) const noexcept {
    const int32_t base = static_cast<int32_t>(GetSettingsSchema().size());
    if (schema_idx < base) return {};
    const size_t idx = static_cast<size_t>(schema_idx - base);
    return (idx < ext_bindable_cmds_.size()) ? std::string_view(ext_bindable_cmds_[idx].command_id)
                                             : std::string_view{};
}

void SettingsView::AppendExtHotkeyLayoutRows(bool searching, std::string_view query,
                                             float dpi_scale, float& y_cur) noexcept {
    if (ext_bindable_cmds_.empty()) return;
    const float s = (dpi_scale > 0.25f) ? dpi_scale : 1.0f;
    const int32_t base = static_cast<int32_t>(GetSettingsSchema().size());
    const float rh = DpToPx(kRowHeightDp, s);
    const float ch = DpToPx(26.0f, s);
    const float cw = std::min(DpToPx(290.0f, s), std::max(DpToPx(140.0f, s), content_rect_.w * 0.54f));
    const float rd = DpToPx(22.0f, s);
    for (size_t i = 0; i < ext_bindable_cmds_.size(); ++i) {
        const auto& ec = ext_bindable_cmds_[i];
        if (searching &&
            !ContainsAsciiFold(ec.title_utf8, query) &&
            !ContainsAsciiFold(ec.command_id, query)) {
            continue;
        }
        LayoutRow lr{};
        lr.schema_idx = base + static_cast<int32_t>(i);
        lr.is_search_result = searching;
        lr.row_rect = Rect{content_rect_.x, y_cur, content_rect_.w, rh};
        lr.ctrl_rect = Rect{lr.row_rect.Right() - cw - DpToPx(8.0f, s), lr.row_rect.CenterY() - ch * 0.5f, cw, ch};
        lr.reset_rect = Rect{lr.ctrl_rect.x - DpToPx(6.0f, s) - rd, lr.row_rect.CenterY() - rd * 0.5f, rd, rd};
        rows_.push_back(lr);
        y_cur += rh;
    }
}

void SettingsView::EmitExtHotkeyRow(qv::rhi::ISdfUiBatcher& b, const UiTokens& tok,
                                    const LayoutRow& lr, const qv::core::AppConfig& cfg) noexcept {
    const int32_t base = static_cast<int32_t>(GetSettingsSchema().size());
    const size_t idx = static_cast<size_t>(lr.schema_idx - base);
    if (idx >= ext_bindable_cmds_.size()) return;
    const auto& ec = ext_bindable_cmds_[idx];
    const float s = tok.dpi_scale;
    const float body_px = tok.font_body_dip * s;
    const bool row_hov = (hover_row_schema_ == lr.schema_idx);
    const bool ctrl_hov = (hover_ctrl_schema_ == lr.schema_idx);
    if (row_hov) {
        qv::rhi::SdfPrimitive p{}; lr.row_rect.ToArray(p.rect);
        p.corner_radius = DpToPx(8.0f, s); p.squircle_n = 2.0f;
        p.fill_rgba8 = ScaleColorAlpha(tok.bg_hover, 0.50f); b.PushPrimitive(p);
    }
    const float lbl_x = lr.row_rect.x + DpToPx(8.0f, s);
    const auto* hr = qv::core::FindHotkeyRuleByAction(cfg.hotkey_rules, ec.command_id);
    const bool has_bound = (hr != nullptr && hr->vk != 0u);
    const Rect rst = has_bound ? lr.reset_rect : Rect{};
    const float max_lbl_r = rst.Empty() ? (lr.ctrl_rect.x - DpToPx(10.0f, s)) : (rst.x - DpToPx(6.0f, s));
    const float max_lbl_w = std::max(24.0f, max_lbl_r - lbl_x);
    const float ly = lr.is_search_result ? (lr.row_rect.y + DpToPx(5.0f, s)) : (lr.row_rect.CenterY() - body_px * 0.65f);
    b.PushTextRun(ec.title_utf8, lbl_x, ly, max_lbl_w, body_px, tok.fg_normal, tok.locale_bcp47, false);
    if (lr.is_search_result) {
        b.PushTextRun(GetString(tok.resolved_language, StringId::Settings_Tab_Shortcuts),
                      lbl_x, lr.row_rect.y + DpToPx(21.0f, s), max_lbl_w, DpToPx(10.0f, s), tok.fg_muted, tok.locale_bcp47, false);
    }
    if (!rst.Empty()) {
        const bool rhov = (hover_reset_schema_ == lr.schema_idx);
        if (rhov) {
            qv::rhi::SdfPrimitive rp{}; rst.ToArray(rp.rect);
            rp.corner_radius = rst.h * 0.5f; rp.squircle_n = 2.0f; rp.fill_rgba8 = tok.bg_hover; b.PushPrimitive(rp);
        }
        const Rect ic = CenterIn(rst, DpToPx(12.0f, s), DpToPx(12.0f, s));
        (void)b.PushVectorIcon("transform.rotate_left", ic.x, ic.y, ic.w, rhov ? tok.accent_text_primary : tok.fg_muted);
    }

    SettingControlDesc synth{};
    synth.kind = SettingControlKind::HotkeyBind;
    synth.domain_mask = qv::core::kDomControls;
    synth.unit_suffix = ec.command_id;
    EmitHotkeyBindPill(b, tok, lr.schema_idx, synth, lr.ctrl_rect, rst, cfg, ctrl_hov);
}

void SettingsView::HandleExtHotkeyRowClick(float x, float y, const LayoutRow& lr,
                                           qv::core::AppConfig& cfg,
                                           SettingsActionResult& out) noexcept {
    const std::string_view act = ResolveExtHotkeyActionId(lr.schema_idx);
    if (act.empty()) return;
    if (!lr.reset_rect.Empty() && lr.reset_rect.Contains(x, y)) {
        const auto res = qv::core::SetHotkeyBinding(cfg.hotkey_rules, act, 0u, 0u);
        if (res.changed) {
            out.config_changed = true;
            out.dirty_domain_mask |= qv::core::kDomControls;
        }
        out.needs_redraw = true;
        return;
    }
    if (lr.ctrl_rect.Contains(x, y)) {
        SettingControlDesc synth{};
        synth.kind = SettingControlKind::HotkeyBind;
        synth.domain_mask = qv::core::kDomControls;
        synth.unit_suffix = act;
        HandleHotkeyBindClick(x, y, lr.schema_idx, synth, lr.ctrl_rect, cfg, out);
    }
}

int32_t SettingsView::TotalWheelOptionCount() const noexcept {
    return static_cast<int32_t>(GetGestureCommandOptions().size() + ext_bindable_cmds_.size());
}

std::string_view SettingsView::WheelOptionKeyAt(int32_t idx) const noexcept {
    const auto base = GetGestureCommandOptions();
    if (idx < 0) return {};
    if (static_cast<size_t>(idx) < base.size()) return base[static_cast<size_t>(idx)].value_key;
    const size_t ei = static_cast<size_t>(idx) - base.size();
    return (ei < ext_bindable_cmds_.size()) ? std::string_view(ext_bindable_cmds_[ei].command_id) : std::string_view{};
}

std::string_view SettingsView::WheelOptionLabelAt(Language lang, int32_t idx) const noexcept {
    const auto base = GetGestureCommandOptions();
    if (idx < 0) return {};
    if (static_cast<size_t>(idx) < base.size()) return ResolveOptionLabel(lang, base[static_cast<size_t>(idx)]);
    const size_t ei = static_cast<size_t>(idx) - base.size();
    return (ei < ext_bindable_cmds_.size()) ? std::string_view(ext_bindable_cmds_[ei].title_utf8) : std::string_view{};
}

std::string_view SettingsView::FindExtCommandLabel(std::string_view action_key) const noexcept {
    for (const auto& ec : ext_bindable_cmds_) {
        if (ec.command_id == action_key) return ec.title_utf8;
    }
    return {};
}

std::string_view SettingsView::FindExtCommandIcon(std::string_view action_key) const noexcept {
    for (const auto& ec : ext_bindable_cmds_) {
        if (ec.command_id == action_key) return ec.icon_id;
    }
    return {};
}

int32_t SettingsView::FindWheelOptionIndexEx(std::string_view action_key) const noexcept {
    const auto base = GetGestureCommandOptions();
    for (size_t i = 0; i < base.size(); ++i) {
        if (base[i].value_key == action_key) return static_cast<int32_t>(i);
    }
    for (size_t i = 0; i < ext_bindable_cmds_.size(); ++i) {
        if (ext_bindable_cmds_[i].command_id == action_key) return static_cast<int32_t>(base.size() + i);
    }
    return 0;
}

int32_t SettingsView::MouseActionOptionCountEx(uint8_t trig) const noexcept {
    const auto base = qv::core::IsMouseDragTrigger(trig) ? qv::core::DragMouseActionIds()
                    : qv::core::IsMouseWheelTrigger(trig) ? qv::core::WheelMouseActionIds()
                                                          : qv::core::ClickMouseActionIds();
    return static_cast<int32_t>(base.size() + (IsClickTrigLocal(trig) ? ext_bindable_cmds_.size() : 0u));
}

std::string_view SettingsView::MouseActionOptionKeyAt(uint8_t trig, int32_t idx) const noexcept {
    const auto base = qv::core::IsMouseDragTrigger(trig) ? qv::core::DragMouseActionIds()
                    : qv::core::IsMouseWheelTrigger(trig) ? qv::core::WheelMouseActionIds()
                                                          : qv::core::ClickMouseActionIds();
    if (idx < 0) return {};
    if (static_cast<size_t>(idx) < base.size()) return base[static_cast<size_t>(idx)];
    if (!IsClickTrigLocal(trig)) return {};
    const size_t ei = static_cast<size_t>(idx) - base.size();
    return (ei < ext_bindable_cmds_.size()) ? std::string_view(ext_bindable_cmds_[ei].command_id) : std::string_view{};
}

} // namespace qv::ui
