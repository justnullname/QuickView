#include "qv_ui/context_menu_view.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cmath>

namespace qv::ui {

namespace {

constexpr float kPanelPadDp = 6.0f;
constexpr float kTopTileHDp = 66.0f;
constexpr float kTopTileGapDp = 4.0f;
constexpr float kTopBottomGapDp = 6.0f;
constexpr float kTopIconDp = 21.0f;
constexpr float kItemHDp = 35.0f;
constexpr float kSepHDp = 9.0f;
constexpr float kItemIconDp = 16.0f;
constexpr float kCheckIconDp = 14.0f;
constexpr float kItemIconXDp = 14.0f;
constexpr float kItemTextXDp = 42.0f;
constexpr float kItemRightPadDp = 14.0f;
constexpr float kMinRootWDp = 240.0f;
constexpr float kDefaultRootWDp = 280.0f;
constexpr float kMaxRootWDp = 320.0f;
constexpr float kMinSubWDp = 210.0f;
constexpr float kMaxSubWDp = 300.0f;
constexpr float kCornerRDp = 8.0f;
constexpr float kScrollStepDp = 36.0f;

constexpr uint32_t kDangerRed = 0xFFEB3833u;
constexpr uint32_t kDangerHoverBg = 0x40D9261Au;

uint32_t ResolveBrightAccent(const UiTokens& tokens) noexcept {
    if (!tokens.is_dark) return tokens.accent;
    // Blend 45% toward warm off-white 0xFFF5EFE6 so dark/muted Windows accents remain luminous on recessed capsules.
    const float r = static_cast<float>((tokens.accent >> 16u) & 0xFFu) * 0.55f + 245.0f * 0.45f;
    const float g = static_cast<float>((tokens.accent >> 8u) & 0xFFu) * 0.55f + 239.0f * 0.45f;
    const float b = static_cast<float>(tokens.accent & 0xFFu) * 0.55f + 230.0f * 0.45f;
    return 0xFF000000u |
           (static_cast<uint32_t>(std::clamp<int>(static_cast<int>(std::lround(r)), 0, 255)) << 16u) |
           (static_cast<uint32_t>(std::clamp<int>(static_cast<int>(std::lround(g)), 0, 255)) << 8u) |
           static_cast<uint32_t>(std::clamp<int>(static_cast<int>(std::lround(b)), 0, 255));
}

bool IsInsideMainClient(int32_t x, int32_t y, int32_t w, int32_t h,
                        const int32_t mc[4]) noexcept {
    if (!mc || mc[2] <= 0 || mc[3] <= 0) return false;
    return x >= mc[0] && y >= mc[1] && (x + w) <= (mc[0] + mc[2]) && (y + h) <= (mc[1] + mc[3]);
}

float EstimateWidthPx(const qv::rhi::ISdfUiBatcher* b, std::string_view text,
                      float font_px, std::string_view locale) noexcept {
    if (text.empty()) return 0.0f;
    if (b) return b->MeasureTextWidthPx(text, font_px, locale, false);
    float units = 0.0f;
    for (size_t i = 0; i < text.size();) {
        const uint8_t ch = static_cast<uint8_t>(text[i]);
        if (ch < 0x80u) { units += 0.56f; i += 1u; }
        else if ((ch & 0xE0u) == 0xC0u) { units += 0.65f; i += 2u; }
        else if ((ch & 0xF0u) == 0xE0u) { units += 1.0f; i += 3u; }
        else { units += 1.0f; i += 4u; }
    }
    return units * font_px;
}

std::string EndEllipsizeUtf8(std::string_view utf8, float max_w_px, float font_px,
                             std::string_view locale, const qv::rhi::ISdfUiBatcher* b,
                             float& out_w_px) {
    if (utf8.empty()) {
        out_w_px = 0.0f;
        return {};
    }
    const float full_w = EstimateWidthPx(b, utf8, font_px, locale);
    if (max_w_px <= 1.0f || full_w <= max_w_px) {
        out_w_px = full_w;
        return std::string(utf8);
    }
    std::vector<size_t> bounds;
    bounds.reserve(utf8.size() + 1u);
    for (size_t i = 0; i < utf8.size();) {
        bounds.push_back(i);
        const uint8_t ch = static_cast<uint8_t>(utf8[i]);
        if (ch < 0x80u) i += 1u;
        else if ((ch & 0xE0u) == 0xC0u) i += 2u;
        else if ((ch & 0xF0u) == 0xE0u) i += 3u;
        else i += 4u;
        if (i > utf8.size()) i = utf8.size();
    }
    bounds.push_back(utf8.size());
    const float dots_w = EstimateWidthPx(b, "...", font_px, locale);
    if (bounds.size() <= 2u || dots_w >= max_w_px) {
        out_w_px = dots_w;
        return "...";
    }
    size_t lo = 0u;
    size_t hi = bounds.size() - 1u;
    std::string best = "...";
    float best_w = dots_w;
    while (lo < hi) {
        const size_t mid = (lo + hi + 1u) / 2u;
        std::string cand(utf8.substr(0u, bounds[mid]));
        cand += "...";
        const float cw = EstimateWidthPx(b, cand, font_px, locale);
        if (cw <= max_w_px) {
            best = std::move(cand);
            best_w = cw;
            lo = mid;
        } else {
            hi = mid - 1u;
        }
    }
    out_w_px = best_w;
    return best;
}

} // namespace

PopupPlacement ComputePopupPlacement(int32_t anchor_x, int32_t anchor_y,
                                     int32_t menu_w, int32_t menu_h,
                                     const int32_t work_area_xywh[4],
                                     const int32_t main_client_xywh[4],
                                     float dpi_scale) noexcept {
    PopupPlacement out{};
    const float s = (dpi_scale > 0.25f) ? dpi_scale : 1.0f;
    const int32_t margin = static_cast<int32_t>(std::lround(8.0f * s));
    const int32_t wl = work_area_xywh ? work_area_xywh[0] : 0;
    const int32_t wt = work_area_xywh ? work_area_xywh[1] : 0;
    const int32_t ww = (work_area_xywh && work_area_xywh[2] > 0) ? work_area_xywh[2] : 1920;
    const int32_t wh = (work_area_xywh && work_area_xywh[3] > 0) ? work_area_xywh[3] : 1080;
    const int32_t wr = wl + ww;
    const int32_t wb = wt + wh;

    const int32_t max_w = std::max(64, ww - margin * 2);
    const int32_t max_h = std::max(64, wh - margin * 2);
    out.w_px = std::clamp(menu_w, 1, max_w);
    out.max_visible_h_px = max_h;
    if (menu_h > max_h) {
        out.h_px = max_h;
        out.needs_scroll = true;
    } else {
        out.h_px = std::max(1, menu_h);
    }

    int32_t x = anchor_x;
    if (x + out.w_px > wr - margin) {
        x = anchor_x - out.w_px;
    }
    x = std::clamp(x, wl + margin, std::max(wl + margin, wr - margin - out.w_px));

    int32_t y = anchor_y;
    if (out.needs_scroll) {
        y = wt + margin;
    } else if (y + out.h_px > wb - margin) {
        y = anchor_y - out.h_px;
    }
    y = std::clamp(y, wt + margin, std::max(wt + margin, wb - margin - out.h_px));

    out.x_px = x;
    out.y_px = y;
    out.inside_main_client = IsInsideMainClient(x, y, out.w_px, out.h_px, main_client_xywh);
    return out;
}

PopupPlacement ComputeSubmenuPlacement(const int32_t parent_rect_xywh[4],
                                       int32_t row_y_local_px,
                                       int32_t sub_w, int32_t sub_h,
                                       const int32_t work_area_xywh[4],
                                       const int32_t main_client_xywh[4],
                                       float dpi_scale) noexcept {
    PopupPlacement out{};
    const float s = (dpi_scale > 0.25f) ? dpi_scale : 1.0f;
    const int32_t margin = static_cast<int32_t>(std::lround(8.0f * s));
    const int32_t overlap = static_cast<int32_t>(std::lround(4.0f * s));
    const int32_t pad = static_cast<int32_t>(std::lround(kPanelPadDp * s));

    const int32_t wl = work_area_xywh ? work_area_xywh[0] : 0;
    const int32_t wt = work_area_xywh ? work_area_xywh[1] : 0;
    const int32_t ww = (work_area_xywh && work_area_xywh[2] > 0) ? work_area_xywh[2] : 1920;
    const int32_t wh = (work_area_xywh && work_area_xywh[3] > 0) ? work_area_xywh[3] : 1080;
    const int32_t wr = wl + ww;
    const int32_t wb = wt + wh;

    const int32_t max_w = std::max(64, ww - margin * 2);
    const int32_t max_h = std::max(64, wh - margin * 2);
    out.w_px = std::clamp(sub_w, 1, max_w);
    out.max_visible_h_px = max_h;
    if (sub_h > max_h) {
        out.h_px = max_h;
        out.needs_scroll = true;
    } else {
        out.h_px = std::max(1, sub_h);
    }

    const int32_t px = parent_rect_xywh ? parent_rect_xywh[0] : 0;
    const int32_t py = parent_rect_xywh ? parent_rect_xywh[1] : 0;
    const int32_t pw = parent_rect_xywh ? parent_rect_xywh[2] : 0;

    int32_t x = px + pw - overlap;
    if (x + out.w_px > wr - margin) {
        x = px - out.w_px + overlap;
    }
    x = std::clamp(x, wl + margin, std::max(wl + margin, wr - margin - out.w_px));

    int32_t y = py + row_y_local_px - pad;
    if (out.needs_scroll) {
        y = wt + margin;
    } else if (y + out.h_px > wb - margin) {
        y = wb - margin - out.h_px;
    }
    y = std::clamp(y, wt + margin, std::max(wt + margin, wb - margin - out.h_px));

    out.x_px = x;
    out.y_px = y;
    out.inside_main_client = IsInsideMainClient(x, y, out.w_px, out.h_px, main_client_xywh);
    return out;
}

void SanitizeContextMenuItems(std::vector<ContextMenuItem>& items) noexcept {
    // First recursively sanitize and drop empty submenus.
    std::vector<ContextMenuItem> out;
    out.reserve(items.size());
    for (auto& it : items) {
        if (it.type == ContextMenuItemType::Submenu) {
            SanitizeContextMenuItems(it.children);
            if (it.children.empty()) continue;
        }
        if (it.type == ContextMenuItemType::Separator) {
            if (out.empty() || out.back().type == ContextMenuItemType::Separator) continue;
        }
        out.push_back(std::move(it));
    }
    while (!out.empty() && out.back().type == ContextMenuItemType::Separator) {
        out.pop_back();
    }
    items = std::move(out);
}

void ContextMenuPanelState::Clear() noexcept {
    top_actions.clear();
    items.clear();
    top_rects.clear();
    item_rects.clear();
    top_display_labels.clear();
    top_label_widths.clear();
    item_display_labels.clear();
    item_shortcut_widths.clear();
    hover_top_idx = -1;
    hover_item_idx = -1;
    active_submenu_idx = -1;
    scroll_y_px = 0.0f;
    content_h_px = 0.0f;
    viewport_h_px = 0.0f;
    width_px = 0.0f;
}

void ContextMenuPanelState::MeasureAndLayout(const UiTokens& tokens,
                                             const qv::rhi::ISdfUiBatcher* measure_batcher,
                                             float max_height_px,
                                             int32_t& out_w_px, int32_t& out_h_px) noexcept {
    const float s = tokens.dpi_scale;
    const float pad = DpToPx(kPanelPadDp, s);
    const float top_h = DpToPx(kTopTileHDp, s);
    const float top_gap = DpToPx(kTopTileGapDp, s);
    const float top_bot_gap = DpToPx(kTopBottomGapDp, s);
    const float item_h = DpToPx(kItemHDp, s);
    const float sep_h = DpToPx(kSepHDp, s);
    const float font_px = tokens.font_body_dip * s;
    const float cap_px = tokens.font_caption_dip * s;
    const float min_w = DpToPx(is_submenu ? kMinSubWDp : kMinRootWDp, s);
    const float max_w = DpToPx(is_submenu ? kMaxSubWDp : kMaxRootWDp, s);

    float desired_w = is_submenu ? min_w : DpToPx(kDefaultRootWDp, s);
    if (!top_actions.empty()) {
        float row_w = pad * 2.0f + static_cast<float>(top_actions.size() - 1u) * top_gap;
        for (const auto& ta : top_actions) {
            const float lw = EstimateWidthPx(measure_batcher, ta.label, cap_px, tokens.locale_bcp47);
            row_w += std::max(DpToPx(58.0f, s), lw + DpToPx(14.0f, s));
        }
        desired_w = std::max(desired_w, row_w);
    }

    item_shortcut_widths.assign(items.size(), 0.0f);
    for (size_t i = 0; i < items.size(); ++i) {
        const auto& it = items[i];
        if (it.type == ContextMenuItemType::Separator) continue;
        const float lw = EstimateWidthPx(measure_batcher, it.label, font_px, tokens.locale_bcp47);
        float rw = DpToPx(kItemTextXDp + kItemRightPadDp, s) + lw + pad * 2.0f;
        if (it.type == ContextMenuItemType::Submenu) {
            rw += DpToPx(20.0f, s);
        } else if (!it.shortcut.empty()) {
            const float sw = EstimateWidthPx(measure_batcher, it.shortcut, cap_px, tokens.locale_bcp47);
            item_shortcut_widths[i] = sw;
            rw += DpToPx(18.0f, s) + sw;
        }
        desired_w = std::max(desired_w, rw);
    }
    width_px = std::floor(std::clamp(desired_w, min_w, max_w) + 0.5f);

    float cur_y = pad;
    top_rects.clear();
    top_display_labels.clear();
    top_label_widths.clear();
    if (!top_actions.empty()) {
        const Rect row_r{pad, cur_y, width_px - pad * 2.0f, top_h};
        top_rects.resize(top_actions.size());
        (void)SplitRow(row_r, top_actions.size(), top_gap, std::span<Rect>(top_rects));
        top_display_labels.resize(top_actions.size());
        top_label_widths.resize(top_actions.size(), 0.0f);
        for (size_t i = 0; i < top_actions.size(); ++i) {
            const float max_tw = std::max(8.0f, top_rects[i].w - DpToPx(8.0f, s));
            top_display_labels[i] = EndEllipsizeUtf8(
                top_actions[i].label, max_tw, cap_px, tokens.locale_bcp47, measure_batcher, top_label_widths[i]);
        }
        cur_y += top_h + top_bot_gap;
    }

    item_rects.clear();
    item_rects.reserve(items.size());
    item_display_labels.resize(items.size());
    const float items_start_y = cur_y;
    for (size_t i = 0; i < items.size(); ++i) {
        const auto& it = items[i];
        const float rh = (it.type == ContextMenuItemType::Separator) ? sep_h : item_h;
        const Rect r{pad, cur_y, width_px - pad * 2.0f, rh};
        item_rects.push_back(r);
        if (it.type != ContextMenuItemType::Separator) {
            float right_reserve = DpToPx(kItemRightPadDp, s);
            if (it.type == ContextMenuItemType::Submenu) {
                right_reserve += DpToPx(20.0f, s);
            } else if (!it.shortcut.empty()) {
                right_reserve += item_shortcut_widths[i] + DpToPx(12.0f, s);
            }
            const float max_lw = std::max(12.0f, r.w - DpToPx(kItemTextXDp, s) - right_reserve);
            float tmp_w = 0.0f;
            item_display_labels[i] = EndEllipsizeUtf8(
                it.label, max_lw, font_px, tokens.locale_bcp47, measure_batcher, tmp_w);
        } else {
            item_display_labels[i].clear();
        }
        cur_y += rh;
    }
    content_h_px = cur_y - items_start_y;
    const float full_h = cur_y + pad;
    viewport_h_px = (max_height_px > 0.0f) ? std::min(full_h, max_height_px) : full_h;

    const float visible_items_h = std::max(0.0f, viewport_h_px - items_start_y - pad);
    const float max_scroll = std::max(0.0f, content_h_px - visible_items_h);
    scroll_y_px = std::clamp(scroll_y_px, 0.0f, max_scroll);

    out_w_px = static_cast<int32_t>(std::ceil(width_px));
    out_h_px = static_cast<int32_t>(std::ceil(viewport_h_px));
}

void ContextMenuPanelState::ScrollBy(float wheel_delta, float dpi_scale) noexcept {
    if (content_h_px <= 0.0f || items.empty()) return;
    const float pad = DpToPx(kPanelPadDp, dpi_scale);
    const float items_start_y = item_rects.empty() ? pad : item_rects[0].y;
    const float visible_items_h = std::max(0.0f, viewport_h_px - items_start_y - pad);
    const float max_scroll = std::max(0.0f, content_h_px - visible_items_h);
    if (max_scroll <= 0.5f) {
        scroll_y_px = 0.0f;
        return;
    }
    scroll_y_px = std::clamp(scroll_y_px - wheel_delta * DpToPx(kScrollStepDp, dpi_scale), 0.0f, max_scroll);
}

void ContextMenuPanelState::Emit(qv::rhi::ISdfUiBatcher& batcher,
                                 const UiTokens& tokens,
                                 float panel_w_px, float panel_h_px,
                                 int32_t backdrop_style,
                                 bool os_backdrop_active,
                                 bool win11_native_round) const noexcept {
    if (panel_w_px <= 1.0f || panel_h_px <= 1.0f) return;
    const float s = tokens.dpi_scale;
    const float pad = DpToPx(kPanelPadDp, s);
    const float corner_r = tokens.rounded_corners ? DpToPx(kCornerRDp, s) : 0.0f;
    const bool need_border = !win11_native_round || !tokens.rounded_corners;
    const uint32_t outer_border = tokens.is_dark ? 0x66000000u : 0x38000000u;
    const Rect panel_rect{0.0f, 0.0f, panel_w_px, panel_h_px};

    // Unified v6 DWM system backdrop surface (zero SDF blur/refraction, pure native Acrylic/Mica/MicaAlt).
    if (tokens.glass_enabled && os_backdrop_active) {
        if (backdrop_style == 0) {
            const uint32_t base_veil = tokens.is_dark ? 0x1614161Bu : 0x1EF6F7FAu;
            const float base_a = static_cast<float>((base_veil >> 24u) & 0xFFu) / 255.0f;
            const float scaled_a = std::clamp(base_a * tokens.glass_tint_density_mul, 0.04f, 0.24f);
            qv::rhi::SdfPrimitive p{};
            panel_rect.ToArray(p.rect);
            p.corner_radius = corner_r;
            p.squircle_n = 2.0f;
            p.fill_rgba8 = (static_cast<uint32_t>(std::lround(scaled_a * 255.0f)) << 24u) | (base_veil & 0x00FFFFFFu);
            p.border_width = need_border ? 1.0f : 0.0f;
            p.border_rgba8 = need_border ? outer_border : 0u;
            batcher.PushPrimitive(p);
        } else if (need_border) {
            // Mica / Mica Alt: 0 tint fill so pure Win11 Mica shines through; emit 1px border only when needed.
            qv::rhi::SdfPrimitive p{};
            panel_rect.ToArray(p.rect);
            p.corner_radius = corner_r;
            p.squircle_n = 2.0f;
            p.fill_rgba8 = 0x00000000u;
            p.border_width = 1.0f;
            p.border_rgba8 = outer_border;
            batcher.PushPrimitive(p);
        }
    } else {
        qv::rhi::SdfPrimitive p{};
        panel_rect.ToArray(p.rect);
        p.corner_radius = corner_r;
        p.squircle_n = 2.0f;
        p.fill_rgba8 = tokens.is_dark ? 0xF51E2026u : 0xF7F5F6FAu;
        p.border_width = need_border ? 1.0f : 0.0f;
        p.border_rgba8 = need_border ? outer_border : 0u;
        batcher.PushPrimitive(p);
    }

    const float font_px = tokens.font_body_dip * s;
    const float cap_px = tokens.font_caption_dip * s;
    const float row_r = tokens.rounded_corners ? DpToPx(5.0f, s) : 0.0f;
    const uint32_t bright_accent = ResolveBrightAccent(tokens);
    const uint32_t accent_hover_bg = ScaleColorAlpha(tokens.accent, tokens.is_dark ? 0.16f : 0.12f);

    // Unified v6 recessed top quick-action capsule (0..4 tiles) + vertical hairline dividers
    if (!top_actions.empty() && !top_rects.empty()) {
        const Rect cap_r{pad, pad, panel_w_px - pad * 2.0f, top_rects[0].h};
        const uint32_t cap_fill = tokens.is_dark ? 0x33000000u : 0x0C000000u;
        const uint32_t cap_border = tokens.is_dark ? 0x4D000000u : 0x1A000000u;
        qv::rhi::SdfPrimitive cap{};
        cap_r.ToArray(cap.rect);
        cap.corner_radius = tokens.rounded_corners ? DpToPx(8.0f, s) : 0.0f;
        cap.squircle_n = 2.0f;
        cap.fill_rgba8 = cap_fill;
        cap.border_rgba8 = cap_border;
        cap.border_width = 1.0f;
        batcher.PushPrimitive(cap);

        const float top_gap = DpToPx(kTopTileGapDp, s);
        const float vdiv_y = cap_r.y + DpToPx(10.0f, s);
        const float vdiv_h = std::max(4.0f, cap_r.h - DpToPx(20.0f, s));
        for (size_t i = 1u; i < top_actions.size() && i < top_rects.size(); ++i) {
            qv::rhi::SdfPrimitive vd{};
            Rect{top_rects[i].x - top_gap * 0.5f, vdiv_y, 1.0f, vdiv_h}.ToArray(vd.rect);
            vd.fill_rgba8 = cap_border;
            batcher.PushPrimitive(vd);
        }
    }

    for (size_t i = 0; i < top_actions.size() && i < top_rects.size(); ++i) {
        const auto& ta = top_actions[i];
        const Rect& r = top_rects[i];
        const bool hovered = (static_cast<int32_t>(i) == hover_top_idx) && ta.enabled;
        if (hovered) {
            qv::rhi::SdfPrimitive hp{};
            r.ToArray(hp.rect);
            hp.corner_radius = row_r;
            hp.squircle_n = 2.0f;
            hp.fill_rgba8 = ta.danger ? kDangerHoverBg : accent_hover_bg;
            batcher.PushPrimitive(hp);
        }
        const uint32_t icon_col = !ta.enabled ? tokens.fg_disabled
                                              : (ta.danger ? kDangerRed : bright_accent);
        const uint32_t text_col = !ta.enabled ? tokens.fg_disabled
                                              : (hovered && ta.danger ? kDangerRed : tokens.fg_normal);
        const float ic_px = DpToPx(kTopIconDp, s);
        const float ic_x = r.CenterX() - ic_px * 0.5f;
        const float ic_y = r.y + DpToPx(11.0f, s);
        if (!ta.icon_id.empty()) {
            (void)batcher.PushVectorIcon(ta.icon_id, ic_x, ic_y, ic_px, icon_col);
        }
        const std::string_view disp = (i < top_display_labels.size()) ? std::string_view(top_display_labels[i])
                                                                      : std::string_view(ta.label);
        if (!disp.empty()) {
            const float max_tw = std::max(8.0f, r.w - DpToPx(8.0f, s));
            const float lw = (i < top_label_widths.size()) ? top_label_widths[i] : max_tw;
            const float tx = std::max(r.x + DpToPx(4.0f, s), r.CenterX() - std::min(lw, max_tw) * 0.5f);
            const float ty = r.y + DpToPx(40.0f, s);
            batcher.PushTextRun(disp, tx, ty, max_tw, cap_px, text_col, tokens.locale_bcp47, false);
        }
    }

    const float items_top_bound = item_rects.empty() ? pad : item_rects[0].y;
    const float items_bot_bound = panel_h_px - pad;
    const uint32_t body_sep_col = tokens.is_dark ? 0x1AFFFFFFu : 0x1F000000u;

    for (size_t i = 0; i < items.size() && i < item_rects.size(); ++i) {
        const auto& it = items[i];
        Rect r = item_rects[i];
        r.y -= scroll_y_px;
        if (r.Bottom() <= items_top_bound + 0.5f || r.y >= items_bot_bound - 0.5f) continue;

        if (it.type == ContextMenuItemType::Separator) {
            const float sx = r.x + DpToPx(36.0f, s);
            const float sw = std::max(4.0f, r.Right() - DpToPx(12.0f, s) - sx);
            qv::rhi::SdfPrimitive sp{};
            Rect{sx, r.CenterY(), sw, 1.0f}.ToArray(sp.rect);
            sp.fill_rgba8 = body_sep_col;
            batcher.PushPrimitive(sp);
            continue;
        }

        const bool hovered = (static_cast<int32_t>(i) == hover_item_idx) && it.enabled;
        const bool is_open_sub = (static_cast<int32_t>(i) == active_submenu_idx);
        if (hovered || is_open_sub) {
            const uint32_t bg = (hovered && it.danger)
                                    ? kDangerHoverBg
                                    : (hovered ? accent_hover_bg : ScaleColorAlpha(accent_hover_bg, 0.7f));
            qv::rhi::SdfPrimitive hp{};
            r.ToArray(hp.rect);
            hp.corner_radius = row_r;
            hp.squircle_n = 2.0f;
            hp.fill_rgba8 = bg;
            batcher.PushPrimitive(hp);
        }

        const uint32_t fg = !it.enabled ? tokens.fg_disabled
                                        : (hovered && it.danger ? kDangerRed : tokens.fg_normal);
        const uint32_t fg_muted = !it.enabled ? tokens.fg_disabled : tokens.fg_muted;

        const float ic_px = DpToPx(kItemIconDp, s);
        if (it.type == ContextMenuItemType::Check && it.checked) {
            const float ck_px = DpToPx(kCheckIconDp, s);
            const float ck_x = r.x + DpToPx(kItemIconXDp, s) + (ic_px - ck_px) * 0.5f;
            const float ck_y = r.CenterY() - ck_px * 0.5f;
            (void)batcher.PushVectorIcon("ui.check", ck_x, ck_y, ck_px,
                                         it.enabled ? bright_accent : tokens.fg_disabled);
        } else if (!it.icon_id.empty()) {
            const float draw_ic = (it.icon_id == "ui.exit") ? (ic_px * 0.84f) : ic_px;
            const float ic_x = r.x + DpToPx(kItemIconXDp, s) + (ic_px - draw_ic) * 0.5f;
            const float ic_y = r.CenterY() - draw_ic * 0.5f;
            const uint32_t ic_col = (it.danger && it.enabled) ? kDangerRed : fg;
            (void)batcher.PushVectorIcon(it.icon_id, ic_x, ic_y, draw_ic, ic_col);
        }

        float right_reserve = DpToPx(kItemRightPadDp, s);
        if (it.type == ContextMenuItemType::Submenu) {
            const float chev_px = DpToPx(10.0f, s);
            (void)batcher.PushVectorIcon("nav.next", r.Right() - DpToPx(12.0f, s) - chev_px,
                                         r.CenterY() - chev_px * 0.5f, chev_px, fg_muted);
            right_reserve += chev_px + DpToPx(8.0f, s);
        } else if (!it.shortcut.empty()) {
            const float sw = (i < item_shortcut_widths.size()) ? item_shortcut_widths[i] : 0.0f;
            const float sx = r.Right() - DpToPx(kItemRightPadDp, s) - sw;
            const float sy = r.CenterY() - cap_px * 0.62f;
            batcher.PushTextRun(it.shortcut, sx, sy, sw + 4.0f, cap_px, fg_muted, tokens.locale_bcp47, false);
            right_reserve += sw + DpToPx(12.0f, s);
        }

        const std::string_view disp = (i < item_display_labels.size()) ? std::string_view(item_display_labels[i])
                                                                       : std::string_view(it.label);
        const float tx = r.x + DpToPx(kItemTextXDp, s);
        const float ty = r.CenterY() - font_px * 0.62f;
        const float max_lw = std::max(12.0f, r.Right() - right_reserve - tx);
        batcher.PushTextRun(disp, tx, ty, max_lw, font_px, fg, tokens.locale_bcp47, false);
    }
}

} // namespace qv::ui
