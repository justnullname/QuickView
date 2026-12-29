#pragma once
#include <cstdint>

namespace qv::core {

enum class ThemeMode : uint8_t {
    System = 0,
    Dark = 1,
    Light = 2
};

struct SystemThemeSnapshot {
    bool     system_is_dark = true;
    bool     high_contrast = false;
    uint32_t accent_argb8 = 0xFF0078D4u; // 0xAARRGGBB (Windows default blue)
    uint32_t accent_palette[7] = {};     // Optional Windows AccentPalette slots 0..6 (Light3..Dark3)
};

// Resolved semantic color palette in 0xAARRGGBB format (matches RHI/DComp convention).
struct ThemePalette {
    bool     is_dark = true;
    uint32_t window_bg = 0xFF141414u;
    uint32_t surface_bg = 0xE6202226u;
    uint32_t card_bg = 0xCC101216u;
    uint32_t glass_tint = 0x38202228u;
    uint32_t border_subtle = 0x33FFFFFFu;
    uint32_t window_border = 0xFF33363Cu;
    uint32_t text_primary = 0xFFF3F5F8u;
    uint32_t text_secondary = 0xFFB0B7C3u;
    uint32_t accent = 0xFF4CC2FFu;
    uint32_t accent_hover = 0xFF6CD0FFu;
    uint32_t accent_text = 0xFF0A0D12u;
    float    glass_specular_alpha = 0.22f;
    float    glass_noise_alpha = 0.015f;
};

// Computes WCAG 2.1 relative luminance in [0.0, 1.0] for an 0xAARRGGBB color.
float ComputeRelativeLuminance(uint32_t argb8) noexcept;

// Computes WCAG 2.1 contrast ratio in [1.0, 21.0] between two 0xAARRGGBB colors.
float ComputeContrastRatio(uint32_t argb8_a, uint32_t argb8_b) noexcept;

// Clamps an arbitrary system accent color so it meets minimum contrast against the theme surface.
uint32_t ClampAccentForContrast(uint32_t raw_accent_argb8,
                                uint32_t surface_argb8,
                                bool is_dark_theme,
                                float min_contrast = 4.5f) noexcept;

// Resolves complete semantic ThemePalette from user mode + OS snapshot.
ThemePalette ResolveThemePalette(ThemeMode mode, const SystemThemeSnapshot& sys) noexcept;

} // namespace qv::core
