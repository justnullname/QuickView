#include "qv_ui/settings_view.h"
#include "qv_core/hotkey_table.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace qv::ui {

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;
constexpr uint32_t kVkBack = 0x08u;
constexpr uint32_t kVkReturn = 0x0Du;
constexpr uint32_t kVkEscape = 0x1Bu;
constexpr uint32_t kVkUp = 0x26u;
constexpr uint32_t kVkDown = 0x28u;
constexpr uint32_t kVkDelete = 0x2Eu;

void PushClippedRect(qv::rhi::ISdfUiBatcher& b, const Rect& r, float radius,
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

void PushClippedWedge(qv::rhi::ISdfUiBatcher& b, const Rect& wheel_rect,
                      float inner_r, float outer_r, float ca, float half_a,
                      float rim_w, uint32_t fill, uint32_t rim, const Rect& clip) noexcept {
    qv::rhi::SdfPrimitive p{};
    wheel_rect.ToArray(p.rect);
    p.corner_radius = outer_r;
    p.squircle_n = 2.0f;
    p.glass_strength = 0.0f;
    p.smin_k = -1.0f;
    p.partner_corner_radius = inner_r;
    p.partner_rect[0] = ca;
    p.partner_rect[1] = half_a;
    p.partner_rect[2] = rim_w;
    p.partner_rect[3] = 0.02f;
    p.fill_rgba8 = fill;
    p.border_rgba8 = rim;
    clip.ToBoundsArray(p.clip_rect);
    b.PushPrimitive(p);
}

void PushClippedSegment(qv::rhi::ISdfUiBatcher& b, float x0, float y0, float x1, float y1,
                        float width_px, uint32_t color, const Rect& clip) noexcept {
    qv::rhi::SdfPrimitive p{};
    p.rect[0] = std::min(x0, x1);
    p.rect[1] = std::min(y0, y1);
    p.rect[2] = std::max(1.0f, std::fabs(x1 - x0));
    p.rect[3] = std::max(1.0f, std::fabs(y1 - y0));
    p.squircle_n = 2.0f;
    p.border_width = std::max(1.0f, width_px);
    p.glass_strength = 0.0f;
    p.smin_k = -2.0f;
    p.partner_rect[0] = x0;
    p.partner_rect[1] = y0;
    p.partner_rect[2] = x1;
    p.partner_rect[3] = y1;
    p.fill_rgba8 = color;
    clip.ToBoundsArray(p.clip_rect);
    b.PushPrimitive(p);
}

std::string_view FitWheelLabel(qv::rhi::ISdfUiBatcher& b, std::string_view text,
                               float max_w, float font_px, std::string_view locale,
                               bool bold, char buf[96]) noexcept {
    if (text.empty() || max_w <= 4.0f) return {};
    if (b.MeasureTextWidthPx(text, font_px, locale, bold) <= max_w) return text;
    constexpr std::string_view kEll = "...";
    const float ell_w = b.MeasureTextWidthPx(kEll, font_px, locale, bold);
    size_t best = 0u, pos = 0u;
    while (pos < text.size()) {
        const uint8_t c = static_cast<uint8_t>(text[pos]);
        const size_t step = (c < 0x80u) ? 1u : ((c & 0xE0u) == 0xC0u) ? 2u :
                            ((c & 0xF0u) == 0xE0u) ? 3u : 4u;
        const size_t next = std::min(text.size(), pos + step);
        if (next + kEll.size() >= 95u) break;
        if (b.MeasureTextWidthPx(text.substr(0u, next), font_px, locale, bold) + ell_w > max_w) break;
        best = next;
        pos = next;
    }
    if (best == 0u) return kEll;
    std::memcpy(buf, text.data(), best);
    std::memcpy(buf + best, kEll.data(), kEll.size());
    return std::string_view(buf, best + kEll.size());
}

std::string_view ReadWheelAction(const qv::core::AppConfig& cfg, int32_t slot) noexcept {
    if (slot < 0) return {};
    if (cfg.gesture_wheel_mode == 1) {
        return (slot < 8) ? std::string_view(cfg.gesture_wheel_actions8[static_cast<size_t>(slot)])
                          : std::string_view{};
    }
    return (slot < 4) ? std::string_view(cfg.gesture_wheel_actions4[static_cast<size_t>(slot)])
                      : std::string_view{};
}

void WriteWheelAction(qv::core::AppConfig& cfg, int32_t slot, std::string_view key) noexcept {
    if (slot < 0) return;
    if (cfg.gesture_wheel_mode == 1) {
        if (slot < 8) cfg.gesture_wheel_actions8[static_cast<size_t>(slot)].assign(key);
    } else if (slot < 4) {
        cfg.gesture_wheel_actions4[static_cast<size_t>(slot)].assign(key);
    }
}

int32_t FindGestureOptIndex(std::string_view key) noexcept {
    const auto opts = GetGestureCommandOptions();
    for (size_t i = 0; i < opts.size(); ++i) {
        if (opts[i].value_key == key) return static_cast<int32_t>(i);
    }
    return 0;
}

} // namespace

int32_t SettingsView::HitTestWheelSector(float x, float y) const noexcept {
    if (wheel_outer_r_ <= wheel_inner_r_ || (wheel_sector_count_ != 4u && wheel_sector_count_ != 8u)) {
        return -1;
    }
    const float dx = x - wheel_center_x_;
    const float dy = y - wheel_center_y_;
    const float r = std::hypot(dx, dy);
    if (r < wheel_inner_r_ || r > wheel_outer_r_) return -1;
    const float n = static_cast<float>(wheel_sector_count_);
    const float sector_a = kTwoPi / n;
    float a = std::atan2(dy, dx) + kPi * 0.5f + sector_a * 0.5f;
    while (a < 0.0f) a += kTwoPi;
    while (a >= kTwoPi) a -= kTwoPi;
    const int32_t sec = static_cast<int32_t>(a / sector_a) % static_cast<int32_t>(wheel_sector_count_);
    return std::clamp<int32_t>(sec, 0, static_cast<int32_t>(wheel_sector_count_ - 1u));
}

Rect SettingsView::ComputeWheelDropdownRect(float dpi) const noexcept {
    if (open_wheel_slot_ < 0 || wheel_sector_count_ == 0u) return {};
    const auto opts = GetGestureCommandOptions();
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    const float item_h = DpToPx(26.0f, s), pad = DpToPx(4.0f, s), max_h = DpToPx(260.0f, s);
    const float pop_h = std::min(max_h, static_cast<float>(opts.size()) * item_h + pad * 2.0f);
    const float pop_w = DpToPx(196.0f, s);
    const float n = static_cast<float>(wheel_sector_count_);
    const float ca = -kPi * 0.5f + static_cast<float>(open_wheel_slot_) * (kTwoPi / n);
    const float mid_r = (wheel_inner_r_ + wheel_outer_r_) * 0.5f;
    const float ax = wheel_center_x_ + mid_r * std::cos(ca);
    const float ay = wheel_center_y_ + mid_r * std::sin(ca);
    float px = std::clamp(ax - pop_w * 0.5f, panel_rect_.x + DpToPx(8.0f, s),
                          std::max(panel_rect_.x + DpToPx(8.0f, s), panel_rect_.Right() - pop_w - DpToPx(8.0f, s)));
    float py = ay + DpToPx(12.0f, s);
    if (py + pop_h > panel_rect_.Bottom() - DpToPx(8.0f, s)) {
        py = std::max(panel_rect_.y + DpToPx(8.0f, s), ay - pop_h - DpToPx(12.0f, s));
    }
    return Rect{px, py, pop_w, pop_h};
}

void SettingsView::EmitGestureWheelEditor(qv::rhi::ISdfUiBatcher& b, const UiTokens& tok,
                                          const Rect& row_rect, const qv::core::AppConfig& cfg) noexcept {
    const float s = tok.dpi_scale;
    const float bw1 = std::max(1.0f, DpToPx(1.0f, s));
    const uint32_t n = (cfg.gesture_wheel_mode == 1) ? 8u : 4u;
    const float inner_r = DpToPx(26.0f, s);
    const float outer_r = DpToPx(n == 8u ? 114.0f : 102.0f, s);
    const float cx = row_rect.CenterX();
    const float cy = row_rect.y + DpToPx(122.0f, s);
    const float sector_a = kTwoPi / static_cast<float>(n);
    const float half_a = sector_a * 0.5f;
    const auto lang = tok.resolved_language;

    wheel_center_x_ = cx;
    wheel_center_y_ = cy;
    wheel_inner_r_ = inner_r;
    wheel_outer_r_ = outer_r;
    wheel_sector_count_ = n;

    const Rect wheel_rect{cx - outer_r, cy - outer_r, outer_r * 2.0f, outer_r * 2.0f};
    const uint32_t disc_fill = tok.is_dark ? 0x380E1118u : 0x16000000u;
    PushClippedRect(b, wheel_rect, outer_r, disc_fill, tok.border_subtle, bw1, &content_rect_);

    const int32_t hl = (open_wheel_slot_ >= 0 && static_cast<uint32_t>(open_wheel_slot_) < n)
                           ? open_wheel_slot_ : hover_wheel_sector_;
    if (hl >= 0 && static_cast<uint32_t>(hl) < n) {
        const float ca = -kPi * 0.5f + static_cast<float>(hl) * sector_a;
        const uint32_t fill = ScaleColorAlpha(tok.accent, tok.is_dark ? 0.34f : 0.24f);
        PushClippedWedge(b, wheel_rect, inner_r, outer_r, ca, half_a, DpToPx(2.5f, s), fill, tok.accent, content_rect_);
    }

    const uint32_t div_col = tok.is_dark ? 0x26FFFFFFu : 0x22000000u;
    for (uint32_t i = 0u; i < n; ++i) {
        const float ba = -kPi * 0.5f - half_a + static_cast<float>(i) * sector_a;
        const float bx = std::cos(ba), by = std::sin(ba);
        PushClippedSegment(b, cx + inner_r * bx, cy + inner_r * by,
                           cx + outer_r * bx, cy + outer_r * by, bw1, div_col, content_rect_);
    }

    // Center hub (non-glass translucent circle displaying direction arrow or sector count).
    const Rect hub_r{cx - inner_r, cy - inner_r, inner_r * 2.0f, inner_r * 2.0f};
    PushClippedRect(b, hub_r, inner_r, tok.is_dark ? 0x8010131Au : 0x90EEF2F8u,
                    (hl >= 0) ? tok.accent : tok.border_subtle, bw1, &content_rect_);
    if (cy >= content_rect_.y + DpToPx(8.0f, s) && cy <= content_rect_.Bottom() - DpToPx(8.0f, s)) {
        const std::string_view hub_txt = (hl >= 0) ? ResolveGestureDirectionShortLabel(hl, n)
                                                   : ((n == 8u) ? std::string_view("8") : std::string_view("4"));
        const float hpx = (hl >= 0 ? 15.0f : 13.0f) * s;
        const float hw = b.MeasureTextWidthPx(hub_txt, hpx, tok.locale_bcp47, true);
        b.PushTextRun(hub_txt, cx - hw * 0.5f, cy - hpx * 0.65f, inner_r * 1.8f, hpx,
                      (hl >= 0) ? tok.accent : tok.fg_muted, tok.locale_bcp47, true);
    }

    // Sector icons + fitted short localized labels.
    const float mid_r = (inner_r + outer_r) * 0.5f;
    const float icon_px = DpToPx((n == 8u) ? 15.0f : 18.0f, s);
    const float font_px = ((n == 8u) ? 9.5f : 10.5f) * s;
    const float max_lbl_w = DpToPx((n == 8u) ? 54.0f : 74.0f, s);
    const float gap = DpToPx(2.0f, s);
    const float total_h = icon_px + gap + font_px * 1.15f;
    for (uint32_t i = 0u; i < n; ++i) {
        const float ca = -kPi * 0.5f + static_cast<float>(i) * sector_a;
        const float sx = cx + mid_r * std::cos(ca);
        const float sy = cy + mid_r * std::sin(ca);
        if (sy - total_h * 0.5f < content_rect_.y || sy + total_h * 0.5f > content_rect_.Bottom()) continue;
        const bool is_hl = (static_cast<int32_t>(i) == hl);
        const std::string_view act = ReadWheelAction(cfg, static_cast<int32_t>(i));
        const std::string_view lbl = ResolveGestureActionLabel(lang, act);
        const std::string_view ic = ResolveGestureActionIcon(act);
        if (lbl.empty()) {
            constexpr std::string_view kDash = "\xE2\x80\x94";
            const float dw = b.MeasureTextWidthPx(kDash, font_px, tok.locale_bcp47, false);
            b.PushTextRun(kDash, sx - dw * 0.5f, sy - font_px * 0.65f, max_lbl_w, font_px,
                          is_hl ? tok.fg_normal : tok.fg_disabled, tok.locale_bcp47, false);
            continue;
        }
        const float iy = std::floor(sy - total_h * 0.5f + 0.5f);
        if (!ic.empty()) {
            (void)b.PushVectorIcon(ic, sx - icon_px * 0.5f, iy, icon_px,
                                   is_hl ? (tok.is_dark ? tok.fg_normal : tok.accent) : tok.fg_normal);
        }
        char ell[96]{};
        const std::string_view fitted = FitWheelLabel(b, lbl, max_lbl_w, font_px, tok.locale_bcp47, is_hl, ell);
        const float tw = b.MeasureTextWidthPx(fitted, font_px, tok.locale_bcp47, is_hl);
        b.PushTextRun(fitted, sx - std::min(tw, max_lbl_w) * 0.5f, iy + icon_px + gap, max_lbl_w, font_px,
                      is_hl ? tok.fg_normal : ScaleColorAlpha(tok.fg_normal, 0.85f), tok.locale_bcp47, is_hl);
    }

    // Bottom preview caption / hint.
    const float cap_px = tok.font_caption_dip * s;
    const float cap_y = row_rect.y + DpToPx(244.0f, s);
    if (cap_y >= content_rect_.y && cap_y + cap_px * 1.4f <= content_rect_.Bottom()) {
        if (hl >= 0 && static_cast<uint32_t>(hl) < n) {
            const std::string_view dir = ResolveGestureDirectionShortLabel(hl, n);
            const std::string_view act = ReadWheelAction(cfg, hl);
            const std::string_view act_lbl = act.empty()
                                                 ? GetString(lang, StringId::Settings_Option_Unbound)
                                                 : ResolveGestureActionLabel(lang, act);
            char pbuf[128]{};
            size_t len = 0u;
            const auto append = [&](std::string_view v) noexcept {
                const size_t k = std::min(v.size(), sizeof(pbuf) - 1u - len);
                std::memcpy(pbuf + len, v.data(), k);
                len += k;
            };
            append(dir);
            append("  ");
            append(act_lbl);
            const std::string_view pv(pbuf, len);
            const float pw = b.MeasureTextWidthPx(pv, cap_px, tok.locale_bcp47, true);
            b.PushTextRun(pv, row_rect.CenterX() - std::min(pw, row_rect.w - DpToPx(16.0f, s)) * 0.5f,
                          cap_y, row_rect.w - DpToPx(16.0f, s), cap_px, tok.accent, tok.locale_bcp47, true);
        } else {
            const std::string_view hint = GetString(lang, StringId::Settings_Gesture_EditorHint);
            const float hw = b.MeasureTextWidthPx(hint, cap_px, tok.locale_bcp47, false);
            b.PushTextRun(hint, row_rect.CenterX() - std::min(hw, row_rect.w - DpToPx(16.0f, s)) * 0.5f,
                          cap_y, row_rect.w - DpToPx(16.0f, s), cap_px, tok.fg_muted, tok.locale_bcp47, false);
        }
    }
}

void SettingsView::EmitHotkeyBindPill(qv::rhi::ISdfUiBatcher& b, const UiTokens& tok,
                                      int32_t schema_idx, const SettingControlDesc& d,
                                      const Rect& ctrl_rect, const Rect& reset_rect,
                                      const qv::core::AppConfig& cfg, bool ctrl_hov) noexcept {
    const float s = tok.dpi_scale, bw1 = std::max(1.0f, DpToPx(1.0f, s));
    const float chip_h = DpToPx(24.0f, s), gap = DpToPx(4.0f, s), cap_px = tok.font_caption_dip * s;
    const float cy = ctrl_rect.CenterY() - chip_h * 0.5f;
    const auto lang = tok.resolved_language;
    const bool capturing = (capturing_hotkey_schema_ == schema_idx);

    qv::core::HotkeyRule list[qv::core::kMaxHotkeysPerAction]{};
    const size_t cnt = qv::core::CollectHotkeysForAction(cfg.hotkey_rules, d.unit_suffix, list);
    CachedHotkeyRow cached{};
    cached.schema_idx = schema_idx;
    cached.count = static_cast<uint8_t>(cnt);

    float rx = ctrl_rect.Right();
    const std::string_view add_lbl = capturing ? GetString(lang, StringId::Settings_Hotkey_PressKey) : std::string_view("+");
    const float add_w = capturing
                            ? std::clamp(b.MeasureTextWidthPx(add_lbl, cap_px, tok.locale_bcp47, true) + DpToPx(18.0f, s),
                                         DpToPx(84.0f, s), std::max(DpToPx(84.0f, s), ctrl_rect.w * 0.6f))
                            : chip_h;
    cached.add_rect = Rect{rx - add_w, cy, add_w, chip_h};
    rx = cached.add_rect.x - gap;
    const bool add_hov = ctrl_hov && (hover_hotkey_chip_idx_ == -1);
    PushClippedRect(b, cached.add_rect, chip_h * 0.5f,
                    capturing ? ScaleColorAlpha(tok.accent, 0.24f) : (add_hov ? tok.secondary_hover : tok.secondary_fill),
                    (capturing || add_hov) ? tok.accent : tok.border_subtle, capturing ? std::max(1.5f, DpToPx(1.5f, s)) : bw1);
    const float atw = b.MeasureTextWidthPx(add_lbl, cap_px, tok.locale_bcp47, capturing);
    b.PushTextRun(add_lbl, cached.add_rect.CenterX() - std::min(atw, add_w - 6.0f) * 0.5f,
                  cached.add_rect.CenterY() - cap_px * 0.65f, std::max(8.0f, add_w - 6.0f), cap_px,
                  capturing ? tok.accent : (add_hov ? tok.fg_normal : tok.fg_muted), tok.locale_bcp47, capturing);

    if (cnt == 0u && !capturing) {
        const std::string_view ulbl = GetString(lang, StringId::Settings_Option_Unbound);
        const float uw = b.MeasureTextWidthPx(ulbl, cap_px, tok.locale_bcp47, false);
        b.PushTextRun(ulbl, std::max(ctrl_rect.x, rx - uw - DpToPx(4.0f, s)),
                      ctrl_rect.CenterY() - cap_px * 0.65f, uw + 4.0f, cap_px,
                      tok.fg_muted, tok.locale_bcp47, false);
    }

    for (size_t i = cnt; i-- > 0u;) {
        char kbuf[48]{};
        const std::string_view klbl = qv::core::FormatHotkeyLabel(list[i].vk, list[i].modifiers, kbuf);
        const bool chov = (hover_row_schema_ == schema_idx && hover_hotkey_chip_idx_ == static_cast<int32_t>(i));
        const float kw = std::max(DpToPx(28.0f, s), b.MeasureTextWidthPx(klbl, cap_px, tok.locale_bcp47, false) + DpToPx(16.0f, s));
        if (rx - kw < ctrl_rect.x - 1.0f) break;
        const Rect cr{rx - kw, cy, kw, chip_h};
        cached.chip_rects[i] = cr;
        rx = cr.x - gap;
        PushClippedRect(b, cr, chip_h * 0.5f,
                        chov ? ScaleColorAlpha(tok.danger, 0.22f) : (tok.is_dark ? 0x2E000000u : 0x12000000u),
                        chov ? tok.danger : tok.border_subtle, bw1);
        const float ktw = b.MeasureTextWidthPx(klbl, cap_px, tok.locale_bcp47, false);
        b.PushTextRun(klbl, cr.CenterX() - std::min(ktw, kw - 6.0f) * 0.5f,
                      cr.CenterY() - cap_px * 0.65f, std::max(8.0f, kw - 6.0f), cap_px,
                      chov ? tok.danger : tok.fg_normal, tok.locale_bcp47, false);
    }
    hk_row_cache_.push_back(cached);

    if (conflict_schema_ == schema_idx) {
        const std::string_view ctxt = GetString(lang, StringId::Settings_Hotkey_Conflict);
        const float cw = b.MeasureTextWidthPx(ctxt, cap_px, tok.locale_bcp47, false);
        const float anchor_x = reset_rect.Empty() ? rx : std::min(rx, reset_rect.x);
        if (cw + DpToPx(16.0f, s) < anchor_x - content_rect_.x - DpToPx(90.0f, s)) {
            b.PushTextRun(ctxt, anchor_x - DpToPx(6.0f, s) - cw, ctrl_rect.CenterY() - cap_px * 0.65f,
                          cw + 4.0f, cap_px, tok.accent, tok.locale_bcp47, false);
        }
    }
}

void SettingsView::HandleHotkeyBindClick(float x, float y, int32_t schema_idx, const SettingControlDesc& d,
                                         const Rect& ctrl_rect, qv::core::AppConfig& cfg,
                                         SettingsActionResult& out) noexcept {
    qv::core::HotkeyRule list[qv::core::kMaxHotkeysPerAction]{};
    const size_t cnt = qv::core::CollectHotkeysForAction(cfg.hotkey_rules, d.unit_suffix, list);
    const CachedHotkeyRow* row_cache = nullptr;
    for (const auto& c : hk_row_cache_) {
        if (c.schema_idx == schema_idx) { row_cache = &c; break; }
    }
    if (row_cache && row_cache->count == cnt) {
        for (size_t i = 0; i < cnt; ++i) {
            if (!row_cache->chip_rects[i].Empty() && row_cache->chip_rects[i].Contains(x, y)) {
                if (qv::core::RemoveHotkeyBinding(cfg.hotkey_rules, d.unit_suffix, list[i].vk, list[i].modifiers)) {
                    out.config_changed = true;
                    out.dirty_domain_mask |= d.domain_mask;
                    out.needs_redraw = true;
                }
                capturing_hotkey_schema_ = -1;
                return;
            }
        }
    }
    const float s = last_dpi_;
    const float add_left = (row_cache && !row_cache->add_rect.Empty())
                               ? row_cache->add_rect.x : (ctrl_rect.Right() - DpToPx(24.0f, s));
    if (x >= add_left - 2.0f && x <= ctrl_rect.Right() + 2.0f) {
        capturing_hotkey_schema_ = schema_idx;
        conflict_schema_ = -1;
        out.needs_redraw = true;
    }
}

int32_t SettingsView::HitTestHotkeyChip(int32_t schema_idx, const Rect& ctrl_rect, float x, float y) const noexcept {
    if (!ctrl_rect.Contains(x, y)) return -2;
    for (const auto& c : hk_row_cache_) {
        if (c.schema_idx != schema_idx) continue;
        if (!c.add_rect.Empty() && c.add_rect.Contains(x, y)) return -1;
        for (size_t i = 0; i < c.count && i < 4u; ++i) {
            if (!c.chip_rects[i].Empty() && c.chip_rects[i].Contains(x, y)) return static_cast<int32_t>(i);
        }
        return -2;
    }
    return -1;
}

void SettingsView::EmitWheelDropdownPopup(qv::rhi::ISdfUiBatcher& b, const UiTokens& tok,
                                          const qv::core::AppConfig& cfg) noexcept {
    if (open_wheel_slot_ < 0) return;
    const auto opts = GetGestureCommandOptions();
    const Rect pop = ComputeWheelDropdownRect(tok.dpi_scale);
    if (pop.Empty()) return;
    const float s = tok.dpi_scale, bw1 = std::max(1.0f, DpToPx(1.0f, s));
    qv::rhi::SdfPrimitive pp{};
    pop.ToArray(pp.rect);
    pp.corner_radius = DpToPx(10.0f, s);
    pp.squircle_n = 4.0f;
    pp.fill_rgba8 = tok.is_dark ? 0xFA1B1E26u : 0xFAF7F9FCu;
    pp.border_rgba8 = tok.border_strong;
    pp.border_width = bw1;
    pp.shadow_sigma = DpToPx(10.0f, s);
    pp.shadow_alpha = tok.is_dark ? 0.38f : 0.18f;
    b.PushPrimitive(pp);

    const float pad = DpToPx(4.0f, s), item_h = DpToPx(26.0f, s), font_px = tok.font_body_dip * s;
    const int32_t cur_val = FindGestureOptIndex(ReadWheelAction(cfg, open_wheel_slot_));
    const int32_t opt_cnt = static_cast<int32_t>(opts.size());
    const int32_t max_vis = static_cast<int32_t>(std::max(1.0f, std::floor((pop.h - pad * 2.0f) / item_h)));
    const int32_t max_off = std::max(0, opt_cnt - max_vis);
    dropdown_scroll_off_ = std::clamp(dropdown_scroll_off_, 0, max_off);
    const float sb_pad = (max_off > 0) ? DpToPx(8.0f, s) : 0.0f;
    for (int32_t k = 0; k < max_vis && (dropdown_scroll_off_ + k) < opt_cnt; ++k) {
        const int32_t oi = dropdown_scroll_off_ + k;
        const Rect ir{pop.x + pad, pop.y + pad + static_cast<float>(k) * item_h, pop.w - pad * 2.0f - sb_pad, item_h};
        const bool sel = (oi == cur_val), hov = (oi == hover_dropdown_opt_);
        if (sel) PushClippedRect(b, ir, DpToPx(6.0f, s), tok.accent);
        else if (hov) PushClippedRect(b, ir, DpToPx(6.0f, s), tok.bg_hover);
        b.PushTextRun(ResolveOptionLabel(tok.resolved_language, opts[static_cast<size_t>(oi)]),
                      ir.x + DpToPx(10.0f, s), ir.CenterY() - font_px * 0.65f,
                      ir.w - DpToPx(20.0f, s), font_px, sel ? tok.accent_fg : tok.fg_normal,
                      tok.locale_bcp47, sel);
    }
    if (max_off > 0) {
        widgets::ScrollBarOpts sbo{};
        sbo.content_ratio = static_cast<float>(max_vis) / static_cast<float>(opt_cnt);
        sbo.scroll_pos_01 = static_cast<float>(dropdown_scroll_off_) / static_cast<float>(max_off);
        const Rect sb_r{pop.Right() - DpToPx(7.0f, s), pop.y + pad, DpToPx(5.0f, s), std::max(8.0f, pop.h - pad * 2.0f)};
        widgets::DrawScrollBar(b, tok, sb_r, sbo);
    }
}

bool SettingsView::HandleWheelDropdownPointerMove(float x, float y, float dpi,
                                                  const qv::core::AppConfig&,
                                                  SettingsActionResult& out) noexcept {
    if (open_wheel_slot_ < 0) return false;
    const Rect pop = ComputeWheelDropdownRect(dpi);
    int32_t new_opt = -1;
    if (pop.Contains(x, y)) {
        const auto opts = GetGestureCommandOptions();
        const float pad = DpToPx(4.0f, dpi), item_h = DpToPx(26.0f, dpi);
        const int32_t opt_cnt = static_cast<int32_t>(opts.size());
        const int32_t max_vis = static_cast<int32_t>(std::max(1.0f, std::floor((pop.h - pad * 2.0f) / item_h)));
        const int32_t scroll_off = std::clamp(dropdown_scroll_off_, 0, std::max(0, opt_cnt - max_vis));
        const int32_t rel = static_cast<int32_t>((y - pop.y - pad) / item_h);
        if (rel >= 0 && rel < max_vis && (scroll_off + rel) < opt_cnt) new_opt = scroll_off + rel;
    }
    if (new_opt != hover_dropdown_opt_) { hover_dropdown_opt_ = new_opt; out.needs_redraw = true; }
    return true;
}

bool SettingsView::HandleWheelDropdownPointerDown(float x, float y, float dpi,
                                                  qv::core::AppConfig& cfg,
                                                  SettingsActionResult& out) noexcept {
    if (open_wheel_slot_ < 0) return false;
    const Rect pop = ComputeWheelDropdownRect(dpi);
    if (pop.Contains(x, y)) {
        const auto opts = GetGestureCommandOptions();
        const float pad = DpToPx(4.0f, dpi), item_h = DpToPx(26.0f, dpi);
        const int32_t opt_cnt = static_cast<int32_t>(opts.size());
        const int32_t max_vis = static_cast<int32_t>(std::max(1.0f, std::floor((pop.h - pad * 2.0f) / item_h)));
        const int32_t scroll_off = std::clamp(dropdown_scroll_off_, 0, std::max(0, opt_cnt - max_vis));
        const int32_t rel = static_cast<int32_t>((y - pop.y - pad) / item_h);
        const int32_t pick = scroll_off + rel;
        if (rel >= 0 && rel < max_vis && pick >= 0 && pick < opt_cnt) {
            WriteWheelAction(cfg, open_wheel_slot_, opts[static_cast<size_t>(pick)].value_key);
            out.config_changed = true;
            out.dirty_domain_mask |= qv::core::kDomControls;
        }
    }
    open_wheel_slot_ = -1;
    hover_dropdown_opt_ = -1;
    dropdown_scroll_off_ = 0;
    out.needs_redraw = true;
    return true;
}

void SettingsView::HandleWheelEditorClick(float x, float y, bool is_right,
                                          qv::core::AppConfig& cfg,
                                          SettingsActionResult& out) noexcept {
    const int32_t sec = HitTestWheelSector(x, y);
    if (sec < 0) return;
    if (is_right) {
        WriteWheelAction(cfg, sec, {});
        open_wheel_slot_ = -1;
        out.config_changed = true;
        out.dirty_domain_mask |= qv::core::kDomControls;
        out.needs_redraw = true;
    } else {
        open_wheel_slot_ = sec;
        open_dropdown_idx_ = -1;
        hover_dropdown_opt_ = FindGestureOptIndex(ReadWheelAction(cfg, sec));
        const auto opts = GetGestureCommandOptions();
        InitDropdownScroll(hover_dropdown_opt_, static_cast<int32_t>(opts.size()),
                           ComputeWheelDropdownRect(last_dpi_).h, last_dpi_);
        out.needs_redraw = true;
    }
}

bool SettingsView::HandleHotkeyBindKeyDown(uint32_t vk, uint8_t mods,
                                            qv::core::AppConfig& cfg,
                                            SettingsActionResult& out) noexcept {
    if (capturing_hotkey_schema_ < 0) return false;
    const auto schema = GetSettingsSchema();
    if (static_cast<size_t>(capturing_hotkey_schema_) >= schema.size()) {
        capturing_hotkey_schema_ = -1;
        return true;
    }
    if (vk == kVkEscape) {
        capturing_hotkey_schema_ = -1;
        out.needs_redraw = true;
        return true;
    }
    if (qv::core::IsModifierOnlyVk(static_cast<uint16_t>(vk))) {
        return true;
    }
    const auto& d = schema[static_cast<size_t>(capturing_hotkey_schema_)];
    const uint8_t hk_mods = static_cast<uint8_t>(mods & qv::core::kHkModMask);
    const bool clear_key = (vk == kVkBack || vk == kVkDelete) && hk_mods == 0u;
    const auto res = clear_key
                         ? qv::core::SetHotkeyBinding(cfg.hotkey_rules, d.unit_suffix, 0u, 0u)
                         : qv::core::AddHotkeyBinding(cfg.hotkey_rules, d.unit_suffix,
                                                      static_cast<uint16_t>(vk), hk_mods);
    conflict_schema_ = res.cleared_conflict ? capturing_hotkey_schema_ : -1;
    capturing_hotkey_schema_ = -1;
    if (res.changed) {
        out.config_changed = true;
        out.dirty_domain_mask |= d.domain_mask;
    }
    out.needs_redraw = true;
    return true;
}

bool SettingsView::HandleWheelDropdownKeyDown(uint32_t vk, qv::core::AppConfig& cfg,
                                              SettingsActionResult& out) noexcept {
    if (open_wheel_slot_ < 0) return false;
    const auto opts = GetGestureCommandOptions();
    const int32_t cnt = static_cast<int32_t>(opts.size());
    if (vk == kVkEscape) { open_wheel_slot_ = -1; hover_dropdown_opt_ = -1; dropdown_scroll_off_ = 0; out.needs_redraw = true; }
    else if (vk == kVkUp && cnt > 0) {
        hover_dropdown_opt_ = std::max(0, hover_dropdown_opt_ - 1);
        EnsureDropdownItemVisible(hover_dropdown_opt_, cnt, ComputeWheelDropdownRect(last_dpi_).h, last_dpi_);
        out.needs_redraw = true;
    } else if (vk == kVkDown && cnt > 0) {
        hover_dropdown_opt_ = std::min(cnt - 1, hover_dropdown_opt_ + 1);
        EnsureDropdownItemVisible(hover_dropdown_opt_, cnt, ComputeWheelDropdownRect(last_dpi_).h, last_dpi_);
        out.needs_redraw = true;
    } else if (vk == kVkReturn && hover_dropdown_opt_ >= 0 && hover_dropdown_opt_ < cnt) {
        WriteWheelAction(cfg, open_wheel_slot_, opts[static_cast<size_t>(hover_dropdown_opt_)].value_key);
        open_wheel_slot_ = -1;
        hover_dropdown_opt_ = -1;
        dropdown_scroll_off_ = 0;
        out.config_changed = true;
        out.dirty_domain_mask |= qv::core::kDomControls;
        out.needs_redraw = true;
    }
    return true;
}

} // namespace qv::ui
