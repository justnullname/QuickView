#include "qv_ui/gesture_wheel_view.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace qv::ui {

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;

void PushSolidShape(qv::rhi::ISdfUiBatcher& b,
                    const Rect& r,
                    float radius_px,
                    uint32_t fill_argb8,
                    uint32_t border_argb8 = 0u,
                    float border_w_px = 0.0f,
                    float squircle_n = 2.0f) noexcept {
    if (r.Empty()) return;
    qv::rhi::SdfPrimitive p{};
    r.ToArray(p.rect);
    p.corner_radius = std::min(radius_px, std::min(r.w, r.h) * 0.5f);
    p.squircle_n = squircle_n;
    p.fill_rgba8 = fill_argb8;
    p.border_rgba8 = border_argb8;
    p.border_width = border_w_px;
    p.glass_strength = 0.0f;
    b.PushPrimitive(p);
}

void PushSolidCircle(qv::rhi::ISdfUiBatcher& b,
                     float cx, float cy, float diameter_px,
                     uint32_t fill_argb8,
                     uint32_t border_argb8 = 0u,
                     float border_w_px = 0.0f) noexcept {
    const float d = std::max(1.0f, diameter_px);
    PushSolidShape(b, Rect{cx - d * 0.5f, cy - d * 0.5f, d, d}, d * 0.5f,
                   fill_argb8, border_argb8, border_w_px, 2.0f);
}

// Analytic radial ring-sector wedge + glowing outer rim arc (smin_k == -1.0f in shader).
void PushAnalyticWedge(qv::rhi::ISdfUiBatcher& b,
                       const Rect& wheel_rect,
                       float inner_r_px,
                       float outer_r_px,
                       float center_angle_rad,
                       float half_angle_rad,
                       float rim_arc_w_px,
                       float arc_inset_rad,
                       uint32_t fill_argb8,
                       uint32_t rim_argb8) noexcept {
    qv::rhi::SdfPrimitive p{};
    wheel_rect.ToArray(p.rect);
    p.corner_radius = outer_r_px;
    p.squircle_n = 2.0f;
    p.glass_strength = 0.0f;
    p.smin_k = -1.0f;
    p.partner_corner_radius = inner_r_px;
    p.partner_rect[0] = center_angle_rad;
    p.partner_rect[1] = half_angle_rad;
    p.partner_rect[2] = rim_arc_w_px;
    p.partner_rect[3] = arc_inset_rad;
    p.fill_rgba8 = fill_argb8;
    p.border_rgba8 = rim_argb8;
    b.PushPrimitive(p);
}

// Analytic anti-aliased line segment (smin_k == -2.0f in shader).
void PushAnalyticSegment(qv::rhi::ISdfUiBatcher& b,
                         float x0, float y0, float x1, float y1,
                         float width_px, uint32_t color_argb8) noexcept {
    const float min_x = std::min(x0, x1);
    const float min_y = std::min(y0, y1);
    const float w = std::max(1.0f, std::fabs(x1 - x0));
    const float h = std::max(1.0f, std::fabs(y1 - y0));
    qv::rhi::SdfPrimitive p{};
    p.rect[0] = min_x;
    p.rect[1] = min_y;
    p.rect[2] = w;
    p.rect[3] = h;
    p.squircle_n = 2.0f;
    p.border_width = std::max(1.0f, width_px);
    p.glass_strength = 0.0f;
    p.smin_k = -2.0f;
    p.partner_rect[0] = x0;
    p.partner_rect[1] = y0;
    p.partner_rect[2] = x1;
    p.partner_rect[3] = y1;
    p.fill_rgba8 = color_argb8;
    b.PushPrimitive(p);
}

// UTF-8-safe single-line ellipsis truncation so adjacent sector labels never collide.
std::string_view FitSingleLineLabel(qv::rhi::ISdfUiBatcher& b,
                                    std::string_view text,
                                    float max_w_px,
                                    float font_px,
                                    std::string_view locale,
                                    bool bold,
                                    char buf[128]) noexcept {
    if (text.empty() || max_w_px <= 4.0f) return {};
    if (b.MeasureTextWidthPx(text, font_px, locale, bold) <= max_w_px) {
        return text;
    }
    constexpr std::string_view kEllipsis = "...";
    const float ell_w = b.MeasureTextWidthPx(kEllipsis, font_px, locale, bold);
    size_t best = 0u;
    size_t pos = 0u;
    while (pos < text.size()) {
        const uint8_t c = static_cast<uint8_t>(text[pos]);
        const size_t step = (c < 0x80u) ? 1u : ((c & 0xE0u) == 0xC0u) ? 2u :
                            ((c & 0xF0u) == 0xE0u) ? 3u : 4u;
        const size_t next = std::min(text.size(), pos + step);
        if (next + kEllipsis.size() >= 127u) break;
        const float w = b.MeasureTextWidthPx(text.substr(0u, next), font_px, locale, bold);
        if (w + ell_w > max_w_px) break;
        best = next;
        pos = next;
    }
    if (best == 0u) return kEllipsis;
    std::memcpy(buf, text.data(), best);
    std::memcpy(buf + best, kEllipsis.data(), kEllipsis.size());
    return std::string_view(buf, best + kEllipsis.size());
}

} // namespace

void GestureWheelView::ShowOrUpdate(float center_x_px,
                                    float center_y_px,
                                    uint32_t sector_count,
                                    int32_t active_sector,
                                    std::span<const std::string_view> sector_labels,
                                    std::span<const std::string_view> sector_icons,
                                    float cursor_dx_px,
                                    float cursor_dy_px) noexcept {
    active_ = true;
    center_x_px_ = center_x_px;
    center_y_px_ = center_y_px;
    cursor_dx_px_ = cursor_dx_px;
    cursor_dy_px_ = cursor_dy_px;
    sector_count_ = (sector_count == 4u) ? 4u : 8u;
    if (active_sector < 0 || static_cast<uint32_t>(active_sector) >= sector_count_) {
        active_sector_ = -1;
    } else {
        active_sector_ = active_sector;
    }
    for (size_t i = 0; i < kMaxSectors; ++i) {
        if (i < sector_labels.size()) sector_labels_[i].assign(sector_labels[i]);
        else sector_labels_[i].clear();
        if (i < sector_icons.size()) sector_icons_[i].assign(sector_icons[i]);
        else sector_icons_[i].clear();
    }
}

void GestureWheelView::Hide() noexcept {
    active_ = false;
    active_sector_ = -1;
    cursor_dx_px_ = 0.0f;
    cursor_dy_px_ = 0.0f;
}

float GestureWheelView::OuterRadiusPx(float dpi_scale) const noexcept {
    return DpToPx((sector_count_ == 8u) ? kOuterRadius8Dp : kOuterRadius4Dp, dpi_scale);
}

void GestureWheelView::Emit(qv::rhi::ISdfUiBatcher& batcher,
                            const UiTokens& tokens,
                            float viewport_w_px,
                            float viewport_h_px) noexcept {
    if (!active_ || viewport_w_px <= 1.0f || viewport_h_px <= 1.0f) {
        return; // Strictly 0 primitives when inactive.
    }

    const float s = tokens.dpi_scale;
    const uint32_t n = (sector_count_ == 4u) ? 4u : 8u;
    const float inner_r = DpToPx(kCancelDeadzoneDp, s);
    const float outer_r = OuterRadiusPx(s);
    const float sector_angle = kTwoPi / static_cast<float>(n);
    const float half_sector = sector_angle * 0.5f;

    const float cx = std::clamp(center_x_px_, outer_r + 2.0f,
                                std::max(outer_r + 2.0f, viewport_w_px - outer_r - 2.0f));
    const float cy = std::clamp(center_y_px_, outer_r + 2.0f,
                                std::max(outer_r + 2.0f, viewport_h_px - outer_r - 2.0f));

    // Layer 1: Pure circular ClearCapsule liquid-glass outer disc (matches ToolbarView/HudOsd 1:1).
    const Rect wheel_rect{cx - outer_r, cy - outer_r, outer_r * 2.0f, outer_r * 2.0f};
    qv::rhi::SdfPrimitive disc = tokens.BuildSurfacePrimitive(
        SurfaceVariant::ClearCapsule, wheel_rect, outer_r, 1.0f);
    disc.squircle_n = 2.0f;
    batcher.PushPrimitive(disc);

    // Layer 2: Analytic active radial ring-sector wedge + glowing outer rim accent arc.
    if (active_sector_ >= 0) {
        const float ca = -kPi * 0.5f + static_cast<float>(active_sector_) * sector_angle;
        const uint32_t wedge_fill = ScaleColorAlpha(tokens.accent, tokens.is_dark ? 0.34f : 0.24f);
        PushAnalyticWedge(batcher, wheel_rect, inner_r, outer_r, ca, half_sector,
                          DpToPx(2.8f, s), 0.02f, wedge_fill, tokens.accent);
    }

    // Layer 3: Crisp radial sector divider hairlines.
    const uint32_t div_col = tokens.is_dark ? 0x26FFFFFFu : 0x281A202Cu;
    const float div_w = DpToPx(1.0f, s);
    for (uint32_t i = 0u; i < n; ++i) {
        const float ba = -kPi * 0.5f - half_sector + static_cast<float>(i) * sector_angle;
        const float bx = std::cos(ba);
        const float by = std::sin(ba);
        PushAnalyticSegment(batcher, cx + inner_r * bx, cy + inner_r * by,
                            cx + outer_r * bx, cy + outer_r * by, div_w, div_col);
    }

    // Layer 4: Translucent center cancel hub + continuous straight pointer tether (behind icons/labels).
    const bool has_active = (active_sector_ >= 0);
    const uint32_t hub_fill = tokens.is_dark ? 0x52101218u : 0x58EEF2F8u;
    const uint32_t hub_border = has_active ? tokens.accent : tokens.border_subtle;
    PushSolidCircle(batcher, cx, cy, inner_r * 2.0f, hub_fill, hub_border,
                    DpToPx(has_active ? 1.25f : 1.0f, s));

    const float dist = std::hypot(cursor_dx_px_, cursor_dy_px_);
    const float tether_base = has_active ? tokens.accent : tokens.fg_muted;
    if (dist > DpToPx(2.0f, s)) {
        const float clamped = std::min(dist, outer_r * 0.94f);
        const float ex = cx + (cursor_dx_px_ / dist) * clamped;
        const float ey = cy + (cursor_dy_px_ / dist) * clamped;
        PushAnalyticSegment(batcher, cx, cy, ex, ey, DpToPx(1.75f, s),
                            ScaleColorAlpha(tether_base, 0.72f));
        PushSolidCircle(batcher, ex, ey, DpToPx(6.0f, s), tether_base);
    }
    if (has_active) {
        PushSolidCircle(batcher, cx, cy, DpToPx(7.0f, s), tokens.accent);
    } else {
        const float ic_s = DpToPx(10.0f, s);
        (void)batcher.PushVectorIcon("ui.close", cx - ic_s * 0.5f, cy - ic_s * 0.5f,
                                     ic_s, tokens.fg_muted);
    }

    // Layer 5: Minimal icon-first sectors (centered icon when available; clean short-text fallback when iconless).
    // Full action name is always presented in the top ClearCapsule Tip OSD (Layer 6).
    const float mid_r = (inner_r + outer_r) * 0.5f;
    const float icon_px = DpToPx((n == 8u) ? 21.0f : 26.0f, s);
    const float label_dip = (n == 8u ? 10.5f : 11.5f) + (tokens.is_cjk_locale ? 1.0f : 0.0f);
    const float font_px = label_dip * s;
    const float max_label_w = DpToPx((n == 8u) ? 62.0f : 82.0f, s);

    float wheel_arr[4]{};
    wheel_rect.ToArray(wheel_arr);
    batcher.SetAdaptiveGlyphLuma(tokens.glass_enabled, wheel_arr);
    for (uint32_t i = 0u; i < n; ++i) {
        const float angle = -kPi * 0.5f + static_cast<float>(i) * sector_angle;
        const float sx = cx + mid_r * std::cos(angle);
        const float sy = cy + mid_r * std::sin(angle);
        const bool is_sel = (static_cast<int32_t>(i) == active_sector_);
        const std::string_view raw_lbl = sector_labels_[i];
        const std::string_view icon_id = sector_icons_[i];

        if (raw_lbl.empty() && icon_id.empty()) {
            constexpr std::string_view kEmDash = "\xE2\x80\x94";
            const float dw = batcher.MeasureTextWidthPx(kEmDash, font_px, tokens.locale_bcp47, false);
            batcher.PushTextRun(kEmDash, sx - dw * 0.5f, sy - font_px * 0.625f, max_label_w,
                                font_px, is_sel ? tokens.fg_normal : tokens.fg_disabled,
                                tokens.locale_bcp47, false);
            continue;
        }

        if (!icon_id.empty()) {
            const uint32_t icon_fg = is_sel ? (tokens.is_dark ? tokens.fg_normal : tokens.accent)
                                            : tokens.fg_normal;
            const float ix = std::floor(sx - icon_px * 0.5f + 0.5f);
            const float iy = std::floor(sy - icon_px * 0.5f + 0.5f);
            (void)batcher.PushVectorIcon(icon_id, ix, iy, icon_px, icon_fg);
            continue;
        }

        const uint32_t text_fg = is_sel ? tokens.fg_normal : ScaleColorAlpha(tokens.fg_normal, 0.86f);
        char ell_buf[128]{};
        const std::string_view fitted = FitSingleLineLabel(
            batcher, raw_lbl, max_label_w, font_px, tokens.locale_bcp47, is_sel, ell_buf);
        const float tw = batcher.MeasureTextWidthPx(fitted, font_px, tokens.locale_bcp47, is_sel);
        batcher.PushTextRun(fitted, sx - std::min(tw, max_label_w) * 0.5f,
                            std::floor(sy - font_px * 0.625f + 0.5f),
                            max_label_w, font_px, text_fg, tokens.locale_bcp47, is_sel);
    }
    batcher.SetAdaptiveGlyphLuma(false);

    // Layer 6: Top floating active-action ClearCapsule tip pill (1:1 with HudOsd, zero painted border).
    if (has_active && static_cast<size_t>(active_sector_) < kMaxSectors &&
        !sector_labels_[static_cast<size_t>(active_sector_)].empty()) {
        const std::string_view full_lbl = sector_labels_[static_cast<size_t>(active_sector_)];
        const float pill_font_px = tokens.font_body_dip * s;
        const float full_w = batcher.MeasureTextWidthPx(full_lbl, pill_font_px, tokens.locale_bcp47, true);
        const float pill_h = DpToPx(28.0f, s);
        const float pill_w = std::clamp(std::ceil(full_w) + DpToPx(24.0f, s),
                                        DpToPx(72.0f, s),
                                        std::max(DpToPx(72.0f, s), viewport_w_px - DpToPx(16.0f, s)));
        const float gap = DpToPx(10.0f, s);
        float pill_y = cy - outer_r - gap - pill_h;
        if (pill_y < DpToPx(8.0f, s)) {
            const float below_y = cy + outer_r + gap;
            pill_y = (below_y + pill_h + DpToPx(8.0f, s) <= viewport_h_px) ? below_y : DpToPx(8.0f, s);
        }
        const float pill_x = std::clamp(cx - pill_w * 0.5f, DpToPx(8.0f, s),
                                        std::max(DpToPx(8.0f, s), viewport_w_px - pill_w - DpToPx(8.0f, s)));
        const Rect pill_rect{std::floor(pill_x + 0.5f), std::floor(pill_y + 0.5f), pill_w, pill_h};
        widgets::DrawSurface(batcher, tokens, SurfaceVariant::ClearCapsule, pill_rect, pill_rect.h * 0.5f, 1.0f);

        float pill_arr[4]{};
        pill_rect.ToArray(pill_arr);
        batcher.SetAdaptiveGlyphLuma(tokens.glass_enabled, pill_arr);
        const float max_tw = std::max(8.0f, pill_rect.w - DpToPx(16.0f, s));
        const float tx = pill_rect.CenterX() - std::min(full_w, max_tw) * 0.5f;
        const float ty = pill_rect.y + std::floor((pill_rect.h - pill_font_px * 1.25f) * 0.5f + 0.5f);
        batcher.PushTextRun(full_lbl, tx, ty, max_tw, pill_font_px, tokens.fg_normal,
                            tokens.locale_bcp47, true);
        batcher.SetAdaptiveGlyphLuma(false);
    }
}

} // namespace qv::ui
