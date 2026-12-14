#include "qv_ui/widgets.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace qv::ui::widgets {

namespace {

void PushSolidRect(qv::rhi::ISdfUiBatcher& batcher,
                   const Rect& r,
                   float radius,
                   uint32_t fill_rgba8,
                   uint32_t border_rgba8 = 0u,
                   float border_w = 0.0f) noexcept {
    if (r.Empty()) return;
    qv::rhi::SdfPrimitive p{};
    r.ToArray(p.rect);
    p.corner_radius = std::min(radius, std::min(r.w, r.h) * 0.5f);
    p.squircle_n = 2.0f;
    p.fill_rgba8 = fill_rgba8;
    p.border_rgba8 = border_rgba8;
    p.border_width = border_w;
    p.glass_strength = 0.0f;
    batcher.PushPrimitive(p);
}

bool RectsOverlap(const Rect& a, const Rect& b) noexcept {
    if (a.Empty() || b.Empty()) return false;
    return a.x < b.Right() && a.Right() > b.x && a.y < b.Bottom() && a.Bottom() > b.y;
}

} // namespace

std::string_view FormatBadgeCount(uint32_t count, char buf[8]) noexcept {
    if (count == 0u) {
        buf[0] = '\0';
        return {};
    }
    if (count > 99u) {
        buf[0] = '9'; buf[1] = '9'; buf[2] = '+'; buf[3] = '\0';
        return std::string_view(buf, 3u);
    }
    const int n = std::snprintf(buf, 8, "%u", static_cast<unsigned>(count));
    return (n > 0) ? std::string_view(buf, static_cast<size_t>(n)) : std::string_view{};
}

void DrawSurface(qv::rhi::ISdfUiBatcher& batcher,
                 const UiTokens& tokens,
                 SurfaceVariant variant,
                 const Rect& rect_px,
                 float corner_radius_px,
                 float opacity,
                 const Rect* smin_partner_rect,
                 float smin_partner_radius_px,
                 float smin_k_px) noexcept {
    if (rect_px.Empty() || opacity <= 0.001f) return;
    qv::rhi::SdfPrimitive p = tokens.BuildSurfacePrimitive(variant, rect_px, corner_radius_px, opacity);
    if (smin_partner_rect && !smin_partner_rect->Empty() && smin_k_px > 0.01f) {
        smin_partner_rect->ToArray(p.partner_rect);
        const float pmax_r = std::min(smin_partner_rect->w, smin_partner_rect->h) * 0.5f;
        p.partner_corner_radius = (smin_partner_radius_px >= 0.0f)
                                      ? std::min(smin_partner_radius_px, pmax_r)
                                      : pmax_r;
        p.smin_k = smin_k_px;
    }
    batcher.PushPrimitive(p);
}

void DrawButton(qv::rhi::ISdfUiBatcher& batcher,
                const UiTokens& tokens,
                const Rect& rect_px,
                const ButtonOpts& opts) noexcept {
    if (rect_px.Empty() || opts.opacity <= 0.001f) return;

    const float s = tokens.dpi_scale;
    const float op = std::clamp(opts.opacity, 0.0f, 1.0f);
    uint32_t bg = tokens.bg_normal;
    uint32_t border = 0u;
    uint32_t fg = opts.disabled ? tokens.fg_disabled : tokens.fg_normal;
    float radius = tokens.radius_sm;
    float border_w = 0.0f;

    switch (opts.variant) {
        case ButtonVariant::IconGhost:
            radius = std::min(rect_px.w, rect_px.h) * 0.5f;
            if (!opts.disabled) {
                if (opts.active) {
                    if (tokens.glass_enabled) {
                        // Persistent toggle states use high-contrast accent ink without fighting over LiquidDroplet.
                        bg = tokens.bg_normal;
                        fg = tokens.accent;
                    } else {
                        bg = opts.hovered ? ScaleColorAlpha(tokens.accent, 0.30f)
                                          : ScaleColorAlpha(tokens.accent, 0.22f);
                        border = ScaleColorAlpha(tokens.accent, 0.45f);
                        border_w = 1.0f;
                        fg = tokens.accent;
                    }
                } else if (opts.pressed) {
                    bg = tokens.bg_active;
                } else if (opts.hovered) {
                    bg = tokens.bg_hover;
                }
            }
            break;
        case ButtonVariant::Pill:
            // Lightweight hover-only pill inside glass containers (no glass-on-glass idle fill/border)
            radius = std::min(rect_px.w, rect_px.h) * 0.5f;
            if (!opts.disabled) {
                if (opts.active) {
                    if (tokens.glass_enabled) {
                        bg = tokens.bg_normal;
                        fg = tokens.accent;
                    } else {
                        bg = opts.hovered ? ScaleColorAlpha(tokens.accent, 0.30f)
                                          : ScaleColorAlpha(tokens.accent, 0.22f);
                        border = ScaleColorAlpha(tokens.accent, 0.45f);
                        border_w = 1.0f;
                        fg = tokens.accent;
                    }
                } else if (opts.pressed) {
                    bg = tokens.bg_active;
                } else if (opts.hovered) {
                    bg = tokens.bg_hover;
                }
            }
            break;
        case ButtonVariant::Primary:
            radius = tokens.radius_sm;
            border_w = 1.0f;
            if (opts.disabled) {
                bg = tokens.bg_disabled;
                border = tokens.border_subtle;
            } else {
                bg = opts.pressed ? tokens.accent : (opts.hovered ? tokens.accent_hover : tokens.accent);
                fg = tokens.accent_fg;
                border = ScaleColorAlpha(tokens.accent_hover, 0.7f);
            }
            break;
        case ButtonVariant::Secondary:
            radius = DpToPx(4.0f, s);
            border_w = 1.0f;
            if (opts.disabled) {
                bg = tokens.bg_disabled;
                border = tokens.border_subtle;
            } else if (opts.active) {
                bg = opts.hovered ? tokens.secondary_active_hover : tokens.secondary_active;
                border = tokens.secondary_active_border;
                fg = tokens.secondary_active_fg;
            } else {
                bg = opts.hovered ? tokens.secondary_hover : tokens.secondary_fill;
                border = tokens.border_subtle;
                fg = tokens.secondary_fg;
            }
            break;
        case ButtonVariant::Danger:
            radius = tokens.radius_sm;
            border_w = 1.0f;
            if (opts.disabled) {
                bg = tokens.bg_disabled;
                border = tokens.border_subtle;
            } else {
                bg = opts.hovered ? tokens.danger_hover : tokens.danger;
                fg = tokens.danger_fg;
                border = ScaleColorAlpha(tokens.danger_hover, 0.75f);
            }
            break;
    }

    const uint32_t bg_final = ScaleColorAlpha(bg, op);
    const uint32_t bd_final = ScaleColorAlpha(border, op);
    if ((bg_final >> 24u) > 0u || (bd_final >> 24u) > 0u) {
        PushSolidRect(batcher, rect_px, radius, bg_final, bd_final, border_w);
    }

    const uint32_t fg_final = ScaleColorAlpha(fg, op);
    const float icon_px = DpToPx(opts.icon_size_dp, s);
    const float font_dip = (opts.font_size_dip_override > 0.0f)
                               ? opts.font_size_dip_override
                               : tokens.font_body_dip;
    const float font_px = font_dip * s;
    const std::string_view locale = opts.mono_label ? std::string_view("mono") : tokens.locale_bcp47;

    if (!opts.icon_id.empty() && opts.label.empty()) {
        const Rect ir = CenterIn(rect_px, icon_px, icon_px);
        (void)batcher.PushVectorIcon(opts.icon_id, ir.x, ir.y, icon_px, fg_final);
    } else if (!opts.icon_id.empty() && !opts.label.empty()) {
        const float pad = DpToPx(8.0f, s);
        const float ix = rect_px.x + pad;
        const float iy = rect_px.y + std::floor((rect_px.h - icon_px) * 0.5f + 0.5f);
        (void)batcher.PushVectorIcon(opts.icon_id, ix, iy, icon_px, fg_final);
        const float tx = ix + icon_px + DpToPx(4.0f, s);
        const float ty = rect_px.y + std::floor((rect_px.h - font_px * 1.25f) * 0.5f + 0.5f);
        const float max_w = std::max(8.0f, rect_px.Right() - tx - pad * 0.5f);
        batcher.PushTextRun(opts.label, tx, ty, max_w, font_px, fg_final, locale, opts.bold_label);
    } else if (!opts.label.empty()) {
        const float text_w = batcher.MeasureTextWidthPx(opts.label, font_px, locale, opts.bold_label);
        const float pad = DpToPx(6.0f, s);
        const float tx = std::max(rect_px.x + pad, rect_px.CenterX() - text_w * 0.5f);
        const float ty = rect_px.y + std::floor((rect_px.h - font_px * 1.25f) * 0.5f + 0.5f);
        const float max_w = std::max(8.0f, rect_px.Right() - tx - pad * 0.5f);
        batcher.PushTextRun(opts.label, tx, ty, max_w, font_px, fg_final, locale, opts.bold_label);
    }

    if (opts.badge_count > 0u) {
        DrawBadge(batcher, tokens, rect_px.Right(), rect_px.y, opts.badge_count, opts.badge_highlight, op);
    }
}

void DrawToggle(qv::rhi::ISdfUiBatcher& batcher,
                const UiTokens& tokens,
                const Rect& rect_px,
                const ToggleOpts& opts) noexcept {
    if (rect_px.Empty() || opts.opacity <= 0.001f) return;
    const float s = tokens.dpi_scale;
    const float op = std::clamp(opts.opacity, 0.0f, 1.0f);

    if (opts.variant == ToggleVariant::Switch) {
        const float sw = DpToPx(36.0f, s);
        const float sh = DpToPx(20.0f, s);
        const Rect track{rect_px.x, rect_px.CenterY() - sh * 0.5f, sw, sh};
        const uint32_t track_col = opts.checked
                                       ? (opts.hovered ? tokens.accent_hover : tokens.accent)
                                       : (opts.hovered ? tokens.bg_active : tokens.bg_hover);
        PushSolidRect(batcher, track, sh * 0.5f, ScaleColorAlpha(track_col, op),
                      ScaleColorAlpha(tokens.border_subtle, op), 1.0f);

        const float knob_d = sh - DpToPx(4.0f, s);
        const float knob_x = opts.checked ? (track.Right() - knob_d - DpToPx(2.0f, s))
                                          : (track.x + DpToPx(2.0f, s));
        const Rect knob{knob_x, track.y + DpToPx(2.0f, s), knob_d, knob_d};
        PushSolidRect(batcher, knob, knob_d * 0.5f, ScaleColorAlpha(0xFFFFFFFFu, op));

        if (!opts.label.empty()) {
            const float tx = track.Right() + tokens.space_sm;
            const float font_px = tokens.font_body_dip * s;
            const float ty = rect_px.CenterY() - font_px * 0.65f;
            batcher.PushTextRun(opts.label, tx, ty, std::max(8.0f, rect_px.Right() - tx),
                                font_px, ScaleColorAlpha(opts.disabled ? tokens.fg_disabled : tokens.fg_normal, op),
                                tokens.locale_bcp47, false);
        }
    } else {
        const float box_d = DpToPx(18.0f, s);
        const Rect box{rect_px.x, rect_px.CenterY() - box_d * 0.5f, box_d, box_d};
        const uint32_t bg = opts.checked ? tokens.accent : (opts.hovered ? tokens.bg_hover : tokens.subcard_fill);
        PushSolidRect(batcher, box, DpToPx(4.0f, s), ScaleColorAlpha(bg, op),
                      ScaleColorAlpha(opts.checked ? tokens.accent : tokens.border_strong, op), 1.0f);
        if (opts.checked) {
            const Rect ic = CenterIn(box, DpToPx(12.0f, s), DpToPx(12.0f, s));
            (void)batcher.PushVectorIcon("ui.check", ic.x, ic.y, ic.w, ScaleColorAlpha(tokens.accent_fg, op));
        }
        if (!opts.label.empty()) {
            const float tx = box.Right() + tokens.space_sm;
            const float font_px = tokens.font_body_dip * s;
            const float ty = rect_px.CenterY() - font_px * 0.65f;
            batcher.PushTextRun(opts.label, tx, ty, std::max(8.0f, rect_px.Right() - tx),
                                font_px, ScaleColorAlpha(opts.disabled ? tokens.fg_disabled : tokens.fg_normal, op),
                                tokens.locale_bcp47, false);
        }
    }
}

void DrawSlider(qv::rhi::ISdfUiBatcher& batcher,
                const UiTokens& tokens,
                const Rect& rect_px,
                const SliderOpts& opts) noexcept {
    if (rect_px.Empty() || opts.opacity <= 0.001f) return;
    const float s = tokens.dpi_scale;
    const float op = std::clamp(opts.opacity, 0.0f, 1.0f);
    const float v = std::clamp(opts.value_01, 0.0f, 1.0f);

    const float track_h = (opts.variant == SliderVariant::ScrubBar)
                              ? DpToPx((opts.hovered || opts.dragging) ? 4.0f : 2.0f, s)
                              : DpToPx(4.0f, s);
    const Rect track{rect_px.x, rect_px.CenterY() - track_h * 0.5f, rect_px.w, track_h};
    PushSolidRect(batcher, track, track_h * 0.5f, ScaleColorAlpha(tokens.divider, op));

    const float fill_w = std::max(0.0f, track.w * v);
    const uint32_t fill_col = opts.paused_tint ? tokens.warning : tokens.accent;
    if (fill_w > 0.5f) {
        const Rect fill{track.x, track.y, fill_w, track.h};
        PushSolidRect(batcher, fill, track_h * 0.5f, ScaleColorAlpha(fill_col, op));
    }

    if (opts.variant == SliderVariant::Standard || opts.hovered || opts.dragging) {
        const float thumb_d = (opts.variant == SliderVariant::ScrubBar)
                                  ? DpToPx(opts.dragging ? 8.0f : 6.0f, s)
                                  : DpToPx(opts.dragging ? 12.0f : 10.0f, s);
        const float lo = track.x + thumb_d * 0.5f;
        const float hi = track.Right() - thumb_d * 0.5f;
        const float cx = (lo <= hi) ? std::clamp(track.x + fill_w, lo, hi) : track.CenterX();
        const Rect thumb{cx - thumb_d * 0.5f, track.CenterY() - thumb_d * 0.5f, thumb_d, thumb_d};
        PushSolidRect(batcher, thumb, thumb_d * 0.5f, ScaleColorAlpha(0xFFFFFFFFu, op),
                      ScaleColorAlpha(fill_col, op), 1.5f);
    }
}

float SliderValueFromX(const Rect& rect_px, float px_x) noexcept {
    if (rect_px.w <= 1.0f) return 0.0f;
    return std::clamp((px_x - rect_px.x) / rect_px.w, 0.0f, 1.0f);
}

void DrawSegmentedControl(qv::rhi::ISdfUiBatcher& batcher,
                          const UiTokens& tokens,
                          const Rect& rect_px,
                          const SegmentedOpts& opts) noexcept {
    if (rect_px.Empty() || opts.items.empty() || opts.opacity <= 0.001f) return;
    const float op = std::clamp(opts.opacity, 0.0f, 1.0f);
    PushSolidRect(batcher, rect_px, rect_px.h * 0.5f, ScaleColorAlpha(tokens.subcard_fill, op),
                  ScaleColorAlpha(tokens.border_subtle, op), 1.0f);

    const Rect inner = Inset(rect_px, DpToPx(2.0f, tokens.dpi_scale));
    Rect cells[16]{};
    const size_t n = SplitRow(inner, std::min<size_t>(opts.items.size(), 16u), DpToPx(2.0f, tokens.dpi_scale),
                              std::span<Rect>(cells));
    for (size_t i = 0; i < n; ++i) {
        ButtonOpts b{};
        b.variant = ButtonVariant::Pill;
        b.label = opts.items[i];
        b.active = (static_cast<int32_t>(i) == opts.selected_index);
        b.hovered = (static_cast<int32_t>(i) == opts.hovered_index);
        b.opacity = op;
        DrawButton(batcher, tokens, cells[i], b);
    }
}

int32_t HitTestSegmentedControl(const Rect& rect_px, size_t count, float px_x, float px_y) noexcept {
    if (!rect_px.Contains(px_x, px_y) || count == 0) return -1;
    const float cell_w = rect_px.w / static_cast<float>(count);
    if (cell_w <= 0.5f) return -1;
    const int32_t idx = static_cast<int32_t>((px_x - rect_px.x) / cell_w);
    return std::clamp<int32_t>(idx, 0, static_cast<int32_t>(count - 1));
}

void DrawScrollBar(qv::rhi::ISdfUiBatcher& batcher,
                   const UiTokens& tokens,
                   const Rect& track_rect_px,
                   const ScrollBarOpts& opts) noexcept {
    if (track_rect_px.Empty() || opts.content_ratio >= 0.999f || opts.opacity <= 0.001f) return;
    const float s = tokens.dpi_scale;
    const float op = std::clamp(opts.opacity, 0.0f, 1.0f);
    const float ratio = std::clamp(opts.content_ratio, 0.08f, 1.0f);
    const float pos = std::clamp(opts.scroll_pos_01, 0.0f, 1.0f);
    const float thick = DpToPx((opts.hovered || opts.dragging) ? 7.0f : 4.0f, s);
    const uint32_t col = (opts.hovered || opts.dragging) ? tokens.fg_muted : tokens.border_strong;

    Rect thumb{};
    if (opts.vertical) {
        const float th = std::max(DpToPx(24.0f, s), track_rect_px.h * ratio);
        const float ty = track_rect_px.y + (track_rect_px.h - th) * pos;
        thumb = Rect{track_rect_px.Right() - thick, ty, thick, th};
    } else {
        const float tw = std::max(DpToPx(24.0f, s), track_rect_px.w * ratio);
        const float tx = track_rect_px.x + (track_rect_px.w - tw) * pos;
        thumb = Rect{tx, track_rect_px.Bottom() - thick, tw, thick};
    }
    PushSolidRect(batcher, thumb, thick * 0.5f, ScaleColorAlpha(col, op));
}

void DrawBadge(qv::rhi::ISdfUiBatcher& batcher,
               const UiTokens& tokens,
               float anchor_right_px,
               float anchor_top_px,
               uint32_t count,
               bool highlight,
               float opacity) noexcept {
    if (count == 0u || opacity <= 0.001f) return;
    char buf[8]{};
    const std::string_view text = FormatBadgeCount(count, buf);
    const float s = tokens.dpi_scale;
    const float op = std::clamp(opacity, 0.0f, 1.0f);
    const float h = DpToPx(15.0f, s);
    const float w = std::max(h, DpToPx(static_cast<float>(text.size()) * 6.5f + 7.0f, s));
    const Rect r{anchor_right_px - w * 0.7f, anchor_top_px - h * 0.25f, w, h};
    const uint32_t bg = highlight ? tokens.danger : tokens.accent;
    const uint32_t fg = highlight ? tokens.danger_fg : tokens.accent_fg;
    PushSolidRect(batcher, r, h * 0.5f, ScaleColorAlpha(bg, op));

    const float font_px = DpToPx(9.5f, s);
    const float text_w = batcher.MeasureTextWidthPx(text, font_px, tokens.locale_bcp47, true);
    const float tx = std::max(r.x + 2.0f, r.CenterX() - text_w * 0.5f);
    const float ty = r.y + std::floor((r.h - font_px * 1.2f) * 0.5f + 0.5f);
    batcher.PushTextRun(text, tx, ty, r.w, font_px, ScaleColorAlpha(fg, op), tokens.locale_bcp47, true);
}

void DrawDivider(qv::rhi::ISdfUiBatcher& batcher,
                 const UiTokens& tokens,
                 const Rect& rect_px,
                 bool vertical,
                 float opacity) noexcept {
    if (rect_px.Empty() || opacity <= 0.001f) return;
    const float thickness = std::max(1.0f, std::floor(tokens.dpi_scale));
    Rect line{};
    if (vertical) {
        line = Rect{rect_px.CenterX() - thickness * 0.5f, rect_px.y, thickness, rect_px.h};
    } else {
        line = Rect{rect_px.x, rect_px.CenterY() - thickness * 0.5f, rect_px.w, thickness};
    }
    PushSolidRect(batcher, line, 0.0f, ScaleColorAlpha(tokens.divider, opacity));
}

void DrawTooltip(qv::rhi::ISdfUiBatcher& batcher,
                 const UiTokens& tokens,
                 const Rect& anchor_rect_px,
                 const Rect& viewport_rect_px,
                 std::string_view text_utf8,
                 float opacity,
                 const Rect* avoid_rect_px) noexcept {
    if (text_utf8.empty() || opacity <= 0.001f) return;
    const float s = tokens.dpi_scale;
    const float pad_x = DpToPx(8.0f, s);
    const float font_dip = tokens.font_body_dip; // v6 blueprint: 12dp tooltip text
    const float font_px = font_dip * s;
    const bool multiline = (text_utf8.find('\n') != std::string_view::npos);
    float text_w = 0.0f;
    uint32_t line_count = 1u;
    if (!multiline) {
        text_w = batcher.MeasureTextWidthPx(text_utf8, font_px, tokens.locale_bcp47, false);
    } else {
        line_count = 0u;
        size_t pos = 0u;
        while (pos <= text_utf8.size()) {
            const size_t nl = text_utf8.find('\n', pos);
            const std::string_view line = (nl == std::string_view::npos)
                                              ? text_utf8.substr(pos)
                                              : text_utf8.substr(pos, nl - pos);
            text_w = std::max(text_w, batcher.MeasureTextWidthPx(line, font_px, tokens.locale_bcp47, false));
            ++line_count;
            if (nl == std::string_view::npos) break;
            pos = nl + 1u;
        }
        line_count = std::max(1u, line_count);
    }
    const float pad_y = DpToPx(4.0f, s);
    const float line_h = std::max(DpToPx(16.0f, s), DpToPx(font_dip * 1.35f, s));
    const float w = std::min(viewport_rect_px.w - tokens.space_md * 2.0f,
                             std::ceil(text_w) + pad_x * 2.0f);
    const float h = multiline
                        ? (pad_y * 2.0f + static_cast<float>(line_count) * line_h)
                        : std::max(DpToPx(22.0f, s), DpToPx(font_dip * 1.45f, s) + DpToPx(4.0f, s));

    float x = anchor_rect_px.CenterX() - w * 0.5f;
    float y = anchor_rect_px.y - h - DpToPx(8.0f, s);
    x = std::clamp(x, viewport_rect_px.x + tokens.space_xs,
                   std::max(viewport_rect_px.x + tokens.space_xs, viewport_rect_px.Right() - w - tokens.space_xs));
    Rect r{std::floor(x + 0.5f), std::floor(y + 0.5f), w, h};

    // Vertical avoidance with bottom OSD capsule when both are visible.
    if (avoid_rect_px && RectsOverlap(r, *avoid_rect_px)) {
        const float above_avoid = avoid_rect_px->y - h - DpToPx(6.0f, s);
        if (above_avoid >= viewport_rect_px.y + tokens.space_xs) {
            r.y = std::floor(above_avoid + 0.5f);
        }
    }
    if (r.y < viewport_rect_px.y + tokens.space_xs) {
        r.y = std::floor(anchor_rect_px.Bottom() + DpToPx(8.0f, s) + 0.5f);
    }

    DrawSurface(batcher, tokens, SurfaceVariant::SolidUtility, r, DpToPx(6.0f, s), opacity);
    const float inner_w = std::max(8.0f, r.w - pad_x * 2.0f);
    const uint32_t fg_col = ScaleColorAlpha(tokens.secondary_fg, opacity);
    if (!multiline) {
        const float ty = r.y + std::floor((r.h - font_px * 1.25f) * 0.5f + 0.5f);
        batcher.PushTextRun(text_utf8, r.x + pad_x, ty, inner_w, font_px, fg_col, tokens.locale_bcp47, false);
        return;
    }
    size_t pos = 0u;
    float cur_y = r.y + pad_y;
    while (pos <= text_utf8.size()) {
        const size_t nl = text_utf8.find('\n', pos);
        const std::string_view line = (nl == std::string_view::npos)
                                          ? text_utf8.substr(pos)
                                          : text_utf8.substr(pos, nl - pos);
        if (!line.empty()) {
            batcher.PushTextRun(line, r.x + pad_x, cur_y, inner_w, font_px, fg_col, tokens.locale_bcp47, false);
        }
        cur_y += line_h;
        if (nl == std::string_view::npos) break;
        pos = nl + 1u;
    }
}

} // namespace qv::ui::widgets
