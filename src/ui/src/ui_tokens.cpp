#include "qv_ui/ui_tokens.h"
#include <algorithm>
#include <cmath>

namespace qv::ui {

namespace {

char ToLowerAscii(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c;
}

bool StartsWithIgnoreCase(std::string_view s, std::string_view prefix) noexcept {
    if (s.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (ToLowerAscii(s[i]) != ToLowerAscii(prefix[i])) return false;
    }
    return true;
}

} // namespace

bool IsCjkLocale(std::string_view locale_bcp47) noexcept {
    return StartsWithIgnoreCase(locale_bcp47, "zh") ||
           StartsWithIgnoreCase(locale_bcp47, "ja");
}

uint32_t ScaleColorAlpha(uint32_t argb8, float alpha_mul) noexcept {
    const float m = std::clamp(alpha_mul, 0.0f, 1.0f);
    const uint32_t a = (argb8 >> 24u) & 0xFFu;
    const uint32_t na = static_cast<uint32_t>(std::lround(static_cast<float>(a) * m));
    return (std::min(na, 255u) << 24u) | (argb8 & 0x00FFFFFFu);
}

UiTokens ResolveUiTokens(const qv::core::ThemePalette& palette,
                         float dpi_scale,
                         std::string_view locale_bcp47,
                         bool glass_enabled,
                         float surface_opacity_scale) noexcept {
    UiTokens t{};
    const float s = std::clamp(dpi_scale, 0.75f, 3.0f);
    t.dpi_scale = s;
    t.is_dark = palette.is_dark;
    t.glass_enabled = glass_enabled;
    t.surface_opacity_scale = std::clamp(surface_opacity_scale, 0.0f, 1.0f);
    t.locale_bcp47 = locale_bcp47.empty() ? "en-us" : locale_bcp47;
    t.is_cjk_locale = IsCjkLocale(t.locale_bcp47);

    t.space_xs = DpToPx(4.0f, s);
    t.space_sm = DpToPx(8.0f, s);
    t.space_md = DpToPx(12.0f, s);
    t.space_lg = DpToPx(16.0f, s);

    t.radius_sm = DpToPx(6.0f, s);
    t.radius_md = DpToPx(10.0f, s);
    t.radius_lg = DpToPx(14.0f, s);
    t.radius_pill = 999.0f * s;

    const float cjk_bump = t.is_cjk_locale ? 1.0f : 0.0f;
    t.font_caption_dip = 11.0f + cjk_bump;
    t.font_body_dip = 12.0f + cjk_bump;
    t.font_subtitle_dip = 14.0f + cjk_bump;
    t.font_title_dip = 16.0f + cjk_bump;

    t.fg_normal = palette.text_primary;
    t.fg_muted = palette.text_secondary;
    t.fg_disabled = ScaleColorAlpha(palette.text_secondary, 0.42f);

    t.accent = palette.accent;
    t.accent_hover = palette.accent_hover;
    t.accent_fg = palette.accent_text;

    t.danger = palette.is_dark ? 0xFFE5484Du : 0xFFD32F2Fu;
    t.danger_hover = palette.is_dark ? 0xFFF2555Au : 0xFFE53935u;
    t.danger_fg = 0xFFFFFFFFu;
    t.warning = palette.is_dark ? 0xFFFFB74Du : 0xFFE65100u;

    if (palette.is_dark) {
        t.bg_normal = 0x00000000u;
        t.bg_hover = 0x1AFFFFFFu;  // v6 blueprint: 10% white hover highlight (no glass-on-glass)
        t.bg_active = 0x2EFFFFFFu; // 18% white pressed highlight
        t.bg_disabled = 0x0FFFFFFFu;
        t.divider = 0x2EFFFFFFu;
        t.border_subtle = palette.border_subtle;
        t.border_strong = 0x52FFFFFFu;
        t.capsule_tint = glass_enabled ? 0x2E1C1F26u : 0xE81C1E24u; // ~18% crystal tint (no heavy dark smoke)
        t.frosted_tint = glass_enabled ? 0x6B181B22u : 0xF01C1E24u; // 42% vibrant liquid-glass tint / 94% solid
        t.solid_utility_fill = 0xCC101216u;
        t.subcard_fill = 0x1EFFFFFFu;
    } else {
        t.bg_normal = 0x00000000u;
        t.bg_hover = 0x0D000000u;  // v6 blueprint: 5% black hover highlight (no glass-on-glass)
        t.bg_active = 0x1A000000u; // 10% black pressed highlight
        t.bg_disabled = 0x0A000000u;
        t.divider = 0x24000000u;
        t.border_subtle = palette.border_subtle;
        t.border_strong = 0x3D000000u;
        t.capsule_tint = glass_enabled ? 0x36F4F7FCu : 0xEBEEF1F6u; // ~21% crystal tint
        t.frosted_tint = glass_enabled ? 0x7DF4F6FAu : 0xF2F4F6FAu; // 49% vibrant liquid-glass tint / 95% solid
        t.solid_utility_fill = 0xCC101216u; // Utility diagnostic card stays dark high-contrast
        t.subcard_fill = 0x14000000u;
    }

    t.secondary_fill = 0xB022262Eu;
    t.secondary_hover = 0xCC303540u;
    t.secondary_active = 0xCC256428u;
    t.secondary_active_hover = 0xE62E7D32u;
    t.secondary_active_border = 0x9966BB6Au;
    t.secondary_active_fg = 0xFFE8F5E9u;
    t.secondary_fg = 0xFFD8DEE9u;

    t.specular_alpha = palette.glass_specular_alpha;
    t.noise_alpha = 0.010f;
    return t;
}

qv::rhi::SdfPrimitive UiTokens::BuildSurfacePrimitive(SurfaceVariant variant,
                                                      const Rect& rect_px,
                                                      float corner_radius_px,
                                                      float opacity) const noexcept {
    qv::rhi::SdfPrimitive p{};
    rect_px.ToArray(p.rect);
    const float op = std::clamp(opacity * surface_opacity_scale, 0.0f, 1.0f);
    const float max_r = std::min(rect_px.w, rect_px.h) * 0.5f;

    switch (variant) {
        case SurfaceVariant::ClearCapsule: {
            // Crystal-clear stadium capsule with G3 continuous corners and clamped bevel refraction.
            p.corner_radius = (corner_radius_px >= 0.0f) ? std::min(corner_radius_px, max_r) : max_r;
            p.squircle_n = 4.0f; // Enables Atrium G3 continuous corner profile
            // Single-channel linear opacity: keep base tint alpha when glass is active; glass_strength scales alpha linearly.
            p.fill_rgba8 = glass_enabled ? capsule_tint : ScaleColorAlpha(capsule_tint, op);
            p.border_rgba8 = glass_enabled ? 0u : ScaleColorAlpha(border_subtle, op);
            p.border_width = glass_enabled ? 0.0f : std::max(1.0f, 1.0f * dpi_scale);
            // Tight downward-only hollow outer shadow (zero top fog bleed)
            p.shadow_sigma = 5.5f * dpi_scale;
            p.shadow_alpha = (is_dark ? 0.24f : 0.13f) * op;
            if (glass_enabled) {
                p.glass_strength = op;
                p.blur_mix = 0.25f;                  // Low blur for crystal-clear translucency
                p.edge_width_px = 8.5f * dpi_scale;  // Tightened bevel keeps center 23dp icon band streak-free
                p.refraction_px = 13.0f * dpi_scale; // Crisp rim spherical lens bend
                p.dispersion_px = 0.08f;             // Restrained rim-only chromatic dispersion
                p.specular_alpha = (is_dark ? 0.42f : 0.50f) * op;
                p.noise_alpha = 0.006f * op;
            } else {
                p.glass_strength = 0.0f;
            }
            break;
        }
        case SurfaceVariant::FrostedPanel: {
            p.corner_radius = (corner_radius_px >= 0.0f) ? std::min(corner_radius_px, max_r) : radius_lg;
            p.squircle_n = 4.0f;
            p.fill_rgba8 = glass_enabled ? frosted_tint : ScaleColorAlpha(frosted_tint, op);
            p.border_rgba8 = glass_enabled ? 0u : ScaleColorAlpha(border_subtle, op);
            p.border_width = glass_enabled ? 0.0f : std::max(1.0f, 1.0f * dpi_scale);
            // Edge-flush panels (corner_radius == 0, e.g. Filmstrip/FullGrid) drop outer shadow cleanly;
            // floating liquid-glass panels use a restrained downward soft shadow.
            const bool is_edge_flush = (p.corner_radius <= 0.5f);
            if (is_edge_flush) {
                p.shadow_sigma = 0.0f;
                p.shadow_alpha = 0.0f;
            } else {
                p.shadow_sigma = 4.5f * dpi_scale;
                p.shadow_alpha = (is_dark ? 0.16f : 0.09f) * op;
            }
            if (glass_enabled) {
                p.glass_strength = op;
                if (is_edge_flush) {
                    // Top filmstrip / full-bleed liquid glass: vibrant translucent layer with crisp bottom bevel rim.
                    p.blur_mix = 0.48f;
                    p.edge_width_px = 9.0f * dpi_scale;
                    p.refraction_px = 7.5f * dpi_scale;
                    p.dispersion_px = 0.04f;
                    p.specular_alpha = (is_dark ? 0.36f : 0.42f) * op;
                    p.noise_alpha = 0.007f * op;
                } else {
                    // Floating FrostedPanel (InfoPanel etc.): matches bottom liquid glass toolbar optical language.
                    p.blur_mix = 0.56f;
                    p.edge_width_px = 10.0f * dpi_scale;
                    p.refraction_px = 11.0f * dpi_scale;
                    p.dispersion_px = 0.06f;
                    p.specular_alpha = (is_dark ? 0.44f : 0.52f) * op;
                    p.noise_alpha = 0.008f * op;
                }
            } else {
                p.glass_strength = 0.0f;
            }
            break;
        }
        case SurfaceVariant::LiquidDroplet: {
            // Interactive hover/active liquid lens droplet (shares SceneTex/BgBlurTex, zero extra backdrop copy).
            p.corner_radius = (corner_radius_px >= 0.0f) ? std::min(corner_radius_px, max_r) : max_r;
            p.squircle_n = 4.0f;
            // Theme-matched ultra-low-alpha base tint so shader classifies dark vs light droplet accurately.
            const uint32_t drop_tint = is_dark ? 0x101C1F26u : 0x16F4F7FCu;
            p.fill_rgba8 = glass_enabled ? drop_tint : ScaleColorAlpha(bg_hover, op);
            p.border_rgba8 = 0u;
            p.border_width = 0.0f;
            p.shadow_sigma = 0.0f;
            p.shadow_alpha = 0.0f;
            if (glass_enabled) {
                p.glass_strength = op;
                p.blur_mix = 0.04f;                  // Ultra-clear crystal lens
                p.edge_width_px = 7.0f * dpi_scale;
                p.refraction_px = 9.0f * dpi_scale;  // Tactile magnifying droplet rim
                p.dispersion_px = 0.06f;
                p.specular_alpha = (is_dark ? 0.48f : 0.54f) * op;
                p.noise_alpha = 0.003f * op;
            } else {
                p.glass_strength = 0.0f;
                p.fill_rgba8 = ScaleColorAlpha(bg_hover, op);
            }
            break;
        }
        case SurfaceVariant::SolidUtility: {
            p.corner_radius = (corner_radius_px >= 0.0f) ? std::min(corner_radius_px, max_r) : DpToPx(6.0f, dpi_scale);
            p.squircle_n = 2.0f;
            p.fill_rgba8 = ScaleColorAlpha(solid_utility_fill, op);
            p.border_rgba8 = ScaleColorAlpha(border_subtle, op);
            p.border_width = std::max(1.0f, 1.0f * dpi_scale);
            p.glass_strength = 0.0f;
            break;
        }
        case SurfaceVariant::MicaHost: {
            p.corner_radius = (corner_radius_px >= 0.0f) ? std::min(corner_radius_px, max_r) : radius_md;
            p.squircle_n = 2.0f;
            p.fill_rgba8 = 0x00000000u; // Zero tint so Win11 system Mica shines through
            p.border_rgba8 = ScaleColorAlpha(border_subtle, op);
            p.border_width = std::max(1.0f, 1.0f * dpi_scale);
            p.glass_strength = 0.0f;
            break;
        }
        case SurfaceVariant::SubCard: {
            p.corner_radius = (corner_radius_px >= 0.0f) ? std::min(corner_radius_px, max_r) : radius_sm;
            p.squircle_n = 2.0f;
            p.fill_rgba8 = ScaleColorAlpha(subcard_fill, op);
            p.border_rgba8 = ScaleColorAlpha(border_subtle, 0.5f * op);
            p.border_width = 1.0f;
            p.glass_strength = 0.0f;
            break;
        }
    }
    return p;
}

} // namespace qv::ui
