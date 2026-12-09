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
        p.window_bg = 0xFF141414u;
        p.surface_bg = 0xE6202226u;
        p.card_bg = 0xCC101216u;
        p.glass_tint = 0x381E2026u;
        p.border_subtle = sys.high_contrast ? 0xCCFFFFFFu : 0x33FFFFFFu;
        p.window_border = 0xFF33363Cu;
        p.text_primary = 0xFFF3F5F8u;
        p.text_secondary = 0xFFB0B7C3u;
        p.glass_specular_alpha = 0.24f;
        p.glass_noise_alpha = 0.015f;
    } else {
        p.window_bg = 0xFFF3F3F3u;
        p.surface_bg = 0xEBF7F8FAu;
        p.card_bg = 0xCC101216u; // Debug HUD always stays crisp dark card
        p.glass_tint = 0x48F5F7FAu;
        p.border_subtle = sys.high_contrast ? 0xCC000000u : 0x26000000u;
        p.window_border = 0xFFC8CDD5u;
        p.text_primary = 0xFF14171Cu;
        p.text_secondary = 0xFF525A66u;
        p.glass_specular_alpha = 0.32f;
        p.glass_noise_alpha = 0.012f;
    }

    p.accent = ClampAccentForContrast(sys.accent_argb8, p.surface_bg, p.is_dark, 4.5f);
    p.accent_hover = LerpRgb(p.accent, p.is_dark ? 0xFFFFFFFFu : 0xFF000000u, 0.14f);

    const float c_white = ComputeContrastRatio(p.accent, 0xFFFFFFFFu);
    const float c_black = ComputeContrastRatio(p.accent, 0xFF0A0D12u);
    p.accent_text = (c_white >= c_black) ? 0xFFFFFFFFu : 0xFF0A0D12u;
    return p;
}

} // namespace qv::core
