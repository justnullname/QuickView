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
    const uint8_t max_vis = static_cast<uint8_t>(std::max(1.0f, std::floor((pop.h - pad * 2.0f) / item_h)));
    const int32_t scroll_off = (d.option_count > max_vis && cur_val >= max_vis)
                                   ? std::min<int32_t>(cur_val - max_vis + 1, d.option_count - max_vis)
                                   : 0;
    for (uint8_t k = 0; k < max_vis && (scroll_off + k) < d.option_count; ++k) {
        const int32_t oi = scroll_off + k;
        const Rect ir{pop.x + pad, pop.y + pad + static_cast<float>(k) * item_h, pop.w - pad * 2.0f, item_h};
        const bool sel = (oi == cur_val);
        const bool hov = (oi == hover_dropdown_opt_);
        if (sel) PushPopupRect(b, ir, DpToPx(6.0f, s), tok.accent);
        else if (hov) PushPopupRect(b, ir, DpToPx(6.0f, s), tok.bg_hover);
        const float ty = ir.CenterY() - font_px * 0.65f;
        const std::string_view lbl = ResolveOptionLabel(tok.resolved_language, d.options[oi]);
        b.PushTextRun(lbl, ir.x + DpToPx(10.0f, s), ty, ir.w - DpToPx(20.0f, s),
                      font_px, sel ? tok.accent_fg : tok.fg_normal, tok.locale_bcp47, sel);
    }
}

void SettingsView::EmitHoverTooltips(qv::rhi::ISdfUiBatcher& b, const UiTokens& tok) const noexcept {
    if (open_dropdown_idx_ >= 0) return;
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

} // namespace qv::ui
