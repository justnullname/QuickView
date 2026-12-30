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
    bool     color_prevalence = false;   // Windows DWM\ColorPrevalence (accent on titlebar & window border)
    uint32_t accent_argb8 = 0xFF0078D4u; // 0xAARRGGBB (Windows default blue)
    uint32_t accent_palette[7] = {};     // Optional Windows AccentPalette slots 0..6 (Light3..Dark3)
};

// Resolved conceptual color palette in 0xAARRGGBB format (aligned to WinUI 3 / Windows 11 Design Tokens).
struct ThemePalette {
    bool     is_dark = true;

    // TextFill (foreground text & icons)
    uint32_t text_primary = 0xFFF3F5F8u;             // TextFillColorPrimary
    uint32_t text_secondary = 0xFFB0B7C3u;           // TextFillColorSecondary
    uint32_t text_disabled = 0x6BB0B7C3u;            // TextFillColorDisabled
    uint32_t text_on_accent_primary = 0xFF0A0D12u;   // TextOnAccentFillColorPrimary (on accent_fill_default)
    uint32_t text_on_inverted_primary = 0xFFF2F5F9u; // Light ink on solid_background_inverted
    uint32_t text_on_inverted_secondary = 0xFFD0D7E2u;
    uint32_t text_on_inverted_tertiary = 0xFFB5C0D0u;
    uint32_t text_shadow_scrim = 0x80000000u;        // Contrast drop shadow behind floating chrome

    // AccentFill & AccentText (WinUI 3 AccentPalette semantic roles)
    uint32_t accent = 0xFF4CC2FFu;                   // AccentFillColorDefault (Dark: Light2, Light: Dark1)
    uint32_t accent_hover = 0xFF6CD0FFu;             // AccentFillColorSecondary (Dark: Light3, Light: Accent)
    uint32_t accent_text_primary = 0xFF4CC2FFu;      // AccentTextFillColorPrimary (Dark: Light2, Light: Accent >= 4.5:1)
    uint32_t accent_fill_subtle = 0x334CC2FFu;       // Low-alpha selection/hover accent tint
    uint32_t accent_fill_medium = 0x614CC2FFu;       // Medium-alpha progress/wedge accent tint
    uint32_t accent_fill_strong = 0x944CC2FFu;       // Strong-alpha fill/liquid progress tint

    // SubtleFill & ControlFill (neutral interactive surfaces)
    uint32_t subtle_fill_transparent = 0x00000000u;
    uint32_t subtle_fill_secondary = 0x1AFFFFFFu;    // Hover highlight
    uint32_t subtle_fill_tertiary = 0x2EFFFFFFu;     // Pressed highlight
    uint32_t subtle_fill_disabled = 0x0FFFFFFFu;
    uint32_t control_fill_default = 0x16FFFFFFu;     // Secondary button / chip resting
    uint32_t control_fill_secondary = 0x26FFFFFFu;   // Secondary button / dropdown pill hover
    uint32_t control_fill_input_well = 0x2E000000u;  // Recessed input / slider / segmented well
    uint32_t control_thumb_fill = 0xFFFFFFFFu;       // Slider thumb knob

    // SolidBackgroundFill, LayerFill, SmokeFill & Acrylic/Glass optical bases
    uint32_t window_bg = 0xFF141414u;                // SolidBackgroundFillColorBase (window canvas)
    uint32_t surface_bg = 0xE6202226u;               // Contrast anchor surface
    uint32_t solid_background_base = 0xFA1B1E26u;    // Theme-adaptive solid flyout / tooltip / popup
    uint32_t solid_background_inverted = 0xCC101216u;// Always-dark utility surface (HUD / handle)
    uint32_t layer_fill_default = 0x24080A10u;       // Nested rail / card / disc surface
    uint32_t layer_fill_alt = 0x1EFFFFFFu;           // Secondary nested surface
    uint32_t layer_fill_elevated = 0x7810131Au;      // Elevated non-glass inner disc / pill
    uint32_t acrylic_background_tint = 0x1614161Bu;  // Native Acrylic tint veil
    uint32_t smoke_fill_default = 0x55000000u;       // Modal / crop backdrop scrim
    uint32_t smoke_fill_subtle = 0x33000000u;        // Lightweight scan strip / scrim
    uint32_t glass_tint = 0x381E2026u;
    uint32_t glass_capsule_tint = 0x2E1C1F26u;
    uint32_t glass_capsule_solid = 0xF21C1E24u;
    uint32_t glass_frosted_tint = 0x6B181B22u;
    uint32_t glass_frosted_solid = 0xF51C1E24u;
    uint32_t glass_docked_tint = 0x4A1D222Eu;
    uint32_t glass_docked_solid = 0xF5181B22u;
    uint32_t glass_ambient_tint = 0x451D222Eu;
    uint32_t glass_droplet_tint = 0x101C1F26u;
    uint32_t glass_modal_droplet_tint = 0x26363F4Eu;

    // Strokes & Dividers
    uint32_t border_subtle = 0x33FFFFFFu;            // ControlStrokeColorDefault
    uint32_t border_strong = 0x52FFFFFFu;            // ControlStrongStrokeColorDefault
    uint32_t surface_stroke_flyout = 0x66000000u;    // SurfaceStrokeColorFlyout
    uint32_t divider_stroke_default = 0x2EFFFFFFu;   // DividerStrokeColorDefault
    uint32_t window_border = 0u;                     // 0 = DWMWA_COLOR_DEFAULT, else active Win11 1px border

    // SystemFill (semantic status colors)
    uint32_t system_fill_success = 0xFF6CCB5Fu;
    uint32_t system_fill_success_subtle = 0x3D6CCB5Fu;
    uint32_t system_fill_caution = 0xFFFFB74Du;
    uint32_t system_fill_critical = 0xFFE5484Du;
    uint32_t system_fill_critical_hover = 0xFFF2555Au;
    uint32_t system_fill_critical_subtle = 0x38E5484Du;
    uint32_t text_on_critical_primary = 0xFFFFFFFFu;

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

// Resolves Win11 DWM border color (0 = DWMWA_COLOR_DEFAULT).
// border_mode: 0 = Follow OS ColorPrevalence (OS AccentPalette[3]), 1 = Always Accent, 2 = Off.
uint32_t ResolveWindowBorderAccent(const SystemThemeSnapshot& os_sys,
                                   uint32_t custom_accent_argb8,
                                   bool use_custom_accent,
                                   int32_t border_mode) noexcept;

// Resolves complete semantic ThemePalette from user mode + OS snapshot.
ThemePalette ResolveThemePalette(ThemeMode mode, const SystemThemeSnapshot& sys) noexcept;

} // namespace qv::core
