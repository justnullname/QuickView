#include "qv_ui/settings_view.h"
#include "qv_core/str_util.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace qv::ui {

namespace {

void PushFlatRect(qv::rhi::ISdfUiBatcher& b, const Rect& r, float radius,
                  uint32_t fill, uint32_t border = 0u, float bw = 0.0f,
                  const Rect* clip_rect = nullptr, float squircle_n = 2.0f) noexcept {
    if (r.Empty()) return;
    qv::rhi::SdfPrimitive p{};
    r.ToArray(p.rect);
    p.corner_radius = std::min(radius, std::min(r.w, r.h) * 0.5f);
    p.squircle_n = squircle_n;
    p.fill_rgba8 = fill;
    p.border_rgba8 = border;
    p.border_width = bw;
    p.glass_strength = 0.0f;
    if (clip_rect && !clip_rect->Empty()) clip_rect->ToBoundsArray(p.clip_rect);
    b.PushPrimitive(p);
}

void PushDimmer(qv::rhi::ISdfUiBatcher& b, const UiTokens& tok, float vw, float vh) noexcept {
    if (!tok.glass_ambient_dimmer) return;
    qv::rhi::SdfPrimitive dim{};
    dim.rect[2] = vw;
    dim.rect[3] = vh;
    dim.fill_rgba8 = tok.is_dark ? 0x55000000u : 0x3DF0F2F6u;
    b.PushPrimitive(dim);
}

uint32_t RecessedFill(const UiTokens& tok) noexcept {
    return tok.is_dark ? 0x2E000000u : 0x12000000u;
}

void EmitSwatchRow(qv::rhi::ISdfUiBatcher& b, float s, const Rect& ctrl_rect,
                   std::span<const AccentSwatch> sws, int32_t active_idx, int32_t hover_idx) noexcept {
    if (sws.empty()) return;
    const float sw_d = DpToPx(20.0f, s), gap = DpToPx(6.0f, s);
    float sx = ctrl_rect.Right() - (static_cast<float>(sws.size()) * sw_d +
                                    static_cast<float>(sws.size() - 1u) * gap);
    for (size_t k = 0; k < sws.size(); ++k) {
        const Rect sr{sx, ctrl_rect.CenterY() - sw_d * 0.5f, sw_d, sw_d};
        const bool match = (static_cast<int32_t>(k) == active_idx);
        const bool hov = (static_cast<int32_t>(k) == hover_idx);
        PushFlatRect(b, sr, sw_d * 0.5f, sws[k].argb8,
                     (match || hov) ? 0xFFFFFFFFu : 0x44000000u,
                     match ? DpToPx(2.0f, s) : 1.0f);
        sx += sw_d + gap;
    }
}

int32_t FindMatchingRgbSwatch(std::span<const AccentSwatch> sws, float r, float g, float b) noexcept {
    for (size_t k = 0; k < sws.size(); ++k) {
        if (std::fabs(r - sws[k].r) < 0.03f && std::fabs(g - sws[k].g) < 0.03f &&
            std::fabs(b - sws[k].b) < 0.03f) {
            return static_cast<int32_t>(k);
        }
    }
    return -1;
}

} // namespace

TextField* SettingsView::ActiveTextField() noexcept {
    if (!open_) return nullptr;
    if (edit_pl_card_ >= 0 && plugin_str_field_.IsFocused()) return &plugin_str_field_;
    if (inline_edit_idx_ >= 0 && inline_num_field_.IsFocused()) return &inline_num_field_;
    if (search_field_.IsFocused()) return &search_field_;
    return nullptr;
}

const TextField* SettingsView::ActiveTextField() const noexcept {
    if (!open_) return nullptr;
    if (edit_pl_card_ >= 0 && plugin_str_field_.IsFocused()) return &plugin_str_field_;
    if (inline_edit_idx_ >= 0 && inline_num_field_.IsFocused()) return &inline_num_field_;
    if (search_field_.IsFocused()) return &search_field_;
    return nullptr;
}

void SettingsView::EnsureSearchPlaceholder(Language lang) noexcept {
    if (last_placeholder_lang_ != lang) {
        last_placeholder_lang_ = lang;
        search_field_.SetPlaceholder(GetString(lang, StringId::Settings_Search_Placeholder));
    }
}

void SettingsView::FormatSliderValue(const SettingControlDesc& d, const qv::core::AppConfig& cfg,
                                     char buf[32]) const noexcept {
    const float v = d.get_float ? d.get_float(cfg) : 0.0f;
    if (d.is_int_slider || d.decimals == 0u) {
        std::snprintf(buf, 32, "%.0f%.*s", static_cast<double>(v),
                      static_cast<int>(d.unit_suffix.size()), d.unit_suffix.data());
    } else if (d.decimals == 1u) {
        std::snprintf(buf, 32, "%.1f%.*s", static_cast<double>(v),
                      static_cast<int>(d.unit_suffix.size()), d.unit_suffix.data());
    } else {
        std::snprintf(buf, 32, "%.2f%.*s", static_cast<double>(v),
                      static_cast<int>(d.unit_suffix.size()), d.unit_suffix.data());
    }
}

void SettingsView::ClampScroll(float dpi_scale) noexcept {
    (void)dpi_scale;
    const float max_scroll = std::max(0.0f, content_total_h_px_ - content_rect_.h);
    scroll_y_px_ = std::clamp(scroll_y_px_, 0.0f, max_scroll);
}

Rect SettingsView::ComputePanelRect(float vw, float vh, float dpi) const noexcept {
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    const float w = std::max(DpToPx(320.0f, s), std::min(DpToPx(kMaxWidthDp, s), vw - DpToPx(32.0f, s)));
    const float h = std::max(DpToPx(280.0f, s), std::min(DpToPx(kMaxHeightDp, s), vh - DpToPx(48.0f, s)));
    return Rect{std::floor((vw - w) * 0.5f + 0.5f),
                std::max(DpToPx(24.0f, s), std::floor((vh - h) * 0.5f + 0.5f)), w, h};
}

bool SettingsView::ComputeLayout(float vp_w, float vp_h, float dpi,
                                 const qv::core::AppConfig& cfg, Language lang) noexcept {
    if (!open_ || vp_w <= 1.0f || vp_h <= 1.0f) return false;
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    last_vp_w_ = vp_w; last_vp_h_ = vp_h; last_dpi_ = s;
    panel_rect_ = ComputePanelRect(vp_w, vp_h, s);

    // Full-height floating recessed sidebar inset 12dp from AmbientCloud outer bevel.
    sidebar_collapsed_ = (panel_rect_.w < DpToPx(kCollapseWidthDp, s));
    const float sb_inset = DpToPx(12.0f, s);
    const float sb_w = DpToPx(sidebar_collapsed_ ? kSidebarRailDp : kSidebarWideDp, s);
    sidebar_rect_ = Rect{panel_rect_.x + sb_inset, panel_rect_.y + sb_inset,
                         sb_w, std::max(40.0f, panel_rect_.h - sb_inset * 2.0f)};
    const float sb_mx = DpToPx(10.0f, s), sb_h = DpToPx(40.0f, s);
    float sy = sidebar_rect_.y + DpToPx(sidebar_collapsed_ ? 12.0f : 52.0f, s);
    for (size_t i = 0; i < static_cast<size_t>(SettingsSection::Count); ++i) {
        section_rects_[i] = Rect{sidebar_rect_.x + sb_mx, sy, sidebar_rect_.w - sb_mx * 2.0f, sb_h};
        sy += sb_h + DpToPx(5.0f, s);
    }

    Rect right_pane{sidebar_rect_.Right(), panel_rect_.y,
                    std::max(120.0f, panel_rect_.Right() - sidebar_rect_.Right()), panel_rect_.h};
    top_bar_rect_ = CutTop(right_pane, DpToPx(kTopBarDp, s), 0.0f);
    const float close_d = DpToPx(30.0f, s);
    close_rect_ = Rect{top_bar_rect_.Right() - DpToPx(20.0f, s) - close_d,
                       top_bar_rect_.CenterY() - close_d * 0.5f, close_d, close_d};
    const float search_h = DpToPx(32.0f, s);
    const float max_sw = std::min(DpToPx(230.0f, s), std::max(DpToPx(110.0f, s), right_pane.w * 0.42f));
    search_rect_ = Rect{close_rect_.x - DpToPx(10.0f, s) - max_sw,
                        top_bar_rect_.CenterY() - search_h * 0.5f, max_sw, search_h};

    const std::string_view query = qv::core::TrimAscii(search_field_.Text());
    const bool searching = !query.empty();
    const float pad_x = DpToPx(22.0f, s), pad_y = DpToPx(10.0f, s), sb_track_w = DpToPx(10.0f, s);
    float sub_top_off = 0.0f;
    if (!searching && active_section_ == SettingsSection::Controls) {
        const float sub_h = DpToPx(28.0f, s);
        const float avail_w = std::max(100.0f, right_pane.w - pad_x * 2.0f - sb_track_w);
        const float sub_w = std::min(DpToPx(480.0f, s), avail_w);
        controls_subtab_rect_ = Rect{right_pane.x + pad_x, right_pane.y + pad_y, sub_w, sub_h};
        sub_top_off = sub_h + DpToPx(10.0f, s);
    } else {
        controls_subtab_rect_ = Rect{};
    }
    scrollbar_rect_ = Rect{right_pane.Right() - DpToPx(6.0f, s) - sb_track_w, right_pane.y + pad_y + sub_top_off,
                           sb_track_w, std::max(0.0f, right_pane.h - pad_y * 2.0f - sub_top_off)};
    content_rect_ = Rect{right_pane.x + pad_x, right_pane.y + pad_y + sub_top_off,
                         std::max(100.0f, right_pane.w - pad_x * 2.0f - sb_track_w),
                         std::max(40.0f, right_pane.h - pad_y * 2.0f - sub_top_off)};

    rows_.clear();
    RefreshExtBindableCommands(cfg);
    const auto schema = GetSettingsSchema();

    const float ctrl_w = std::min(DpToPx(244.0f, s), std::max(DpToPx(140.0f, s), content_rect_.w * 0.48f));
    float y_cur = content_rect_.y - scroll_y_px_ + DpToPx(4.0f, s);
    bool seen_header = false;
    int32_t ctrl_sub = 0;

    for (size_t i = 0; i < schema.size(); ++i) {
        const auto& d = schema[i];
        if (d.section == SettingsSection::Controls && d.kind == SettingControlKind::Header) {
            if (d.label_id == StringId::Settings_Group_GestureWheel) ctrl_sub = 1;
            else if (d.label_id == StringId::Settings_Tab_Shortcuts) ctrl_sub = 2;
            else if (d.label_id == StringId::Settings_ControlSub_Behavior) ctrl_sub = 3;
        }
        if (!IsSettingVisible(d, cfg, installed_plugins_)) continue;
        if (searching) {
            if (!MatchesSettingsSearch(d, lang, query)) continue;
        } else {
            if (d.section != active_section_) continue;
            if (active_section_ == SettingsSection::Controls) {
                if (ctrl_sub != controls_subtab_) continue;
                if (d.kind == SettingControlKind::Header && ctrl_sub != 3) continue;
            }
        }

        if (d.kind == SettingControlKind::Header) {
            if (seen_header) y_cur += DpToPx(18.0f, s);
            LayoutRow lr{};
            lr.schema_idx = static_cast<int32_t>(i);
            lr.is_first_header = !seen_header;
            lr.row_rect = Rect{content_rect_.x, y_cur, content_rect_.w, DpToPx(kHeaderHeightDp, s)};
            rows_.push_back(lr);
            y_cur += DpToPx(kHeaderHeightDp, s) + DpToPx(6.0f, s);
            seen_header = true;
            continue;
        }

        const float rh = (d.kind == SettingControlKind::PluginList) ? ComputePluginListHeight(s, cfg)
                       : (d.kind == SettingControlKind::MouseGestureList) ? ComputeMouseGestureListHeight(s, cfg)
                       : (d.kind == SettingControlKind::GestureWheelEditor) ? DpToPx(kWheelEditorHeightDp, s)
                       : (d.kind == SettingControlKind::InfoCard) ? DpToPx(kInfoCardHeightDp, s)
                       : DpToPx(kRowHeightDp, s);
        LayoutRow lr{};
        lr.schema_idx = static_cast<int32_t>(i);
        lr.is_search_result = searching;
        lr.row_rect = Rect{content_rect_.x, y_cur, content_rect_.w, rh};
        const float ch = DpToPx(26.0f, s);
        const bool is_swatch = (d.kind == SettingControlKind::AccentSwatches ||
                                d.kind == SettingControlKind::GlassTintSwatches ||
                                d.kind == SettingControlKind::CanvasBgSwatches);
        const bool is_full = (d.kind == SettingControlKind::GestureWheelEditor ||
                              d.kind == SettingControlKind::MouseGestureList ||
                              d.kind == SettingControlKind::PluginList);
        const float cw = is_full ? content_rect_.w
                       : (d.kind == SettingControlKind::Toggle) ? DpToPx(42.0f, s)
                       : (d.kind == SettingControlKind::ActionButton) ? DpToPx(124.0f, s)
                       : (d.kind == SettingControlKind::HotkeyBind) ? std::min(DpToPx(290.0f, s), std::max(DpToPx(140.0f, s), content_rect_.w * 0.54f))
                       : is_swatch ? DpToPx(168.0f, s)
                       : ctrl_w;
        lr.ctrl_rect = is_full
                           ? lr.row_rect
                           : Rect{lr.row_rect.Right() - cw - DpToPx(8.0f, s), lr.row_rect.CenterY() - ch * 0.5f, cw, ch};
        if (d.is_modified && d.is_modified(cfg)) {
            const float rd = DpToPx(22.0f, s);
            lr.reset_rect = Rect{lr.ctrl_rect.x - DpToPx(6.0f, s) - rd, lr.row_rect.CenterY() - rd * 0.5f, rd, rd};
        }
        rows_.push_back(lr);
        y_cur += rh;
    }

    if (searching || (active_section_ == SettingsSection::Controls && controls_subtab_ == 2)) {
        AppendExtHotkeyLayoutRows(searching, query, s, y_cur);
    }

    content_total_h_px_ = (y_cur + DpToPx(8.0f, s) + scroll_y_px_) - content_rect_.y;
    ClampScroll(s);
    return true;
}

void SettingsView::Emit(qv::rhi::ISdfUiBatcher& b, const UiTokens& tok,
                        float vw, float vh, const qv::core::AppConfig& cfg) noexcept {
    if (!open_ || vw <= 1.0f || vh <= 1.0f) return;
    EnsureSearchPlaceholder(tok.resolved_language);
    if (!ComputeLayout(vw, vh, tok.dpi_scale, cfg, tok.resolved_language)) return;
    hk_row_cache_.clear();
    gesture_row_cache_.clear();

    const float s = tok.dpi_scale, bw1 = std::max(1.0f, DpToPx(1.0f, s));
    const auto lang = tok.resolved_language;
    const float body_px = tok.font_body_dip * s, cap_px = tok.font_caption_dip * s;
    const bool searching = !qv::core::TrimAscii(search_field_.Text()).empty();

    // 1. Canonical AmbientCloud modal island (ZERO ad-hoc glass overrides!)
    PushDimmer(b, tok, vw, vh);
    widgets::DrawSurface(b, tok, SurfaceVariant::AmbientCloud, panel_rect_, DpToPx(16.0f, s), 1.0f);
    float p_arr[4]{};
    panel_rect_.ToArray(p_arr);
    b.SetAdaptiveGlyphLuma(tok.glass_enabled, p_arr);

    // 2. Full-height inset floating sidebar rail + resting accent plinth + spring ModalDroplet (<=1 glass)
    PushFlatRect(b, sidebar_rect_, DpToPx(12.0f, s), tok.is_dark ? 0x22080A10u : 0x10000000u,
                 ScaleColorAlpha(tok.border_subtle, 0.45f), bw1, nullptr, 4.0f);
    if (!sidebar_collapsed_) {
        const float st_px = (tok.font_title_dip + 2.0f) * s;
        b.PushTextRun(GetString(lang, StringId::Settings_Title),
                      sidebar_rect_.x + DpToPx(16.0f, s), sidebar_rect_.y + DpToPx(16.0f, s),
                      sidebar_rect_.w - DpToPx(24.0f, s), st_px, tok.fg_normal, tok.locale_bcp47, true);
    }
    const int32_t act_idx = searching ? -1 : static_cast<int32_t>(active_section_);
    const auto sections = GetSettingsSections();
    if (act_idx >= 0 && static_cast<size_t>(act_idx) < sections.size()) {
        PushFlatRect(b, section_rects_[static_cast<size_t>(act_idx)], DpToPx(10.0f, s),
                     ScaleColorAlpha(tok.accent, tok.is_dark ? 0.20f : 0.14f),
                     ScaleColorAlpha(tok.accent, 0.48f), bw1, nullptr, 4.0f);
    }
    if (tok.glass_enabled && sb_lens_init_ && sb_lens_alpha_ > 0.01f) {
        const Rect& ref = section_rects_[0];
        const Rect lens_r{ref.x, sb_lens_cy_ - ref.h * 0.5f, ref.w, ref.h};
        const bool adj = (act_idx >= 0 && hover_section_ >= 0 && std::abs(hover_section_ - act_idx) == 1);
        auto dp = tok.BuildSurfacePrimitive(SurfaceVariant::ModalDroplet, lens_r, DpToPx(10.0f, s), sb_lens_alpha_);
        if (adj) {
            section_rects_[static_cast<size_t>(act_idx)].ToArray(dp.partner_rect);
            dp.partner_corner_radius = DpToPx(10.0f, s);
            dp.smin_k = DpToPx(12.0f, s);
        }
        if (sb_ripple_t_ < 0.999f) {
            dp.ripple_center[0] = sb_ripple_xy_[0]; dp.ripple_center[1] = sb_ripple_xy_[1];
            dp.ripple_radius_px = DpToPx(8.0f + sb_ripple_t_ * 68.0f, s);
            dp.ripple_strength = std::sin(3.14159265f * sb_ripple_t_) * (1.0f - sb_ripple_t_) * 0.85f;
        }
        b.PushPrimitive(dp);
    }
    for (size_t i = 0; i < sections.size(); ++i) {
        const Rect& sr = section_rects_[i];
        const bool active = (static_cast<int32_t>(i) == act_idx);
        const bool hov = (static_cast<int32_t>(i) == hover_section_);
        if (!tok.glass_enabled && hov && !active) PushFlatRect(b, sr, DpToPx(10.0f, s), ScaleColorAlpha(tok.bg_hover, 0.70f));
        const uint32_t ic_col = active ? tok.accent_hover : (hov ? tok.fg_normal : tok.fg_muted);
        const uint32_t tx_col = (active || hov) ? tok.fg_normal : tok.fg_muted;
        const float ic_sz = DpToPx(16.0f, s);
        if (sidebar_collapsed_) {
            const Rect ir = CenterIn(sr, ic_sz, ic_sz);
            (void)b.PushVectorIcon(sections[i].icon_id, ir.x, ir.y, ir.w, ic_col);
        } else {
            const float ix = sr.x + DpToPx(14.0f, s);
            (void)b.PushVectorIcon(sections[i].icon_id, ix, sr.CenterY() - ic_sz * 0.5f, ic_sz, ic_col);
            b.PushTextRun(GetString(lang, sections[i].title_id), ix + ic_sz + DpToPx(10.0f, s),
                          sr.CenterY() - body_px * 0.65f,
                          std::max(16.0f, sr.Right() - (ix + ic_sz + DpToPx(14.0f, s))),
                          body_px, tx_col, tok.locale_bcp47, active);
        }
    }
    if (!sidebar_collapsed_) {
        const uint32_t hint_col = ScaleColorAlpha(tok.fg_muted, 0.72f);
        const float hx = sidebar_rect_.x + DpToPx(16.0f, s), hw = std::max(24.0f, sidebar_rect_.w - DpToPx(24.0f, s));
        const float line_h = cap_px * 1.35f, hy = sidebar_rect_.Bottom() - DpToPx(14.0f, s) - line_h * 2.0f;
        b.PushTextRun(GetString(lang, StringId::Settings_Hint_CtrlTab), hx, hy, hw, cap_px, hint_col, tok.locale_bcp47, false);
        b.PushTextRun(GetString(lang, StringId::Settings_Hint_CtrlF), hx, hy + line_h, hw, cap_px, hint_col, tok.locale_bcp47, false);
    }

    // 3. Spacious right header (zero occluded ModalDroplet on close/search!)
    const float hdr_px = (tok.font_title_dip + 2.0f) * s;
    const StringId hdr_id = searching ? StringId::Settings_Title : GetSettingsSectionDesc(active_section_).title_id;
    b.PushTextRun(GetString(lang, hdr_id), content_rect_.x, top_bar_rect_.CenterY() - hdr_px * 0.62f,
                  std::max(40.0f, search_rect_.x - content_rect_.x - DpToPx(14.0f, s)),
                  hdr_px, tok.fg_normal, tok.locale_bcp47, true);
    PushFlatRect(b, close_rect_, close_rect_.h * 0.5f, hover_close_ ? tok.danger : tok.bg_hover);
    const Rect cx_ic = CenterIn(close_rect_, DpToPx(12.0f, s), DpToPx(12.0f, s));
    (void)b.PushVectorIcon("ui.close", cx_ic.x, cx_ic.y, cx_ic.w, hover_close_ ? tok.danger_fg : tok.fg_normal);
    search_field_.Emit(b, tok, search_rect_, 1.0f);
    PushFlatRect(b, Rect{content_rect_.x, top_bar_rect_.Bottom(), content_rect_.w, 1.0f}, 0.0f,
                 ScaleColorAlpha(tok.divider, 0.55f));
    EmitControlsSubTabBar(b, tok);

    // 4. Right open-pane scrollable rows (ZERO SubCard fog, CPU-clipped to content_rect_)
    if (rows_.empty()) {
        const std::string_view empty_txt = GetString(lang, StringId::Settings_Search_NoResults);
        const float tw = b.MeasureTextWidthPx(empty_txt, body_px, tok.locale_bcp47, false);
        b.PushTextRun(empty_txt, content_rect_.CenterX() - tw * 0.5f,
                      content_rect_.CenterY() - body_px * 0.65f, content_rect_.w - DpToPx(24.0f, s),
                      body_px, tok.fg_muted, tok.locale_bcp47, false);
    }

    const uint32_t recessed = RecessedFill(tok);
    const auto schema = GetSettingsSchema();
    for (auto& lr : rows_) {
        if (lr.schema_idx >= static_cast<int32_t>(schema.size())) {
            if (lr.row_rect.y >= content_rect_.y - 1.0f && lr.row_rect.Bottom() <= content_rect_.Bottom() + 1.0f) {
                EmitExtHotkeyRow(b, tok, lr, cfg);
            }
            continue;
        }
        const auto& d = schema[static_cast<size_t>(lr.schema_idx)];
        if (d.kind == SettingControlKind::PluginList) {
            if (lr.row_rect.Bottom() >= content_rect_.y - 1.0f && lr.row_rect.y <= content_rect_.Bottom() + 1.0f) EmitPluginList(b, tok, lr.row_rect, cfg);
            continue;
        }
        if (d.kind == SettingControlKind::MouseGestureList) {
            if (lr.row_rect.Bottom() < content_rect_.y - 1.0f || lr.row_rect.y > content_rect_.Bottom() + 1.0f) continue;
            EmitMouseGestureList(b, tok, lr.row_rect, cfg);
            continue;
        }
        if (d.kind == SettingControlKind::GestureWheelEditor) {
            if (lr.row_rect.Bottom() < content_rect_.y - 1.0f || lr.row_rect.y > content_rect_.Bottom() + 1.0f) continue;
            EmitGestureWheelEditor(b, tok, lr.row_rect, cfg);
            continue;
        }
        if (lr.row_rect.y < content_rect_.y - 1.0f || lr.row_rect.Bottom() > content_rect_.Bottom() + 1.0f) continue;
        if (d.kind == SettingControlKind::Header) {
            if (!lr.is_first_header) {
                PushFlatRect(b, Rect{lr.row_rect.x, lr.row_rect.y - DpToPx(7.0f, s), lr.row_rect.w, 1.0f}, 0.0f,
                             ScaleColorAlpha(tok.divider, 0.42f));
            }
            const float sub_px = tok.font_subtitle_dip * s;
            b.PushTextRun(GetString(lang, d.label_id), lr.row_rect.x + DpToPx(8.0f, s),
                          lr.row_rect.CenterY() - sub_px * 0.62f,
                          lr.row_rect.w - DpToPx(16.0f, s), sub_px, tok.fg_normal, tok.locale_bcp47, true);
            continue;
        }
        if (d.kind == SettingControlKind::InfoCard) {
            const float pad_x = DpToPx(8.0f, s);
            const std::string_view title = (d.section == SettingsSection::System)
                                               ? std::string_view("QuickView v7.0 \xC2\xB7 x64")
                                               : GetString(lang, d.label_id);
            b.PushTextRun(title, lr.row_rect.x + pad_x, lr.row_rect.y + DpToPx(10.0f, s),
                          lr.row_rect.w - pad_x * 2.0f, tok.font_subtitle_dip * s,
                          tok.fg_normal, tok.locale_bcp47, true);
            if (d.action_label_id != StringId::Count) {
                b.PushTextRun(GetString(lang, d.action_label_id), lr.row_rect.x + pad_x,
                              lr.row_rect.y + DpToPx(32.0f, s), lr.row_rect.w - pad_x * 2.0f,
                              cap_px, tok.fg_muted, tok.locale_bcp47, false);
            }
            continue;
        }

        const bool row_hov = (hover_row_schema_ == lr.schema_idx);
        const bool ctrl_hov = (hover_ctrl_schema_ == lr.schema_idx);
        if (row_hov) PushFlatRect(b, lr.row_rect, DpToPx(8.0f, s), ScaleColorAlpha(tok.bg_hover, 0.50f));

        // Row label + optional (i) info badge + optional search section caption
        const float lbl_x = lr.row_rect.x + DpToPx(8.0f, s);
        const float max_lbl_r = lr.reset_rect.Empty() ? (lr.ctrl_rect.x - DpToPx(10.0f, s))
                                                      : (lr.reset_rect.x - DpToPx(6.0f, s));
        const bool has_tip = (d.tooltip_id != StringId::Count);
        const float info_box = DpToPx(18.0f, s), info_gap = DpToPx(4.0f, s);
        const float max_lbl_w = std::max(24.0f, max_lbl_r - lbl_x - (has_tip ? (info_box + info_gap) : 0.0f));
        const std::string_view lbl = GetString(lang, d.label_id);
        const float ly = lr.is_search_result ? (lr.row_rect.y + DpToPx(5.0f, s))
                                             : (lr.row_rect.CenterY() - body_px * 0.65f);
        b.PushTextRun(lbl, lbl_x, ly, max_lbl_w, body_px, tok.fg_normal, tok.locale_bcp47, false);
        if (has_tip) {
            const float tw = std::min(max_lbl_w, b.MeasureTextWidthPx(lbl, body_px, tok.locale_bcp47, false));
            const float ix = std::min(max_lbl_r - info_box, lbl_x + tw + info_gap);
            const float iy = lr.is_search_result ? (lr.row_rect.y + DpToPx(3.0f, s))
                                                 : (lr.row_rect.CenterY() - info_box * 0.5f);
            lr.info_rect = Rect{ix, iy, info_box, info_box};
            const Rect ic = CenterIn(lr.info_rect, DpToPx(13.0f, s), DpToPx(13.0f, s));
            const bool ihov = (hover_info_schema_ == lr.schema_idx);
            (void)b.PushVectorIcon("view.info", ic.x, ic.y, ic.w,
                                   ihov ? tok.accent : ScaleColorAlpha(tok.fg_muted, 0.72f));
        }
        if (lr.is_search_result) {
            const auto& sec = GetSettingsSectionDesc(d.section);
            b.PushTextRun(GetString(lang, sec.title_id), lbl_x, lr.row_rect.y + DpToPx(21.0f, s),
                          max_lbl_w, DpToPx(10.0f, s), tok.fg_muted, tok.locale_bcp47, false);
        }

        // Per-row modified reset icon button (crisp 12dp transform.rotate_left)
        if (!lr.reset_rect.Empty()) {
            const bool rhov = (hover_reset_schema_ == lr.schema_idx);
            if (rhov) PushFlatRect(b, lr.reset_rect, lr.reset_rect.h * 0.5f, tok.bg_hover);
            const Rect ic = CenterIn(lr.reset_rect, DpToPx(12.0f, s), DpToPx(12.0f, s));
            (void)b.PushVectorIcon("transform.rotate_left", ic.x, ic.y, ic.w,
                                   rhov ? tok.accent : tok.fg_muted);
        }

        switch (d.kind) {
            case SettingControlKind::Toggle: {
                widgets::ToggleOpts to{};
                to.variant = widgets::ToggleVariant::Switch;
                to.checked = d.get_bool ? d.get_bool(cfg) : false;
                to.hovered = ctrl_hov;
                widgets::DrawToggle(b, tok, lr.ctrl_rect, to);
                break;
            }
            case SettingControlKind::Segmented: {
                std::string_view labels[8]{};
                const size_t cnt = std::min<size_t>(d.option_count, 8u);
                for (size_t k = 0; k < cnt; ++k) labels[k] = ResolveOptionLabel(lang, d.options[k]);
                widgets::SegmentedOpts so{};
                so.items = std::span<const std::string_view>(labels, cnt);
                so.selected_index = d.get_int ? d.get_int(cfg) : 0;
                so.hovered_index = row_hov ? hover_seg_idx_ : -1;
                widgets::DrawSegmentedControl(b, tok, lr.ctrl_rect, so);
                break;
            }
            case SettingControlKind::CycleDropdown: {
                const bool open_dd = (open_dropdown_idx_ == lr.schema_idx);
                const bool active_dd = ctrl_hov || open_dd;
                const uint32_t dd_fill = active_dd
                                             ? (tok.is_dark ? 0x22FFFFFFu : 0x1A000000u)
                                             : recessed;
                PushFlatRect(b, lr.ctrl_rect, lr.ctrl_rect.h * 0.5f, dd_fill,
                             active_dd ? tok.accent : tok.border_subtle, bw1);
                const int32_t idx = std::clamp<int32_t>(d.get_int ? d.get_int(cfg) : 0,
                                                        0, std::max<int32_t>(0, d.option_count - 1));
                const std::string_view cur_lbl = (d.options && d.option_count > 0)
                                                     ? ResolveOptionLabel(lang, d.options[idx])
                                                     : std::string_view{};
                b.PushTextRun(cur_lbl, lr.ctrl_rect.x + DpToPx(12.0f, s),
                              lr.ctrl_rect.CenterY() - body_px * 0.65f,
                              std::max(16.0f, lr.ctrl_rect.w - DpToPx(34.0f, s)),
                              body_px, tok.fg_normal, tok.locale_bcp47, false);
                const float cs = DpToPx(12.0f, s);
                (void)b.PushVectorIcon("ui.chevron_down", lr.ctrl_rect.Right() - DpToPx(20.0f, s),
                                       lr.ctrl_rect.CenterY() - cs * 0.5f, cs, tok.fg_muted);
                break;
            }
            case SettingControlKind::Slider: {
                if (inline_edit_idx_ == lr.schema_idx) {
                    inline_edit_rect_ = lr.ctrl_rect;
                    inline_num_field_.Emit(b, tok, lr.ctrl_rect, 1.0f);
                } else {
                    const float v = d.get_float ? d.get_float(cfg) : d.min_val;
                    const float span = std::max(0.0001f, d.max_val - d.min_val);
                    const bool s_hov = (drag_slider_schema_ == lr.schema_idx) || (row_hov && hover_slider_sub_ != 0);
                    char vbuf[32]{};
                    FormatSliderValue(d, cfg, vbuf);
                    widgets::PillSliderOpts ps{};
                    ps.value_01 = std::clamp((v - d.min_val) / span, 0.0f, 1.0f);
                    ps.value_text = std::string_view(vbuf);
                    ps.hovered = s_hov;
                    ps.sub_hover = (row_hov && drag_slider_schema_ < 0)
                                       ? static_cast<int8_t>(hover_slider_sub_)
                                       : static_cast<int8_t>(0);
                    widgets::DrawPillSlider(b, tok, lr.ctrl_rect, ps);
                }
                break;
            }
            case SettingControlKind::ActionButton: {
                widgets::ButtonOpts bo{};
                bo.variant = d.danger ? widgets::ButtonVariant::Danger : widgets::ButtonVariant::Secondary;
                bo.pill_shape = true;
                bo.label = (d.action_label_id != StringId::Count)
                               ? GetString(lang, d.action_label_id) : GetString(lang, d.label_id);
                bo.hovered = ctrl_hov;
                widgets::DrawButton(b, tok, lr.ctrl_rect, bo);
                break;
            }
            case SettingControlKind::AccentSwatches: {
                const auto sws = GetAccentSwatches();
                EmitSwatchRow(b, s, lr.ctrl_rect, sws,
                              FindMatchingRgbSwatch(sws, cfg.theme_custom_accent_r, cfg.theme_custom_accent_g, cfg.theme_custom_accent_b),
                              row_hov ? hover_swatch_idx_ : -1);
                break;
            }
            case SettingControlKind::GlassTintSwatches: {
                const auto sws = GetGlassTintSwatches();
                EmitSwatchRow(b, s, lr.ctrl_rect, sws,
                              FindMatchingRgbSwatch(sws, cfg.glass_custom_tint_r, cfg.glass_custom_tint_g, cfg.glass_custom_tint_b),
                              row_hov ? hover_swatch_idx_ : -1);
                break;
            }
            case SettingControlKind::CanvasBgSwatches: {
                const auto sws = GetCanvasBgSwatches();
                int32_t match = -1;
                for (size_t k = 0; k < sws.size(); ++k) {
                    if ((cfg.bg_color_rgba8 & 0x00FFFFFFu) == (sws[k].argb8 & 0x00FFFFFFu)) {
                        match = static_cast<int32_t>(k);
                        break;
                    }
                }
                EmitSwatchRow(b, s, lr.ctrl_rect, sws, match, row_hov ? hover_swatch_idx_ : -1);
                break;
            }
            case SettingControlKind::HotkeyBind:
                EmitHotkeyBindPill(b, tok, lr.schema_idx, d, lr.ctrl_rect, lr.reset_rect, cfg, ctrl_hov);
                break;
            default: break;
        }
    }

    // 5. Scrollbar, top-most dropdown popup, and hover tooltips (i) / reset
    const float max_scroll = std::max(0.0f, content_total_h_px_ - content_rect_.h);
    if (max_scroll > 1.0f) {
        widgets::ScrollBarOpts sbo{};
        sbo.content_ratio = content_rect_.h / std::max(1.0f, content_total_h_px_);
        sbo.scroll_pos_01 = scroll_y_px_ / max_scroll;
        sbo.hovered = hover_scrollbar_;
        sbo.dragging = drag_scrollbar_;
        widgets::DrawScrollBar(b, tok, scrollbar_rect_, sbo);
    }

    b.SetAdaptiveGlyphLuma(false);
    EmitDropdownPopup(b, tok, cfg);
    EmitWheelDropdownPopup(b, tok, cfg);
    EmitGestureDropdownPopup(b, tok, cfg);
    EmitPluginDropdownPopup(b, tok, cfg);
    EmitHoverTooltips(b, tok);
}

} // namespace qv::ui
