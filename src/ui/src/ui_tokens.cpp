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

bool EqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (ToLowerAscii(a[i]) != ToLowerAscii(b[i])) return false;
    }
    return true;
}

uint8_t Float01ToU8(float v) noexcept {
    return static_cast<uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
}

uint32_t PackArgb8(uint8_t a, uint8_t r, uint8_t g, uint8_t b) noexcept {
    return (static_cast<uint32_t>(a) << 24u) |
           (static_cast<uint32_t>(r) << 16u) |
           (static_cast<uint32_t>(g) << 8u) |
           static_cast<uint32_t>(b);
}

uint32_t ApplyTintDensityAndCustomRgb(uint32_t base_argb8,
                                      float density_mul,
                                      bool use_custom_rgb,
                                      float custom_r,
                                      float custom_g,
                                      float custom_b,
                                      bool is_dark) noexcept {
    const float base_a = static_cast<float>((base_argb8 >> 24u) & 0xFFu) / 255.0f;
    const float new_a = std::clamp(base_a * density_mul, 0.06f, 0.92f);
    if (!use_custom_rgb) {
        return (static_cast<uint32_t>(Float01ToU8(new_a)) << 24u) | (base_argb8 & 0x00FFFFFFu);
    }
    // Keep custom tint within theme-appropriate luminance band so shader dark/light classification stays accurate.
    const float cr = std::clamp(custom_r, 0.0f, 1.0f);
    const float cg = std::clamp(custom_g, 0.0f, 1.0f);
    const float cb = std::clamp(custom_b, 0.0f, 1.0f);
    const float br = static_cast<float>((base_argb8 >> 16u) & 0xFFu) / 255.0f;
    const float bg = static_cast<float>((base_argb8 >> 8u) & 0xFFu) / 255.0f;
    const float bb = static_cast<float>(base_argb8 & 0xFFu) / 255.0f;
    // Blend 65% custom hue with 35% theme base anchor so dark glass stays <0.50 luma and light stays >=0.50 luma.
    float mr = br * 0.35f + cr * 0.65f;
    float mg = bg * 0.35f + cg * 0.65f;
    float mb = bb * 0.35f + cb * 0.65f;
    const float luma = 0.2126f * mr + 0.7152f * mg + 0.0722f * mb;
    if (is_dark && luma >= 0.45f) {
        const float k = 0.42f / std::max(luma, 0.001f);
        mr *= k; mg *= k; mb *= k;
    } else if (!is_dark && luma < 0.55f) {
        const float lift = (0.58f - luma) / std::max(1.0f - luma, 0.001f);
        mr += (1.0f - mr) * lift;
        mg += (1.0f - mg) * lift;
        mb += (1.0f - mb) * lift;
    }
    return PackArgb8(Float01ToU8(new_a), Float01ToU8(mr), Float01ToU8(mg), Float01ToU8(mb));
}

void PopulateTokensFromPalette(UiTokens& t,
                               const qv::core::ThemePalette& palette,
                               float raw_dpi_scale,
                               int32_t ui_scale_preset,
                               Language resolved_lang,
                               std::string_view locale_bcp47,
                               bool glass_enabled,
                               bool rounded_corners,
                               float surface_opacity_scale) noexcept {
    t.raw_dpi_scale = std::clamp(raw_dpi_scale, 0.75f, 4.0f);
    t.ui_scale_mul = ResolveUiScalePresetMultiplier(ui_scale_preset);
    const float s = ResolveEffectiveUiScale(raw_dpi_scale, ui_scale_preset);
    t.dpi_scale = s;
    t.is_dark = palette.is_dark;
    t.glass_enabled = glass_enabled;
    t.rounded_corners = rounded_corners;
    t.surface_opacity_scale = std::clamp(surface_opacity_scale, 0.0f, 1.0f);
    t.resolved_language = resolved_lang;
    t.locale_bcp47 = locale_bcp47.empty() ? "en-us" : locale_bcp47;
    t.is_cjk_locale = IsCjkLanguage(resolved_lang) || IsCjkLocale(t.locale_bcp47);

    t.space_xs = DpToPx(4.0f, s);
    t.space_sm = DpToPx(8.0f, s);
    t.space_md = DpToPx(12.0f, s);
    t.space_lg = DpToPx(16.0f, s);

    t.radius_sm = rounded_corners ? DpToPx(6.0f, s) : 0.0f;
    t.radius_md = rounded_corners ? DpToPx(10.0f, s) : 0.0f;
    t.radius_lg = rounded_corners ? DpToPx(14.0f, s) : 0.0f;
    t.radius_pill = rounded_corners ? (999.0f * s) : 0.0f;

    const float cjk_bump = t.is_cjk_locale ? 1.0f : 0.0f;
    t.font_caption_dip = 11.0f + cjk_bump;
    t.font_body_dip = 12.0f + cjk_bump;
    t.font_subtitle_dip = 14.0f + cjk_bump;
    t.font_title_dip = 16.0f + cjk_bump;

    t.bg_normal = palette.subtle_fill_transparent;
    t.bg_hover = palette.subtle_fill_secondary;
    t.bg_active = palette.subtle_fill_tertiary;
    t.bg_disabled = palette.subtle_fill_disabled;

    t.fg_normal = palette.text_primary;
    t.fg_muted = palette.text_secondary;
    t.fg_disabled = palette.text_disabled;
    t.text_on_inverted_primary = palette.text_on_inverted_primary;
    t.text_on_inverted_secondary = palette.text_on_inverted_secondary;
    t.text_on_inverted_tertiary = palette.text_on_inverted_tertiary;
    t.text_shadow_scrim = palette.text_shadow_scrim;

    t.accent = palette.accent;
    t.accent_hover = palette.accent_hover;
    t.accent_text_primary = palette.accent_text_primary;
    t.accent_fg = palette.text_on_accent_primary;
    t.accent_fill_subtle = palette.accent_fill_subtle;
    t.accent_fill_medium = palette.accent_fill_medium;
    t.accent_fill_strong = palette.accent_fill_strong;

    t.system_fill_success = palette.system_fill_success;
    t.system_fill_success_subtle = palette.system_fill_success_subtle;
    t.danger = palette.system_fill_critical;
    t.danger_hover = palette.system_fill_critical_hover;
    t.system_fill_critical_subtle = palette.system_fill_critical_subtle;
    t.danger_fg = palette.text_on_critical_primary;
    t.warning = palette.system_fill_caution;

    t.divider = palette.divider_stroke_default;
    t.border_subtle = palette.border_subtle;
    t.border_strong = palette.border_strong;
    t.surface_stroke_flyout = palette.surface_stroke_flyout;

    t.control_fill_default = palette.control_fill_default;
    t.control_fill_secondary = palette.control_fill_secondary;
    t.control_fill_input_well = palette.control_fill_input_well;
    t.control_thumb_fill = palette.control_thumb_fill;

    t.solid_background_base = palette.solid_background_base;
    t.solid_background_inverted = palette.solid_background_inverted;
    t.layer_fill_default = palette.layer_fill_default;
    t.layer_fill_alt = palette.layer_fill_alt;
    t.layer_fill_elevated = palette.layer_fill_elevated;
    t.acrylic_background_tint = palette.acrylic_background_tint;
    t.smoke_fill_default = palette.smoke_fill_default;
    t.smoke_fill_subtle = palette.smoke_fill_subtle;

    t.capsule_tint = glass_enabled ? palette.glass_capsule_tint : palette.glass_capsule_solid;
    t.frosted_tint = glass_enabled ? palette.glass_frosted_tint : palette.glass_frosted_solid;
    t.docked_edge_tint = glass_enabled ? palette.glass_docked_tint : palette.glass_docked_solid;
    t.ambient_cloud_tint = glass_enabled ? palette.glass_ambient_tint : palette.glass_docked_solid;
    t.droplet_tint = palette.glass_droplet_tint;
    t.modal_droplet_tint = palette.glass_modal_droplet_tint;

    t.specular_alpha = palette.glass_specular_alpha;
    t.noise_alpha = 0.010f;
}

} // namespace

bool IsCjkLocale(std::string_view locale_bcp47) noexcept {
    return StartsWithIgnoreCase(locale_bcp47, "zh") ||
           StartsWithIgnoreCase(locale_bcp47, "ja");
}

float ResolveUiScalePresetMultiplier(int32_t preset) noexcept {
    static constexpr float kScaleTable[12] = {
        1.00f, // 0 = Auto (follows OS DPI)
        0.75f, // 1 = 75%
        0.90f, // 2 = 90%
        1.00f, // 3 = 100%
        1.10f, // 4 = 110%
        1.25f, // 5 = 125%
        1.50f, // 6 = 150%
        1.75f, // 7 = 175%
        2.00f, // 8 = 200%
        2.25f, // 9 = 225%
        2.50f, // 10 = 250%
        3.00f  // 11 = 300%
    };
    const int32_t idx = std::clamp(preset, 0, 11);
    return kScaleTable[idx];
}

float ResolveEffectiveUiScale(float raw_dpi_scale, int32_t preset) noexcept {
    const int32_t idx = std::clamp(preset, 0, 11);
    if (idx == 0) {
        return std::clamp(raw_dpi_scale, 0.75f, 4.0f);
    }
    return ResolveUiScalePresetMultiplier(idx);
}

uint32_t ScaleColorAlpha(uint32_t argb8, float alpha_mul) noexcept {
    const float m = std::clamp(alpha_mul, 0.0f, 1.0f);
    const uint32_t a = (argb8 >> 24u) & 0xFFu;
    const uint32_t na = static_cast<uint32_t>(std::lround(static_cast<float>(a) * m));
    return (std::min(na, 255u) << 24u) | (argb8 & 0x00FFFFFFu);
}

UiTokens BuildUiTokens(const qv::core::AppConfig& cfg,
                       const qv::core::SystemThemeSnapshot& sys,
                       float dpi_scale,
                       std::string_view system_locale_bcp47,
                       float surface_opacity_scale,
                       const qv::core::ThemeMode* theme_override,
                       qv::core::ThemePalette* out_palette) noexcept {
    qv::core::SystemThemeSnapshot eff_sys = sys;
    if (cfg.accent_mode == 1) {
        eff_sys.accent_argb8 = PackArgb8(
            255u,
            Float01ToU8(cfg.theme_custom_accent_r),
            Float01ToU8(cfg.theme_custom_accent_g),
            Float01ToU8(cfg.theme_custom_accent_b));
        for (uint32_t& slot : eff_sys.accent_palette) slot = 0u;
    }

    const qv::core::ThemeMode mode =
        theme_override ? *theme_override
                       : static_cast<qv::core::ThemeMode>(std::min<uint32_t>(cfg.theme_mode, 2u));
    qv::core::ThemePalette palette = qv::core::ResolveThemePalette(mode, eff_sys);
    const uint32_t sys_border_rgb =
        ((sys.accent_palette[3] >> 24u) != 0u)
            ? (0xFF000000u | (sys.accent_palette[3] & 0x00FFFFFFu))
            : (0xFF000000u | (sys.accent_argb8 & 0x00FFFFFFu));
    if (cfg.window_border_accent_mode == 0) {
        // Mode 0 (Follow System): respect Windows DWM\ColorPrevalence and OS AccentPalette[3].
        palette.window_border = sys.color_prevalence ? sys_border_rgb : 0u;
    } else if (cfg.window_border_accent_mode == 1) {
        // Mode 1 (Accent Color): use custom accent if Custom mode, else OS AccentPalette[3].
        palette.window_border = (cfg.accent_mode == 1) ? eff_sys.accent_argb8 : sys_border_rgb;
    } else {
        // Mode 2 (Off): 0 = DWMWA_COLOR_DEFAULT (native neutral border).
        palette.window_border = 0u;
    }
    if (out_palette) {
        *out_palette = palette;
    }

    const bool is_auto_lang = cfg.language_bcp47.empty() || EqualsIgnoreCase(cfg.language_bcp47, "auto");
    const std::string_view raw_lang = is_auto_lang ? system_locale_bcp47 : std::string_view(cfg.language_bcp47);
    const Language resolved_lang = ResolveAutoLanguage(raw_lang);
    const std::string_view resolved_bcp47 = LanguageBcp47(resolved_lang);

    UiTokens t{};
    PopulateTokensFromPalette(t, palette, dpi_scale, cfg.ui_scale_preset, resolved_lang, resolved_bcp47,
                              cfg.glass_enabled, cfg.rounded_corners, surface_opacity_scale);

    t.icon_stroke_weight = (cfg.theme_icon_stroke_weight == 1) ? 0.85f : 1.0f;
    t.glass_preset = std::clamp(cfg.glass_preset, 0, 2);
    t.glass_animations = cfg.glass_animations;
    t.glass_show_borders = cfg.glass_show_borders;
    t.glass_ambient_dimmer = cfg.glass_ambient_dimmer;

    if (t.glass_preset == 1) {
        // Preset 1 = Frosted: restrained refraction/dispersion, richer frost blur & denser tint.
        t.glass_refraction_mul = 0.55f;
        t.glass_dispersion_mul = 0.25f;
        t.glass_frost_mul = 1.65f;
        t.glass_tint_density_mul = 1.35f;
        t.glass_specular_mul = 0.72f;
        t.glass_shadow_mul = 0.85f;
        t.glass_blur_radius_px = 26.0f;
    } else if (t.glass_preset == 2) {
        // Preset 2 = Custom: linear multipliers driven directly by AppConfig glass.* fields.
        t.glass_refraction_mul = std::clamp(cfg.glass_refraction, 0.0f, 1.5f);
        t.glass_dispersion_mul = std::clamp(cfg.glass_dispersion / 0.25f, 0.0f, 4.0f);
        t.glass_frost_mul = std::clamp(cfg.glass_frost, 0.0f, 2.0f);
        t.glass_tint_density_mul = std::clamp(cfg.glass_tint_density, 0.2f, 1.8f);
        t.glass_specular_mul = std::clamp(cfg.glass_specular, 0.0f, 2.0f);
        t.glass_shadow_mul = std::clamp(cfg.glass_shadow, 0.0f, 2.0f);
        t.glass_blur_radius_px = std::clamp(18.0f * t.glass_frost_mul, 6.0f, 44.0f);
    } else {
        // Preset 0 = Crystal: calibrated v7 crystal liquid glass baseline.
        t.glass_refraction_mul = 1.0f;
        t.glass_dispersion_mul = 1.0f;
        t.glass_frost_mul = 1.0f;
        t.glass_tint_density_mul = 1.0f;
        t.glass_specular_mul = 1.0f;
        t.glass_shadow_mul = 1.0f;
        t.glass_blur_radius_px = 18.0f;
    }

    if (t.glass_enabled) {
        const bool custom_tint = (cfg.glass_tint_mode == 1);
        t.capsule_tint = ApplyTintDensityAndCustomRgb(
            t.capsule_tint, t.glass_tint_density_mul, custom_tint,
            cfg.glass_custom_tint_r, cfg.glass_custom_tint_g, cfg.glass_custom_tint_b, t.is_dark);
        t.frosted_tint = ApplyTintDensityAndCustomRgb(
            t.frosted_tint, t.glass_tint_density_mul, custom_tint,
            cfg.glass_custom_tint_r, cfg.glass_custom_tint_g, cfg.glass_custom_tint_b, t.is_dark);
        t.docked_edge_tint = ApplyTintDensityAndCustomRgb(
            t.docked_edge_tint, t.glass_tint_density_mul, custom_tint,
            cfg.glass_custom_tint_r, cfg.glass_custom_tint_g, cfg.glass_custom_tint_b, t.is_dark);
        t.ambient_cloud_tint = ApplyTintDensityAndCustomRgb(
            t.ambient_cloud_tint, t.glass_tint_density_mul, custom_tint,
            cfg.glass_custom_tint_r, cfg.glass_custom_tint_g, cfg.glass_custom_tint_b, t.is_dark);
    }

    return t;
}

UiTokens ResolveUiTokens(const qv::core::ThemePalette& palette,
                         float dpi_scale,
                         std::string_view locale_bcp47,
                         bool glass_enabled,
                         float surface_opacity_scale) noexcept {
    UiTokens t{};
    const Language lang = ResolveAutoLanguage(locale_bcp47);
    PopulateTokensFromPalette(t, palette, dpi_scale, 0, lang, locale_bcp47,
                              glass_enabled, true, surface_opacity_scale);
    return t;
}

qv::rhi::SdfPrimitive UiTokens::BuildSurfacePrimitive(SurfaceVariant variant,
                                                      const Rect& rect_px,
                                                      float corner_radius_px,
                                                      float opacity) const noexcept {
    qv::rhi::SdfPrimitive p{};
    rect_px.ToArray(p.rect);
    p.ambient_dimmer = glass_ambient_dimmer;
    const float op = std::clamp(opacity * surface_opacity_scale, 0.0f, 1.0f);
    const float max_r = std::min(rect_px.w, rect_px.h) * 0.5f;
    const float spec_border_k = glass_show_borders ? 1.0f : 0.45f;

    auto resolve_radius = [&](float default_r) noexcept -> float {
        if (!rounded_corners) return 0.0f;
        return (corner_radius_px >= 0.0f) ? std::min(corner_radius_px, max_r) : std::min(default_r, max_r);
    };

    switch (variant) {
        case SurfaceVariant::ClearCapsule: {
            p.corner_radius = resolve_radius(max_r);
            p.squircle_n = 4.0f;
            p.fill_rgba8 = glass_enabled ? capsule_tint : ScaleColorAlpha(capsule_tint, op);
            p.border_rgba8 = (glass_enabled || !glass_show_borders) ? 0u : ScaleColorAlpha(border_subtle, op);
            p.border_width = (glass_enabled || !glass_show_borders) ? 0.0f : std::max(1.0f, 1.0f * dpi_scale);
            p.shadow_sigma = 5.5f * dpi_scale;
            p.shadow_alpha = std::clamp((is_dark ? 0.24f : 0.13f) * glass_shadow_mul * op, 0.0f, 0.85f);
            if (glass_enabled) {
                p.glass_strength = op;
                p.blur_mix = std::clamp(0.25f * glass_frost_mul, 0.0f, 0.95f);
                p.edge_width_px = 7.0f * dpi_scale;
                p.refraction_px = 8.0f * dpi_scale * glass_refraction_mul;
                p.dispersion_px = std::clamp(0.03f * glass_dispersion_mul, 0.0f, 0.08f);
                p.specular_alpha = std::clamp((is_dark ? 0.36f : 0.44f) * glass_specular_mul * spec_border_k * op, 0.0f, 1.0f);
                p.noise_alpha = 0.006f * op;
            } else {
                p.glass_strength = 0.0f;
                p.blur_mix = 0.0f;
            }
            break;
        }
        case SurfaceVariant::FrostedPanel: {
            p.corner_radius = resolve_radius(radius_lg);
            p.squircle_n = 4.0f;
            p.fill_rgba8 = glass_enabled ? frosted_tint : ScaleColorAlpha(frosted_tint, op);
            p.border_rgba8 = (glass_enabled || !glass_show_borders) ? 0u : ScaleColorAlpha(border_subtle, op);
            p.border_width = (glass_enabled || !glass_show_borders) ? 0.0f : std::max(1.0f, 1.0f * dpi_scale);
            const bool is_edge_flush = (p.corner_radius <= 0.5f && corner_radius_px >= 0.0f && corner_radius_px <= 0.5f);
            if (is_edge_flush) {
                p.shadow_sigma = 0.0f;
                p.shadow_alpha = 0.0f;
            } else {
                p.shadow_sigma = 4.5f * dpi_scale;
                p.shadow_alpha = std::clamp((is_dark ? 0.16f : 0.09f) * glass_shadow_mul * op, 0.0f, 0.85f);
            }
            if (glass_enabled) {
                p.glass_strength = op;
                p.blur_mix = std::clamp((is_edge_flush ? 0.48f : 0.56f) * glass_frost_mul, 0.0f, 0.98f);
                p.edge_width_px = (is_edge_flush ? 9.0f : 10.0f) * dpi_scale;
                p.refraction_px = (is_edge_flush ? 7.5f : 11.0f) * dpi_scale * glass_refraction_mul;
                p.dispersion_px = std::clamp((is_edge_flush ? 0.04f : 0.06f) * glass_dispersion_mul, 0.0f, 0.14f);
                p.specular_alpha = std::clamp((is_dark ? 0.44f : 0.52f) * glass_specular_mul * spec_border_k * op, 0.0f, 1.0f);
                p.noise_alpha = 0.008f * op;
            } else {
                p.glass_strength = 0.0f;
                p.blur_mix = 0.0f;
            }
            break;
        }
        case SurfaceVariant::DockedEdgeBar: {
            p.corner_radius = 0.0f;
            p.squircle_n = 2.0f;
            p.fill_rgba8 = glass_enabled ? docked_edge_tint : ScaleColorAlpha(docked_edge_tint, op);
            p.border_rgba8 = 0u;
            p.border_width = 0.0f;
            p.shadow_sigma = 0.0f;
            p.shadow_alpha = 0.0f;
            if (glass_enabled) {
                p.glass_strength = op;
                p.blur_mix = std::clamp(1.0f + 0.85f * glass_frost_mul, 1.0f, 2.0f);
                p.edge_width_px = 9.0f * dpi_scale;
                p.refraction_px = 7.5f * dpi_scale * glass_refraction_mul;
                p.dispersion_px = std::clamp(0.04f * glass_dispersion_mul, 0.0f, 0.14f);
                p.specular_alpha = std::clamp((is_dark ? 0.36f : 0.42f) * glass_specular_mul * spec_border_k * op, 0.0f, 1.0f);
                p.noise_alpha = 0.009f * op;
            } else {
                p.glass_strength = 0.0f;
                p.blur_mix = 0.0f;
            }
            break;
        }
        case SurfaceVariant::AmbientCloud: {
            const float req_r = (corner_radius_px >= 0.0f) ? corner_radius_px : radius_lg;
            p.corner_radius = resolve_radius(req_r);
            const bool is_island = (p.corner_radius > 0.5f);
            p.squircle_n = is_island ? 4.0f : 2.0f;
            p.fill_rgba8 = glass_enabled ? ambient_cloud_tint : ScaleColorAlpha(ambient_cloud_tint, op);
            p.border_rgba8 = (glass_enabled || !glass_show_borders || !is_island) ? 0u : ScaleColorAlpha(border_subtle, op);
            p.border_width = (glass_enabled || !glass_show_borders || !is_island) ? 0.0f : std::max(1.0f, 1.0f * dpi_scale);
            if (is_island) {
                p.shadow_sigma = 8.0f * dpi_scale;
                p.shadow_alpha = std::clamp((is_dark ? 0.24f : 0.12f) * glass_shadow_mul * op, 0.0f, 0.85f);
            } else {
                p.shadow_sigma = 0.0f;
                p.shadow_alpha = 0.0f;
            }
            if (glass_enabled) {
                p.glass_strength = op;
                p.blur_mix = std::clamp(0.45f + 1.55f * glass_frost_mul, 0.45f, 2.0f);
                p.edge_width_px = 12.0f * dpi_scale;
                p.refraction_px = 12.0f * dpi_scale * glass_refraction_mul;
                p.dispersion_px = std::clamp((is_island ? 0.06f : 0.04f) * glass_dispersion_mul, 0.0f, 0.14f);
                p.specular_alpha = std::clamp((is_dark ? 0.44f : 0.52f) * glass_specular_mul * spec_border_k * op, 0.0f, 1.0f);
                p.noise_alpha = 0.011f * op;
            } else {
                p.glass_strength = 0.0f;
                p.blur_mix = 0.0f;
            }
            break;
        }
        case SurfaceVariant::LiquidDroplet: {
            p.corner_radius = resolve_radius(max_r);
            p.squircle_n = 4.0f;
            p.fill_rgba8 = glass_enabled ? droplet_tint : ScaleColorAlpha(bg_hover, op);
            p.border_rgba8 = 0u;
            p.border_width = 0.0f;
            p.shadow_sigma = 0.0f;
            p.shadow_alpha = 0.0f;
            if (glass_enabled) {
                p.glass_strength = op;
                p.blur_mix = std::clamp(0.04f * glass_frost_mul, 0.0f, 0.35f);
                p.edge_width_px = 7.0f * dpi_scale;
                p.refraction_px = 9.0f * dpi_scale * glass_refraction_mul;
                p.dispersion_px = std::clamp(0.06f * glass_dispersion_mul, 0.0f, 0.14f);
                p.specular_alpha = std::clamp((is_dark ? 0.48f : 0.54f) * glass_specular_mul * op, 0.0f, 1.0f);
                p.noise_alpha = 0.003f * op;
            } else {
                p.glass_strength = 0.0f;
                p.blur_mix = 0.0f;
            }
            break;
        }
        case SurfaceVariant::ModalDroplet: {
            p.corner_radius = resolve_radius(max_r);
            // Full capsules use pure semicircular ends (n=2.0) to match solid borders with zero shoulder mismatch.
            p.squircle_n = (p.corner_radius >= max_r - 0.5f) ? 2.0f : 4.0f;
            // Inline modal droplets sit inside an already-floating AmbientCloud island: zero drop shadow.
            p.shadow_sigma = 0.0f;
            p.shadow_alpha = 0.0f;
            p.fill_rgba8 = glass_enabled ? modal_droplet_tint : ScaleColorAlpha(bg_active, op);
            if (glass_enabled) {
                p.glass_strength = op;
                p.blur_mix = 2.0f; // Pure BgCloudTex match (single-fetch fast path, zero sharp SceneTex leak).
                p.edge_width_px = 4.0f * dpi_scale;
                p.refraction_px = 3.5f * dpi_scale * glass_refraction_mul;
                p.dispersion_px = 0.0f;
                p.specular_alpha = std::clamp((is_dark ? 0.28f : 0.36f) * glass_specular_mul * op, 0.0f, 1.0f);
                p.noise_alpha = 0.003f * op;
            } else {
                p.border_width = 1.0f;
                p.border_rgba8 = ScaleColorAlpha(border_subtle, op);
            }
            break;
        }
        case SurfaceVariant::SolidUtility: {
            p.corner_radius = resolve_radius(DpToPx(6.0f, dpi_scale));
            p.squircle_n = 2.0f;
            p.fill_rgba8 = ScaleColorAlpha(solid_background_base, op);
            p.border_rgba8 = ScaleColorAlpha(border_strong, op);
            p.border_width = std::max(1.0f, 1.0f * dpi_scale);
            p.shadow_sigma = 6.0f * dpi_scale;
            p.shadow_alpha = std::clamp((is_dark ? 0.28f : 0.14f) * glass_shadow_mul * op, 0.0f, 0.85f);
            p.glass_strength = 0.0f;
            p.blur_mix = 0.0f;
            break;
        }
        case SurfaceVariant::InvertedUtility: {
            p.corner_radius = resolve_radius(DpToPx(6.0f, dpi_scale));
            p.squircle_n = 2.0f;
            p.fill_rgba8 = ScaleColorAlpha(solid_background_inverted, op);
            p.border_rgba8 = glass_show_borders ? ScaleColorAlpha(border_subtle, op) : 0u;
            p.border_width = glass_show_borders ? std::max(1.0f, 1.0f * dpi_scale) : 0.0f;
            p.glass_strength = 0.0f;
            p.blur_mix = 0.0f;
            break;
        }
        case SurfaceVariant::MicaHost: {
            p.corner_radius = resolve_radius(radius_md);
            p.squircle_n = 2.0f;
            p.fill_rgba8 = bg_normal;
            p.border_rgba8 = glass_show_borders ? ScaleColorAlpha(border_subtle, op) : 0u;
            p.border_width = glass_show_borders ? std::max(1.0f, 1.0f * dpi_scale) : 0.0f;
            p.glass_strength = 0.0f;
            p.blur_mix = 0.0f;
            break;
        }
        case SurfaceVariant::SubCard: {
            p.corner_radius = resolve_radius(radius_sm);
            p.squircle_n = 2.0f;
            p.fill_rgba8 = ScaleColorAlpha(layer_fill_alt, op);
            p.border_rgba8 = glass_show_borders ? ScaleColorAlpha(border_subtle, 0.5f * op) : 0u;
            p.border_width = glass_show_borders ? 1.0f : 0.0f;
            p.glass_strength = 0.0f;
            p.blur_mix = 0.0f;
            break;
        }
    }
    return p;
}

} // namespace qv::ui
