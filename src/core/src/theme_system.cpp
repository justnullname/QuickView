#include "qv_core/theme_system.h"
#include <algorithm>
#include <cmath>

namespace qv::core {

namespace {

float SrgbChannelToLinear(uint8_t c) noexcept {
    const float v = static_cast<float>(c) / 255.0f;
    return (v <= 0.04045f) ? (v / 12.92f) : std::pow((v + 0.055f) / 1.055f, 2.4f);
}

uint8_t FloatToU8(float v) noexcept {
    const float clamped = std::clamp(v, 0.0f, 1.0f);
    return static_cast<uint8_t>(std::lround(clamped * 255.0f));
}

uint32_t PackArgb8(uint8_t a, uint8_t r, uint8_t g, uint8_t b) noexcept {
    return (static_cast<uint32_t>(a) << 24u) |
           (static_cast<uint32_t>(r) << 16u) |
           (static_cast<uint32_t>(g) << 8u) |
           static_cast<uint32_t>(b);
}

void UnpackRgbF(uint32_t argb8, float& r, float& g, float& b) noexcept {
    r = static_cast<float>((argb8 >> 16u) & 0xFFu) / 255.0f;
    g = static_cast<float>((argb8 >> 8u) & 0xFFu) / 255.0f;
    b = static_cast<float>(argb8 & 0xFFu) / 255.0f;
}

uint32_t LerpRgb(uint32_t from_argb8, uint32_t to_argb8, float t) noexcept {
    float r0 = 0.0f, g0 = 0.0f, b0 = 0.0f;
    float r1 = 0.0f, g1 = 0.0f, b1 = 0.0f;
    UnpackRgbF(from_argb8, r0, g0, b0);
    UnpackRgbF(to_argb8, r1, g1, b1);
    const float k = std::clamp(t, 0.0f, 1.0f);
    const uint8_t a = static_cast<uint8_t>((from_argb8 >> 24u) & 0xFFu);
    return PackArgb8(a,
                     FloatToU8(r0 + (r1 - r0) * k),
                     FloatToU8(g0 + (g1 - g0) * k),
                     FloatToU8(b0 + (b1 - b0) * k));
}

} // namespace

float ComputeRelativeLuminance(uint32_t argb8) noexcept {
    const float r = SrgbChannelToLinear(static_cast<uint8_t>((argb8 >> 16u) & 0xFFu));
    const float g = SrgbChannelToLinear(static_cast<uint8_t>((argb8 >> 8u) & 0xFFu));
    const float b = SrgbChannelToLinear(static_cast<uint8_t>(argb8 & 0xFFu));
    return 0.2126f * r + 0.7152f * g + 0.0722f * b;
}

float ComputeContrastRatio(uint32_t argb8_a, uint32_t argb8_b) noexcept {
    const float la = ComputeRelativeLuminance(argb8_a);
    const float lb = ComputeRelativeLuminance(argb8_b);
    const float hi = std::max(la, lb);
    const float lo = std::min(la, lb);
    return (hi + 0.05f) / (lo + 0.05f);
}

uint32_t ClampAccentForContrast(uint32_t raw_accent_argb8,
                                uint32_t surface_argb8,
                                bool is_dark_theme,
                                float min_contrast) noexcept {
    const uint32_t opaque_accent = 0xFF000000u | (raw_accent_argb8 & 0x00FFFFFFu);
    const uint32_t opaque_surface = 0xFF000000u | (surface_argb8 & 0x00FFFFFFu);
    if (ComputeContrastRatio(opaque_accent, opaque_surface) >= min_contrast) {
        return opaque_accent;
    }

    // Binary search blend towards pure white (dark theme) or deep slate (light theme)
    // to preserve hue while guaranteeing WCAG readability.
    const uint32_t target = is_dark_theme ? 0xFFFFFFFFu : 0xFF000000u;
    float lo = 0.0f;
    float hi = 1.0f;
    uint32_t best = target;
    for (int iter = 0; iter < 12; ++iter) {
        const float mid = 0.5f * (lo + hi);
        const uint32_t cand = LerpRgb(opaque_accent, target, mid);
        if (ComputeContrastRatio(cand, opaque_surface) >= min_contrast) {
            best = cand;
            hi = mid;
        } else {
            lo = mid;
        }
    }
    return best;
}

uint32_t ResolveWindowBorderAccent(const SystemThemeSnapshot& os_sys,
                                   uint32_t custom_accent_argb8,
                                   bool use_custom_accent,
                                   int32_t border_mode) noexcept {
    if (border_mode == 2) return 0u;
    const uint32_t sys_border_rgb =
        ((os_sys.accent_palette[3] >> 24u) != 0u)
            ? (0xFF000000u | (os_sys.accent_palette[3] & 0x00FFFFFFu))
            : (0xFF000000u | (os_sys.accent_argb8 & 0x00FFFFFFu));
    if (border_mode == 1) {
        return use_custom_accent ? (0xFF000000u | (custom_accent_argb8 & 0x00FFFFFFu)) : sys_border_rgb;
    }
    return os_sys.color_prevalence ? sys_border_rgb : 0u;
}

ThemePalette ResolveThemePalette(ThemeMode mode, const SystemThemeSnapshot& sys) noexcept {
    ThemePalette p{};
    if (mode == ThemeMode::Dark) {
        p.is_dark = true;
    } else if (mode == ThemeMode::Light) {
        p.is_dark = false;
    } else {
        p.is_dark = sys.system_is_dark;
    }

    if (p.is_dark) {
        p.text_primary = 0xFFF3F5F8u;
        p.text_secondary = 0xFFB0B7C3u;
        p.text_disabled = 0x6BB0B7C3u;
        p.text_on_inverted_primary = 0xFFF2F5F9u;
        p.text_on_inverted_secondary = 0xFFD0D7E2u;
        p.text_on_inverted_tertiary = 0xFFB5C0D0u;
        p.text_shadow_scrim = 0x80000000u;

        p.subtle_fill_transparent = 0x00000000u;
        p.subtle_fill_secondary = 0x1AFFFFFFu;
        p.subtle_fill_tertiary = 0x2EFFFFFFu;
        p.subtle_fill_disabled = 0x0FFFFFFFu;
        p.control_fill_default = 0x16FFFFFFu;
        p.control_fill_secondary = 0x26FFFFFFu;
        p.control_fill_input_well = 0x2E000000u;
        p.control_thumb_fill = 0xFFFFFFFFu;

        p.window_bg = 0xFF141414u;
        p.surface_bg = 0xE6202226u;
        p.solid_background_base = 0xFA1B1E26u;
        p.solid_background_inverted = 0xCC101216u;
        p.layer_fill_default = 0x24080A10u;
        p.layer_fill_alt = 0x1EFFFFFFu;
        p.layer_fill_elevated = 0x7810131Au;
        p.acrylic_background_tint = 0x1614161Bu;
        p.smoke_fill_default = 0x55000000u;
        p.smoke_fill_subtle = 0x33000000u;
        p.glass_tint = 0x381E2026u;
        p.glass_capsule_tint = 0x2E1C1F26u;
        p.glass_capsule_solid = 0xF21C1E24u;
        p.glass_frosted_tint = 0x6B181B22u;
        p.glass_frosted_solid = 0xF51C1E24u;
        p.glass_docked_tint = 0x4A1D222Eu;
        p.glass_docked_solid = 0xF5181B22u;
        p.glass_ambient_tint = 0x451D222Eu;
        p.glass_droplet_tint = 0x101C1F26u;
        p.glass_modal_droplet_tint = 0x26363F4Eu;

        p.border_subtle = sys.high_contrast ? 0xCCFFFFFFu : 0x33FFFFFFu;
        p.border_strong = sys.high_contrast ? 0xE6FFFFFFu : 0x52FFFFFFu;
        p.surface_stroke_flyout = 0x66000000u;
        p.divider_stroke_default = 0x2EFFFFFFu;
        p.window_border = 0u;

        p.system_fill_success = 0xFF6CCB5Fu;
        p.system_fill_caution = 0xFFFFB74Du;
        p.system_fill_critical = 0xFFE5484Du;
        p.system_fill_critical_hover = 0xFFF2555Au;
        p.text_on_critical_primary = 0xFFFFFFFFu;
        p.glass_specular_alpha = 0.24f;
        p.glass_noise_alpha = 0.015f;
    } else {
        p.text_primary = 0xFF14171Cu;
        p.text_secondary = 0xFF525A66u;
        p.text_disabled = 0x6B525A66u;
        p.text_on_inverted_primary = 0xFFF2F5F9u;
        p.text_on_inverted_secondary = 0xFFD0D7E2u;
        p.text_on_inverted_tertiary = 0xFFB5C0D0u;
        p.text_shadow_scrim = 0x99FFFFFFu;

        p.subtle_fill_transparent = 0x00000000u;
        p.subtle_fill_secondary = 0x0D000000u;
        p.subtle_fill_tertiary = 0x1A000000u;
        p.subtle_fill_disabled = 0x0A000000u;
        p.control_fill_default = 0x0F000000u;
        p.control_fill_secondary = 0x1A000000u;
        p.control_fill_input_well = 0x12000000u;
        p.control_thumb_fill = 0xFFFFFFFFu;

        p.window_bg = 0xFFF3F3F3u;
        p.surface_bg = 0xEBF7F8FAu;
        p.solid_background_base = 0xFAF7F9FCu;
        p.solid_background_inverted = 0xCC101216u;
        p.layer_fill_default = 0x12000000u;
        p.layer_fill_alt = 0x14000000u;
        p.layer_fill_elevated = 0x8CEEF2F8u;
        p.acrylic_background_tint = 0x1EF6F7FAu;
        p.smoke_fill_default = 0x3DF0F2F6u;
        p.smoke_fill_subtle = 0x1A000000u;
        p.glass_tint = 0x48F5F7FAu;
        p.glass_capsule_tint = 0x36F4F7FCu;
        p.glass_capsule_solid = 0xF5EEF1F6u;
        p.glass_frosted_tint = 0x7DF4F6FAu;
        p.glass_frosted_solid = 0xF7F4F6FAu;
        p.glass_docked_tint = 0x68F3F6FBu;
        p.glass_docked_solid = 0xF7F4F6FAu;
        p.glass_ambient_tint = 0x64F3F6FBu;
        p.glass_droplet_tint = 0x16F4F7FCu;
        p.glass_modal_droplet_tint = 0x4CF7F9FDu;

        p.border_subtle = sys.high_contrast ? 0xCC000000u : 0x26000000u;
        p.border_strong = sys.high_contrast ? 0xE6000000u : 0x3D000000u;
        p.surface_stroke_flyout = 0x38000000u;
        p.divider_stroke_default = 0x24000000u;
        p.window_border = 0u;

        p.system_fill_success = 0xFF0F7B0Fu;
        p.system_fill_caution = 0xFFE65100u;
        p.system_fill_critical = 0xFFD32F2Fu;
        p.system_fill_critical_hover = 0xFFE53935u;
        p.text_on_critical_primary = 0xFFFFFFFFu;
        p.glass_specular_alpha = 0.32f;
        p.glass_noise_alpha = 0.012f;
    }

    if ((sys.accent_palette[3] >> 24u) != 0u) {
        // WinUI 3 AccentPalette semantic mapping with legibility guarantees against neutral icons:
        //   Dark:  AccentFill = Light2 (slot[1]), Hover = Light3 (slot[0]), AccentText = Light2 (distinct from white)
        //   Light: AccentFill = Dark1  (slot[4]), Hover = Accent (slot[3]), AccentText = Accent >= 4.5:1 (distinct from black)
        if (p.is_dark) {
            const uint32_t light2 = ((sys.accent_palette[1] >> 24u) != 0u) ? sys.accent_palette[1] : sys.accent_argb8;
            p.accent = ClampAccentForContrast(light2, p.surface_bg, true, 4.5f);
            p.accent_text_primary = p.accent;
            p.accent_hover = ((sys.accent_palette[0] >> 24u) != 0u)
                                 ? ClampAccentForContrast(sys.accent_palette[0], p.surface_bg, true, 4.5f)
                                 : LerpRgb(p.accent, 0xFFFFFFFFu, 0.14f);
        } else {
            const uint32_t dark1 = ((sys.accent_palette[4] >> 24u) != 0u) ? sys.accent_palette[4] : sys.accent_argb8;
            p.accent = ClampAccentForContrast(dark1, p.surface_bg, false, 4.5f);
            const uint32_t accent_mid = ClampAccentForContrast(sys.accent_palette[3], p.surface_bg, false, 4.5f);
            p.accent_text_primary = accent_mid;
            p.accent_hover = accent_mid;
        }
    } else {
        p.accent = ClampAccentForContrast(sys.accent_argb8, p.surface_bg, p.is_dark, 4.5f);
        p.accent_hover = LerpRgb(p.accent, p.is_dark ? 0xFFFFFFFFu : 0xFF000000u, 0.14f);
        p.accent_text_primary = p.accent;
    }

    auto with_alpha = [](uint32_t argb, uint8_t a) noexcept -> uint32_t {
        return (static_cast<uint32_t>(a) << 24u) | (argb & 0x00FFFFFFu);
    };
    p.accent_fill_subtle = with_alpha(p.accent, p.is_dark ? 0x33u : 0x24u);          // 20% dark / 14% light
    p.accent_fill_medium = with_alpha(p.accent, p.is_dark ? 0x61u : 0x47u);          // 38% dark / 28% light
    p.accent_fill_strong = with_alpha(p.accent, p.is_dark ? 0x94u : 0x6Bu);          // 58% dark / 42% light
    p.system_fill_success_subtle = with_alpha(p.system_fill_success, p.is_dark ? 0x3Du : 0x29u);
    p.system_fill_critical_subtle = with_alpha(p.system_fill_critical, p.is_dark ? 0x38u : 0x24u);

    p.window_border = ResolveWindowBorderAccent(sys, sys.accent_argb8, false, 0);

    const float c_white = ComputeContrastRatio(p.accent, 0xFFFFFFFFu);
    const float c_black = ComputeContrastRatio(p.accent, 0xFF0A0D12u);
    p.text_on_accent_primary = (c_white >= c_black) ? 0xFFFFFFFFu : 0xFF0A0D12u;
    return p;
}

} // namespace qv::core
