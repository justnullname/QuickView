#include "qv_ui/settings_view.h"
#include "qv_core/mouse_gesture_table.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cmath>

namespace qv::ui {

namespace {

constexpr uint32_t kVkReturn = 0x0Du;
constexpr uint32_t kVkEscape = 0x1Bu;
constexpr uint32_t kVkUp = 0x26u;
constexpr uint32_t kVkDown = 0x28u;
constexpr float kBarHeightDp = 38.0f;
constexpr float kRuleRowHeightDp = 36.0f;
constexpr uint8_t kTriggerOrder[] = {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 11u, 12u, 13u, 14u};

void PushFlatPill(qv::rhi::ISdfUiBatcher& b, const Rect& r, float radius,
                  uint32_t fill, uint32_t border = 0u, float bw = 0.0f,
                  const Rect* clip = nullptr) noexcept {
    if (r.Empty()) return;
    qv::rhi::SdfPrimitive p{};
    r.ToArray(p.rect);
    p.corner_radius = std::min(radius, std::min(r.w, r.h) * 0.5f);
    p.squircle_n = 2.0f;
    p.fill_rgba8 = fill;
    p.border_rgba8 = border;
    p.border_width = bw;
    p.glass_strength = 0.0f;
    if (clip && !clip->Empty()) clip->ToBoundsArray(p.clip_rect);
    b.PushPrimitive(p);
}

std::string_view ModLabel(Language lang, uint8_t mod) noexcept {
    switch (static_cast<qv::core::MouseMod>(mod)) {
        case qv::core::MouseMod::Ctrl:       return "Ctrl";
        case qv::core::MouseMod::Shift:      return "Shift";
        case qv::core::MouseMod::Alt:        return "Alt";
        case qv::core::MouseMod::HoldLeft:   return GetString(lang, StringId::MouseMod_HoldLeft);
        case qv::core::MouseMod::HoldRight:  return GetString(lang, StringId::MouseMod_HoldRight);
        case qv::core::MouseMod::HoldMiddle: return GetString(lang, StringId::MouseMod_HoldMiddle);
        case qv::core::MouseMod::HoldX1:     return GetString(lang, StringId::MouseMod_HoldX1);
        case qv::core::MouseMod::HoldX2:     return GetString(lang, StringId::MouseMod_HoldX2);
        default:                             return GetString(lang, StringId::MouseMod_None);
    }
}

std::string_view TriggerLabel(Language lang, uint8_t trig) noexcept {
    switch (static_cast<qv::core::MouseTrig>(trig)) {
        case qv::core::MouseTrig::LeftDrag:        return GetString(lang, StringId::MouseTrig_LeftDrag);
        case qv::core::MouseTrig::MiddleDrag:      return GetString(lang, StringId::MouseTrig_MiddleDrag);
        case qv::core::MouseTrig::RightDrag:       return GetString(lang, StringId::MouseTrig_RightDrag);
        case qv::core::MouseTrig::LeftDblClick:    return GetString(lang, StringId::MouseTrig_LeftDblClick);
        case qv::core::MouseTrig::MiddleClick:     return GetString(lang, StringId::MouseTrig_MiddleClick);
        case qv::core::MouseTrig::RightClick:      return GetString(lang, StringId::MouseTrig_RightClick);
        case qv::core::MouseTrig::X1Click:         return GetString(lang, StringId::MouseTrig_X1Click);
        case qv::core::MouseTrig::X2Click:         return GetString(lang, StringId::MouseTrig_X2Click);
        case qv::core::MouseTrig::VerticalWheel:   return GetString(lang, StringId::MouseTrig_VerticalWheel);
        case qv::core::MouseTrig::HorizontalWheel: return GetString(lang, StringId::MouseTrig_HorizontalWheel);
        case qv::core::MouseTrig::LeftClick:       return GetString(lang, StringId::MouseTrig_LeftClick);
        case qv::core::MouseTrig::X1Drag:          return GetString(lang, StringId::MouseTrig_X1Drag);
        case qv::core::MouseTrig::X2Drag:          return GetString(lang, StringId::MouseTrig_X2Drag);
        case qv::core::MouseTrig::LeftRightChord:  return GetString(lang, StringId::MouseTrig_LeftRightChord);
        default:                                   return GetString(lang, StringId::MouseTrig_VerticalWheel);
    }
}

std::string_view MouseActionLabel(Language lang, std::string_view id) noexcept {
    if (id.empty()) return GetString(lang, StringId::Settings_Option_Unbound);
    if (id == "core.mouse.window_drag")       return GetString(lang, StringId::MouseAct_WindowDrag);
    if (id == "core.mouse.smart_drag")        return GetString(lang, StringId::MouseAct_SmartDrag);
    if (id == "core.mouse.pan")               return GetString(lang, StringId::MouseAct_PanImage);
    if (id == "core.mouse.zoom")              return GetString(lang, StringId::MouseAct_Zoom);
    if (id == "core.mouse.gesture_wheel")     return GetString(lang, StringId::Settings_Group_GestureWheel);
    if (id == "core.mouse.navigate")          return GetString(lang, StringId::MouseAct_Navigate);
    if (id == "core.mouse.zoom_lock_window")  return GetString(lang, StringId::MouseAct_ZoomLockWin);
    if (id == "core.mouse.adjust_zoom_speed") return GetString(lang, StringId::MouseAct_ZoomSpeed);
    if (id == "core.mouse.context_menu")      return GetString(lang, StringId::MouseAct_ContextMenu);
    if (id == "core.view.smart_zoom")         return GetString(lang, StringId::MouseAct_SmartZoom);
    if (id == "core.sys.exit")                return GetString(lang, StringId::Context_Exit);
    const std::string_view lbl = ResolveGestureActionLabel(lang, id);
    return lbl.empty() ? id : lbl;
}

std::string_view PresetLabel(Language lang, int32_t preset) noexcept {
    switch (preset) {
        case 0:  return GetString(lang, StringId::Settings_Gesture_Preset_Default);
        case 1:  return GetString(lang, StringId::Settings_Gesture_Preset_Standard);
        case 2:  return GetString(lang, StringId::Settings_Gesture_Preset_Browser);
        default: return GetString(lang, StringId::Settings_Option_Custom);
    }
}

std::span<const std::string_view> ActionListForTrigger(uint8_t trig) noexcept {
    if (qv::core::IsMouseDragTrigger(trig)) return qv::core::DragMouseActionIds();
    if (qv::core::IsMouseWheelTrigger(trig)) return qv::core::WheelMouseActionIds();
    return qv::core::ClickMouseActionIds();
}

bool IsRuleDuplicateConflict(const std::vector<qv::core::MouseGestureRule>& rules, size_t idx) noexcept {
    if (idx >= rules.size()) return false;
    const auto& a = rules[idx];
    const uint8_t ma = qv::core::GetMouseRuleModMask(a);
    for (size_t j = 0; j < rules.size(); ++j) {
        if (j == idx) continue;
        if (rules[j].trigger == a.trigger && qv::core::GetMouseRuleModMask(rules[j]) == ma) return true;
    }
    return false;
}

struct BarRects { Rect preset_dd, reset_btn, add_btn; };

BarRects LayoutGestureBar(const Rect& row_rect, const Rect& content_rect, float s) noexcept {
    const float h = DpToPx(26.0f, s);
    const float top_y = std::max(row_rect.y, content_rect.y + DpToPx(4.0f, s));
    const float cy = top_y + DpToPx(kBarHeightDp * 0.5f, s) - h * 0.5f;
    const float add_w = DpToPx(104.0f, s), rst_w = DpToPx(98.0f, s), gap = DpToPx(6.0f, s);
    const Rect add_btn{row_rect.Right() - DpToPx(8.0f, s) - add_w, cy, add_w, h};
    const Rect reset_btn{add_btn.x - gap - rst_w, cy, rst_w, h};
    const float pw = std::clamp(reset_btn.x - row_rect.x - DpToPx(14.0f, s), DpToPx(100.0f, s), DpToPx(210.0f, s));
    const Rect preset_dd{row_rect.x + DpToPx(4.0f, s), cy, pw, h};
    return {preset_dd, reset_btn, add_btn};
}

size_t CollectCompatMods(const qv::core::MouseGestureRule& rule, int32_t col, uint8_t out_mods[9]) noexcept {
    const bool adding = (col == 5);
    const uint8_t other = (col == 0) ? rule.mod2 : rule.mod1;
    size_t n = 0u;
    for (uint8_t m = adding ? 1u : 0u; m < static_cast<uint8_t>(qv::core::MouseMod::Count); ++m) {
        if (m != 0u && m == other) continue;
        if (adding && (m == rule.mod1 || m == rule.mod2)) continue;
        if (!qv::core::IsMouseModCompatibleWithTrigger(m, rule.trigger)) continue;
        out_mods[n++] = m;
    }
    return n;
}

void ApplyGestureOptionPick(qv::core::AppConfig& cfg, bool is_preset, int32_t rule_idx,
                            int32_t col, int32_t pick) noexcept {
    if (is_preset) {
        if (pick >= 0 && pick <= 2) {
            qv::core::PopulateMouseGesturePreset(static_cast<qv::core::MouseGesturePreset>(pick), cfg.mouse_gestures);
        }
        return;
    }
    if (rule_idx < 0 || static_cast<size_t>(rule_idx) >= cfg.mouse_gestures.size()) return;
    auto& r = cfg.mouse_gestures[static_cast<size_t>(rule_idx)];
    if (col == 0 || col == 1 || col == 5) {
        uint8_t mods[9]{};
        const size_t cnt = CollectCompatMods(r, col, mods);
        if (pick < 0 || static_cast<size_t>(pick) >= cnt) return;
        const uint8_t chosen = mods[static_cast<size_t>(pick)];
        if (col == 0) r.mod1 = chosen;
        else if (col == 1) r.mod2 = chosen;
        else if (r.mod1 == 0u) r.mod1 = chosen;
        else if (r.mod2 == 0u) r.mod2 = chosen;
        qv::core::NormalizeMouseGestureRule(r);
    } else if (col == 2) {
        if (pick < 0 || static_cast<size_t>(pick) >= std::size(kTriggerOrder)) return;
        r.trigger = kTriggerOrder[static_cast<size_t>(pick)];
        if (!qv::core::IsMouseModCompatibleWithTrigger(r.mod1, r.trigger)) r.mod1 = 0u;
        if (!qv::core::IsMouseModCompatibleWithTrigger(r.mod2, r.trigger)) r.mod2 = 0u;
        if (!qv::core::IsMouseActionCompatibleWithTrigger(r.action_id, r.trigger)) r.action_id.clear();
        qv::core::NormalizeMouseGestureRule(r);
    } else if (col == 3) {
        const auto acts = ActionListForTrigger(r.trigger);
        if (pick >= 0 && static_cast<size_t>(pick) < acts.size()) r.action_id.assign(acts[static_cast<size_t>(pick)]);
    }
}

int32_t CurrentGestureOptionIndex(const qv::core::AppConfig& cfg, bool is_preset,
                                  int32_t rule_idx, int32_t col) noexcept {
    if (is_preset) return qv::core::DetectMouseGesturePreset(cfg.mouse_gestures);
    if (rule_idx < 0 || static_cast<size_t>(rule_idx) >= cfg.mouse_gestures.size()) return 0;
    const auto& r = cfg.mouse_gestures[static_cast<size_t>(rule_idx)];
    if (col == 5) return 0;
    if (col == 0 || col == 1) {
        uint8_t mods[9]{};
        const size_t cnt = CollectCompatMods(r, col, mods);
        const uint8_t cur = (col == 0) ? r.mod1 : r.mod2;
        for (size_t i = 0; i < cnt; ++i) if (mods[i] == cur) return static_cast<int32_t>(i);
        return 0;
    }
    if (col == 2) {
        for (size_t i = 0; i < std::size(kTriggerOrder); ++i) {
            if (kTriggerOrder[i] == r.trigger) return static_cast<int32_t>(i);
        }
        return 0;
    }
    const auto acts = ActionListForTrigger(r.trigger);
    for (size_t i = 0; i < acts.size(); ++i) if (acts[i] == r.action_id) return static_cast<int32_t>(i);
    return 0;
}

std::string_view GestureOptionLabel(Language lang, const qv::core::AppConfig& cfg, bool is_preset,
                                    int32_t rule_idx, int32_t col, int32_t idx) noexcept {
    if (is_preset) return PresetLabel(lang, idx);
    if (rule_idx < 0 || static_cast<size_t>(rule_idx) >= cfg.mouse_gestures.size()) return {};
    const auto& r = cfg.mouse_gestures[static_cast<size_t>(rule_idx)];
    if (col == 0 || col == 1 || col == 5) {
        uint8_t mods[9]{};
        const size_t cnt = CollectCompatMods(r, col, mods);
        return (idx >= 0 && static_cast<size_t>(idx) < cnt) ? ModLabel(lang, mods[static_cast<size_t>(idx)]) : std::string_view{};
    }
    if (col == 2) {
        return (idx >= 0 && static_cast<size_t>(idx) < std::size(kTriggerOrder))
                   ? TriggerLabel(lang, kTriggerOrder[static_cast<size_t>(idx)]) : std::string_view{};
    }
    const auto acts = ActionListForTrigger(r.trigger);
    return (idx >= 0 && static_cast<size_t>(idx) < acts.size())
               ? MouseActionLabel(lang, acts[static_cast<size_t>(idx)]) : std::string_view{};
}

} // namespace

void SettingsView::ClearGesturePopupState() noexcept {
    open_gesture_preset_dd_ = false;
    open_gesture_rule_ = -1;
    open_gesture_col_ = -1;
    hover_gesture_bar_btn_ = -1;
    hover_gesture_rule_ = -1;
    hover_gesture_col_ = -1;
}

float SettingsView::ComputeMouseGestureListHeight(float dpi_scale, const qv::core::AppConfig& cfg) const noexcept {
    const float s = (dpi_scale > 0.25f) ? dpi_scale : 1.0f;
    return DpToPx(kBarHeightDp + 6.0f, s) +
           static_cast<float>(std::max<size_t>(1u, cfg.mouse_gestures.size())) * DpToPx(kRuleRowHeightDp, s);
}

int32_t SettingsView::CountGestureDropdownOptions(const qv::core::AppConfig& cfg) const noexcept {
    if (open_gesture_preset_dd_) return 3;
    if (open_gesture_rule_ < 0 || static_cast<size_t>(open_gesture_rule_) >= cfg.mouse_gestures.size()) return 0;
    const auto& r = cfg.mouse_gestures[static_cast<size_t>(open_gesture_rule_)];
    if (open_gesture_col_ == 0 || open_gesture_col_ == 1 || open_gesture_col_ == 5) {
        uint8_t mods[9]{};
        return static_cast<int32_t>(CollectCompatMods(r, open_gesture_col_, mods));
    }
    if (open_gesture_col_ == 2) return static_cast<int32_t>(std::size(kTriggerOrder));
    if (open_gesture_col_ == 3) return MouseActionOptionCountEx(r.trigger);
    return 0;
}

Rect SettingsView::ComputeGestureDropdownRect(float dpi, const qv::core::AppConfig& cfg) const noexcept {
    if (!open_gesture_preset_dd_ && open_gesture_col_ < 0) return {};
    const int32_t cnt = CountGestureDropdownOptions(cfg);
    if (cnt <= 0) return {};
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    const float item_h = DpToPx(26.0f, s), pad = DpToPx(4.0f, s), max_h = DpToPx(240.0f, s);
    const float pop_h = std::min(max_h, static_cast<float>(cnt) * item_h + pad * 2.0f);
    const float min_w = (open_gesture_col_ == 3) ? 186.0f : (open_gesture_col_ == 2 ? 156.0f : 124.0f);
    const float pop_w = std::max(gesture_anchor_rect_.w, DpToPx(min_w, s));
    float px = std::clamp(gesture_anchor_rect_.x, panel_rect_.x + DpToPx(8.0f, s),
                          std::max(panel_rect_.x + DpToPx(8.0f, s), panel_rect_.Right() - pop_w - DpToPx(8.0f, s)));
    float py = gesture_anchor_rect_.Bottom() + DpToPx(3.0f, s);
    if (py + pop_h > panel_rect_.Bottom() - DpToPx(8.0f, s)) {
        py = std::max(panel_rect_.y + DpToPx(8.0f, s), gesture_anchor_rect_.y - pop_h - DpToPx(3.0f, s));
    }
    return Rect{px, py, pop_w, pop_h};
}

void SettingsView::EmitMouseGestureList(qv::rhi::ISdfUiBatcher& b, const UiTokens& tok,
                                        const Rect& row_rect, const qv::core::AppConfig& cfg) noexcept {
    gesture_list_rect_ = row_rect;
    const float s = tok.dpi_scale, bw1 = std::max(1.0f, DpToPx(1.0f, s));
    const float cap_px = tok.font_caption_dip * s, body_px = tok.font_body_dip * s;
    const auto lang = tok.resolved_language;
    const uint32_t recessed = tok.control_fill_input_well;
    const uint32_t pill_hov = tok.control_fill_secondary;

    const auto bar = LayoutGestureBar(row_rect, content_rect_, s);
    const float rules_min_y = bar.preset_dd.Bottom() + DpToPx(6.0f, s);
    if (bar.preset_dd.Bottom() >= content_rect_.y && bar.preset_dd.y <= content_rect_.Bottom()) {
        const bool p_act = open_gesture_preset_dd_ || hover_gesture_bar_btn_ == 0;
        PushFlatPill(b, bar.preset_dd, bar.preset_dd.h * 0.5f, p_act ? pill_hov : recessed,
                     p_act ? tok.accent : tok.border_subtle, bw1, &content_rect_);
        const int32_t preset = qv::core::DetectMouseGesturePreset(cfg.mouse_gestures);
        b.PushTextRun(PresetLabel(lang, preset), bar.preset_dd.x + DpToPx(10.0f, s),
                      bar.preset_dd.CenterY() - cap_px * 0.65f,
                      std::max(16.0f, bar.preset_dd.w - DpToPx(28.0f, s)),
                      cap_px, tok.fg_normal, tok.locale_bcp47, false);
        const float cs = DpToPx(11.0f, s);
        (void)b.PushVectorIcon("ui.chevron_down", bar.preset_dd.Right() - DpToPx(18.0f, s),
                               bar.preset_dd.CenterY() - cs * 0.5f, cs, tok.fg_muted);

        widgets::ButtonOpts rbo{};
        rbo.variant = widgets::ButtonVariant::Secondary;
        rbo.label = GetString(lang, StringId::Settings_Gesture_Reset);
        rbo.pill_shape = true;
        rbo.hovered = (hover_gesture_bar_btn_ == 1);
        widgets::DrawButton(b, tok, bar.reset_btn, rbo);
        widgets::ButtonOpts abo{};
        abo.variant = widgets::ButtonVariant::Secondary;
        abo.label = GetString(lang, StringId::Settings_Gesture_Add);
        abo.pill_shape = true;
        abo.hovered = (hover_gesture_bar_btn_ == 2);
        widgets::DrawButton(b, tok, bar.add_btn, abo);
    }

    const float rh = DpToPx(kRuleRowHeightDp, s), ch = DpToPx(25.0f, s), del_w = DpToPx(22.0f, s);
    const float act_w = std::clamp(row_rect.w * 0.34f, DpToPx(124.0f, s), DpToPx(182.0f, s));
    const float del_x = row_rect.Right() - DpToPx(6.0f, s) - del_w;
    const float act_x = del_x - DpToPx(6.0f, s) - act_w;
    const float arrow_x = act_x - DpToPx(20.0f, s);
    const float left_limit = arrow_x - DpToPx(6.0f, s);
    const float chev_sz = DpToPx(9.0f, s);
    const float plus_w = DpToPx(14.0f, s);

    auto draw_dd_pill = [&](const Rect& r, std::string_view txt, bool is_open, bool hov, uint32_t fg) noexcept {
        PushFlatPill(b, r, r.h * 0.5f, (is_open || hov) ? pill_hov : recessed,
                     is_open ? tok.accent : (hov ? tok.border_strong : tok.border_subtle), bw1);
        b.PushTextRun(txt, r.x + DpToPx(9.0f, s), r.CenterY() - cap_px * 0.65f,
                      std::max(10.0f, r.w - DpToPx(22.0f, s)), cap_px, fg, tok.locale_bcp47, false);
        (void)b.PushVectorIcon("ui.chevron_down", r.Right() - DpToPx(14.0f, s),
                               r.CenterY() - chev_sz * 0.5f, chev_sz, tok.fg_muted);
    };

    float y = row_rect.y + DpToPx(kBarHeightDp + 6.0f, s);
    for (size_t i = 0; i < cfg.mouse_gestures.size(); ++i, y += rh) {
        if (y < rules_min_y - 1.0f || y + rh > content_rect_.Bottom() + 1.0f) continue;
        const auto& r = cfg.mouse_gestures[i];
        const int32_t ri = static_cast<int32_t>(i);
        const Rect rr{row_rect.x, y, row_rect.w, rh};
        const bool is_conflict = IsRuleDuplicateConflict(cfg.mouse_gestures, i);
        const bool row_hov = (hover_gesture_rule_ == ri) || (open_gesture_rule_ == ri);
        if (is_conflict) {
            PushFlatPill(b, Rect{rr.x, rr.y + 1.0f, rr.w, rr.h - 2.0f}, DpToPx(8.0f, s),
                         ScaleColorAlpha(tok.danger, 0.12f), ScaleColorAlpha(tok.danger, 0.72f), bw1);
        } else if (row_hov) {
            PushFlatPill(b, Rect{rr.x, rr.y + 1.0f, rr.w, rr.h - 2.0f}, DpToPx(8.0f, s),
                         ScaleColorAlpha(tok.bg_hover, 0.48f));
        }

        CachedGestureRow cr{};
        cr.rule_idx = ri;
        cr.row_rect = rr;
        const float cy = y + (rh - ch) * 0.5f;
        float lx = row_rect.x + DpToPx(6.0f, s);

        auto measure_pill_w = [&](std::string_view txt, float min_dp, float max_w) noexcept {
            const float raw = b.MeasureTextWidthPx(txt, cap_px, tok.locale_bcp47, false) + DpToPx(24.0f, s);
            return std::clamp(raw, DpToPx(min_dp, s), std::max(DpToPx(min_dp, s), max_w));
        };

        // Zero-None compact left combination: draw ONLY active modifiers + trigger (zero hover jump!).
        if (r.mod1 != 0u) {
            const std::string_view m1 = ModLabel(lang, r.mod1);
            const float w1 = measure_pill_w(m1, 44.0f, (left_limit - lx) * 0.34f);
            cr.cells[0] = Rect{lx, cy, w1, ch};
            draw_dd_pill(cr.cells[0], m1, open_gesture_rule_ == ri && open_gesture_col_ == 0,
                         hover_gesture_rule_ == ri && hover_gesture_col_ == 0, tok.fg_normal);
            lx = cr.cells[0].Right();
            b.PushTextRun("+", lx + DpToPx(3.0f, s), cy + (ch - cap_px * 1.25f) * 0.5f,
                          plus_w, cap_px, tok.fg_muted, tok.locale_bcp47, false);
            lx += plus_w;
        }
        if (r.mod2 != 0u) {
            const std::string_view m2 = ModLabel(lang, r.mod2);
            const float w2 = measure_pill_w(m2, 44.0f, (left_limit - lx) * 0.42f);
            cr.cells[1] = Rect{lx, cy, w2, ch};
            draw_dd_pill(cr.cells[1], m2, open_gesture_rule_ == ri && open_gesture_col_ == 1,
                         hover_gesture_rule_ == ri && hover_gesture_col_ == 1, tok.fg_normal);
            lx = cr.cells[1].Right();
            b.PushTextRun("+", lx + DpToPx(3.0f, s), cy + (ch - cap_px * 1.25f) * 0.5f,
                          plus_w, cap_px, tok.fg_muted, tok.locale_bcp47, false);
            lx += plus_w;
        }

        const bool can_add_mod = (r.mod2 == 0u);
        const float add_reserve = can_add_mod ? DpToPx(28.0f, s) : 0.0f;
        const std::string_view tlbl = TriggerLabel(lang, r.trigger);
        const float tw = measure_pill_w(tlbl, 64.0f, std::max(DpToPx(64.0f, s), left_limit - lx - add_reserve));
        cr.cells[2] = Rect{lx, cy, tw, ch};
        draw_dd_pill(cr.cells[2], tlbl, open_gesture_rule_ == ri && open_gesture_col_ == 2,
                     hover_gesture_rule_ == ri && hover_gesture_col_ == 2, tok.fg_normal);

        // Zero-jump optional '+' add-modifier pill appears cleanly beside trigger on row hover.
        if (can_add_mod) {
            const float ad = DpToPx(22.0f, s);
            const float ax = cr.cells[2].Right() + DpToPx(5.0f, s);
            if (ax + ad <= left_limit + 2.0f) {
                cr.cells[5] = Rect{ax, cy + (ch - ad) * 0.5f, ad, ad};
                const bool a_open = (open_gesture_rule_ == ri && open_gesture_col_ == 5);
                const bool a_hov = (hover_gesture_rule_ == ri && hover_gesture_col_ == 5);
                if (row_hov || a_open) {
                    PushFlatPill(b, cr.cells[5], ad * 0.5f,
                                 (a_open || a_hov) ? tok.control_fill_secondary : tok.control_fill_default,
                                 (a_open || a_hov) ? tok.accent : tok.border_subtle, bw1);
                    const float pw = b.MeasureTextWidthPx("+", cap_px, tok.locale_bcp47, false);
                    b.PushTextRun("+", cr.cells[5].CenterX() - pw * 0.5f, cr.cells[5].CenterY() - cap_px * 0.65f,
                                  ad, cap_px, (a_open || a_hov) ? tok.fg_normal : tok.fg_muted,
                                  tok.locale_bcp47, false);
                }
            }
        }

        // Fixed aligned arrow axis + uniform Action pill + subtle Delete button.
        b.PushTextRun("\xE2\x86\x92", arrow_x + DpToPx(2.0f, s), cy + (ch - body_px * 1.25f) * 0.5f,
                      DpToPx(16.0f, s), body_px, is_conflict ? tok.danger : tok.fg_muted, tok.locale_bcp47, false);

        cr.cells[3] = Rect{act_x, cy, act_w, ch};
        const std::string_view mlbl = FindExtCommandLabel(r.action_id);
        draw_dd_pill(cr.cells[3], mlbl.empty() ? MouseActionLabel(lang, r.action_id) : mlbl,
                     open_gesture_rule_ == ri && open_gesture_col_ == 3,
                     hover_gesture_rule_ == ri && hover_gesture_col_ == 3,
                     r.action_id.empty() ? tok.fg_muted : tok.fg_normal);

        cr.cells[4] = Rect{del_x, cy + (ch - del_w) * 0.5f, del_w, del_w};
        const bool dhov = (hover_gesture_rule_ == ri && hover_gesture_col_ == 4);
        if (dhov) PushFlatPill(b, cr.cells[4], del_w * 0.5f, ScaleColorAlpha(tok.danger, 0.24f));
        const Rect xi = CenterIn(cr.cells[4], DpToPx(10.0f, s), DpToPx(10.0f, s));
        (void)b.PushVectorIcon("ui.close", xi.x, xi.y, xi.w,
                               dhov ? tok.danger : ScaleColorAlpha(tok.fg_muted, row_hov ? 0.80f : 0.38f));
        gesture_row_cache_.push_back(cr);
    }
}

void SettingsView::EmitGestureDropdownPopup(qv::rhi::ISdfUiBatcher& b, const UiTokens& tok,
                                            const qv::core::AppConfig& cfg) noexcept {
    if (!open_gesture_preset_dd_ && open_gesture_col_ < 0) return;
    const Rect pop = ComputeGestureDropdownRect(tok.dpi_scale, cfg);
    if (pop.Empty()) return;
    const float s = tok.dpi_scale, bw1 = std::max(1.0f, DpToPx(1.0f, s));
    qv::rhi::SdfPrimitive pp{};
    pop.ToArray(pp.rect);
    pp.corner_radius = DpToPx(10.0f, s);
    pp.squircle_n = 4.0f;
    pp.fill_rgba8 = tok.solid_background_base;
    pp.border_rgba8 = tok.border_strong;
    pp.border_width = bw1;
    pp.shadow_sigma = DpToPx(10.0f, s);
    pp.shadow_alpha = tok.is_dark ? 0.38f : 0.18f;
    b.PushPrimitive(pp);

    const float pad = DpToPx(4.0f, s), item_h = DpToPx(26.0f, s), font_px = tok.font_body_dip * s;
    const int32_t opt_cnt = CountGestureDropdownOptions(cfg);
    int32_t cur_val = (open_gesture_col_ == 5) ? -1 : CurrentGestureOptionIndex(cfg, open_gesture_preset_dd_, open_gesture_rule_, open_gesture_col_);
    if (!open_gesture_preset_dd_ && open_gesture_col_ == 3 && open_gesture_rule_ >= 0 && static_cast<size_t>(open_gesture_rule_) < cfg.mouse_gestures.size()) {
        const auto& gr = cfg.mouse_gestures[static_cast<size_t>(open_gesture_rule_)];
        for (int32_t i = 0; i < opt_cnt; ++i) if (MouseActionOptionKeyAt(gr.trigger, i) == gr.action_id) { cur_val = i; break; }
    }
    const int32_t max_vis = static_cast<int32_t>(std::max(1.0f, std::floor((pop.h - pad * 2.0f) / item_h)));
    const int32_t max_off = std::max(0, opt_cnt - max_vis);
    dropdown_scroll_off_ = std::clamp(dropdown_scroll_off_, 0, max_off);
    const float sb_pad = (max_off > 0) ? DpToPx(8.0f, s) : 0.0f;
    for (int32_t k = 0; k < max_vis && (dropdown_scroll_off_ + k) < opt_cnt; ++k) {
        const int32_t oi = dropdown_scroll_off_ + k;
        const Rect ir{pop.x + pad, pop.y + pad + static_cast<float>(k) * item_h, pop.w - pad * 2.0f - sb_pad, item_h};
        const bool sel = (oi == cur_val), hov = (oi == hover_dropdown_opt_);
        if (sel) PushFlatPill(b, ir, DpToPx(6.0f, s), tok.accent);
        else if (hov) PushFlatPill(b, ir, DpToPx(6.0f, s), tok.bg_hover);
        const std::string_view ext_lbl = (open_gesture_col_ == 3 && !open_gesture_preset_dd_ && open_gesture_rule_ >= 0 &&
            static_cast<size_t>(open_gesture_rule_) < cfg.mouse_gestures.size())
            ? FindExtCommandLabel(MouseActionOptionKeyAt(cfg.mouse_gestures[static_cast<size_t>(open_gesture_rule_)].trigger, oi))
            : std::string_view{};
        const std::string_view opt_lbl = ext_lbl.empty()
            ? GestureOptionLabel(tok.resolved_language, cfg, open_gesture_preset_dd_, open_gesture_rule_, open_gesture_col_, oi)
            : ext_lbl;
        b.PushTextRun(opt_lbl,
                      ir.x + DpToPx(10.0f, s), ir.CenterY() - font_px * 0.65f,
                      ir.w - DpToPx(16.0f, s), font_px, sel ? tok.accent_fg : tok.fg_normal,
                      tok.locale_bcp47, sel);
    }
    if (max_off > 0) {
        widgets::ScrollBarOpts sbo{};
        sbo.content_ratio = static_cast<float>(max_vis) / static_cast<float>(opt_cnt);
        sbo.scroll_pos_01 = static_cast<float>(dropdown_scroll_off_) / static_cast<float>(max_off);
        widgets::DrawScrollBar(b, tok, Rect{pop.Right() - DpToPx(7.0f, s), pop.y + pad, DpToPx(5.0f, s), pop.h - pad * 2.0f}, sbo);
    }
}

bool SettingsView::HandleGestureDropdownPointerMove(float x, float y, float dpi,
                                                    const qv::core::AppConfig& cfg,
                                                    SettingsActionResult& out) noexcept {
    if (!open_gesture_preset_dd_ && open_gesture_col_ < 0) return false;
    const Rect pop = ComputeGestureDropdownRect(dpi, cfg); int32_t new_opt = -1;
    if (pop.Contains(x, y)) {
        const float pad = DpToPx(4.0f, dpi), item_h = DpToPx(26.0f, dpi);
        const int32_t opt_cnt = CountGestureDropdownOptions(cfg), max_vis = static_cast<int32_t>(std::max(1.0f, std::floor((pop.h - pad * 2.0f) / item_h)));
        const int32_t off = std::clamp(dropdown_scroll_off_, 0, std::max(0, opt_cnt - max_vis)), rel = static_cast<int32_t>((y - pop.y - pad) / item_h);
        if (rel >= 0 && rel < max_vis && (off + rel) < opt_cnt) new_opt = off + rel;
    }
    if (new_opt != hover_dropdown_opt_) { hover_dropdown_opt_ = new_opt; out.needs_redraw = true; }
    return true;
}

bool SettingsView::HandleGestureDropdownPointerDown(float x, float y, float dpi,
                                                    qv::core::AppConfig& cfg,
                                                    SettingsActionResult& out) noexcept {
    if (!open_gesture_preset_dd_ && open_gesture_col_ < 0) return false;
    const Rect pop = ComputeGestureDropdownRect(dpi, cfg);
    if (pop.Contains(x, y)) {
        const float pad = DpToPx(4.0f, dpi), item_h = DpToPx(26.0f, dpi);
        const int32_t opt_cnt = CountGestureDropdownOptions(cfg), max_vis = static_cast<int32_t>(std::max(1.0f, std::floor((pop.h - pad * 2.0f) / item_h)));
        const int32_t off = std::clamp(dropdown_scroll_off_, 0, std::max(0, opt_cnt - max_vis)), rel = static_cast<int32_t>((y - pop.y - pad) / item_h);
        if (rel >= 0 && rel < max_vis && (off + rel) < opt_cnt) {
            if (!open_gesture_preset_dd_ && open_gesture_col_ == 3 && open_gesture_rule_ >= 0 && static_cast<size_t>(open_gesture_rule_) < cfg.mouse_gestures.size()) {
                auto& gr = cfg.mouse_gestures[static_cast<size_t>(open_gesture_rule_)]; gr.action_id.assign(MouseActionOptionKeyAt(gr.trigger, off + rel));
            } else ApplyGestureOptionPick(cfg, open_gesture_preset_dd_, open_gesture_rule_, open_gesture_col_, off + rel);
            out.config_changed = true; out.dirty_domain_mask |= qv::core::kDomControls;
        }
    }
    ClearGesturePopupState(); hover_dropdown_opt_ = -1; dropdown_scroll_off_ = 0; out.needs_redraw = true; return true;
}

bool SettingsView::HandleGestureDropdownKeyDown(uint32_t vk, qv::core::AppConfig& cfg,
                                                SettingsActionResult& out) noexcept {
    if (!open_gesture_preset_dd_ && open_gesture_col_ < 0) return false;
    const int32_t cnt = CountGestureDropdownOptions(cfg);
    if (vk == kVkEscape) {
        ClearGesturePopupState(); hover_dropdown_opt_ = -1; dropdown_scroll_off_ = 0; out.needs_redraw = true;
    } else if (vk == kVkUp && cnt > 0) {
        hover_dropdown_opt_ = std::max(0, hover_dropdown_opt_ - 1);
        EnsureDropdownItemVisible(hover_dropdown_opt_, cnt, ComputeGestureDropdownRect(last_dpi_, cfg).h, last_dpi_);
        out.needs_redraw = true;
    } else if (vk == kVkDown && cnt > 0) {
        hover_dropdown_opt_ = std::min(cnt - 1, hover_dropdown_opt_ + 1);
        EnsureDropdownItemVisible(hover_dropdown_opt_, cnt, ComputeGestureDropdownRect(last_dpi_, cfg).h, last_dpi_);
        out.needs_redraw = true;
    } else if (vk == kVkReturn && hover_dropdown_opt_ >= 0 && hover_dropdown_opt_ < cnt) {
        if (!open_gesture_preset_dd_ && open_gesture_col_ == 3 && open_gesture_rule_ >= 0 && static_cast<size_t>(open_gesture_rule_) < cfg.mouse_gestures.size()) {
            auto& gr = cfg.mouse_gestures[static_cast<size_t>(open_gesture_rule_)]; gr.action_id.assign(MouseActionOptionKeyAt(gr.trigger, hover_dropdown_opt_));
        } else ApplyGestureOptionPick(cfg, open_gesture_preset_dd_, open_gesture_rule_, open_gesture_col_, hover_dropdown_opt_);
        ClearGesturePopupState(); hover_dropdown_opt_ = -1; dropdown_scroll_off_ = 0;
        out.config_changed = true; out.dirty_domain_mask |= qv::core::kDomControls; out.needs_redraw = true;
    }
    return true;
}

void SettingsView::HandleMouseGestureListHover(float x, float y, float dpi, const Rect& row_rect,
                                               const qv::core::AppConfig&, bool& changed) noexcept {
    int32_t nb = -1, nr = -1, nc = -1;
    const auto bar = LayoutGestureBar(row_rect, content_rect_, dpi);
    if (bar.preset_dd.Contains(x, y)) nb = 0;
    else if (bar.reset_btn.Contains(x, y)) nb = 1;
    else if (bar.add_btn.Contains(x, y)) nb = 2;
    else for (const auto& cr : gesture_row_cache_) {
        if (!cr.row_rect.Contains(x, y)) continue;
        nr = cr.rule_idx;
        for (int32_t c = 0; c < 6; ++c) if (!cr.cells[c].Empty() && cr.cells[c].Contains(x, y)) { nc = c; break; }
        break;
    }
    if (nb != hover_gesture_bar_btn_ || nr != hover_gesture_rule_ || nc != hover_gesture_col_) {
        hover_gesture_bar_btn_ = nb; hover_gesture_rule_ = nr; hover_gesture_col_ = nc; changed = true;
    }
}

void SettingsView::HandleMouseGestureListClick(float x, float y, float dpi, const Rect& row_rect,
                                               qv::core::AppConfig& cfg, SettingsActionResult& out) noexcept {
    const auto bar = LayoutGestureBar(row_rect, content_rect_, dpi);
    if (bar.preset_dd.Contains(x, y)) {
        open_gesture_preset_dd_ = true; open_gesture_rule_ = -1; open_gesture_col_ = -1;
        open_dropdown_idx_ = -1; open_wheel_slot_ = -1; gesture_anchor_rect_ = bar.preset_dd;
        hover_dropdown_opt_ = CurrentGestureOptionIndex(cfg, true, -1, -1);
        InitDropdownScroll(hover_dropdown_opt_, 3, ComputeGestureDropdownRect(dpi, cfg).h, dpi);
        out.needs_redraw = true; return;
    }
    if (bar.reset_btn.Contains(x, y)) {
        qv::core::PopulateMouseGesturePreset(qv::core::MouseGesturePreset::Default, cfg.mouse_gestures);
        scroll_y_px_ = 0.0f; out.config_changed = true; out.dirty_domain_mask |= qv::core::kDomControls; out.needs_redraw = true; return;
    }
    if (bar.add_btn.Contains(x, y)) {
        if (qv::core::AddUnusedMouseGestureRule(cfg.mouse_gestures)) {
            scroll_y_px_ = std::max(0.0f, ComputeMouseGestureListHeight(dpi, cfg) + DpToPx(12.0f, dpi) - content_rect_.h);
            out.config_changed = true; out.dirty_domain_mask |= qv::core::kDomControls; out.needs_redraw = true;
        }
        return;
    }
    for (const auto& cr : gesture_row_cache_) {
        if (!cr.row_rect.Contains(x, y)) continue;
        if (cr.rule_idx < 0 || static_cast<size_t>(cr.rule_idx) >= cfg.mouse_gestures.size()) return;
        for (int32_t c = 0; c < 6; ++c) {
            if (cr.cells[c].Empty() || !cr.cells[c].Contains(x, y)) continue;
            if (c == 4) { cfg.mouse_gestures.erase(cfg.mouse_gestures.begin() + static_cast<ptrdiff_t>(cr.rule_idx)); out.config_changed = true; out.dirty_domain_mask |= qv::core::kDomControls; out.needs_redraw = true; }
            else {
                open_gesture_preset_dd_ = false; open_gesture_rule_ = cr.rule_idx; open_gesture_col_ = c; open_dropdown_idx_ = -1; open_wheel_slot_ = -1; gesture_anchor_rect_ = cr.cells[c];
                hover_dropdown_opt_ = (c == 5) ? 0 : CurrentGestureOptionIndex(cfg, false, cr.rule_idx, c);
                if (c == 3) {
                    const auto& gr = cfg.mouse_gestures[static_cast<size_t>(cr.rule_idx)];
                    const int32_t cnt = MouseActionOptionCountEx(gr.trigger);
                    for (int32_t i = 0; i < cnt; ++i) if (MouseActionOptionKeyAt(gr.trigger, i) == gr.action_id) { hover_dropdown_opt_ = i; break; }
                }
                InitDropdownScroll(hover_dropdown_opt_, CountGestureDropdownOptions(cfg), ComputeGestureDropdownRect(dpi, cfg).h, dpi); out.needs_redraw = true;
            }
            return;
        }
        break;
    }
}

} // namespace qv::ui
