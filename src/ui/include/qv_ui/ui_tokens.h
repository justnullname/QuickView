#pragma once
#include "qv_core/config_store.h"
#include "qv_core/theme_system.h"
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/i18n_strings.h"
#include "qv_ui/ui_layout.h"
#include <cstdint>
#include <string_view>

namespace qv::ui {

enum class SurfaceVariant : uint8_t {
    ClearCapsule    = 0, // Crystal-clear liquid glass: G3 corners, low blur, clamped bevel refraction
    FrostedPanel    = 1, // Floating frosted panel: medium-high blur, soft downward shadow
    SolidUtility    = 2, // glass_strength=0, theme-adaptive solid surface (Tooltip / elevated card)
    MicaHost        = 3, // zero internal blur/fill, lets Win11 system Mica shine through
    SubCard         = 4, // nested subtle container inside FrostedPanel / DockedEdgeBar / SolidUtility
    LiquidDroplet   = 5, // Interactive hover liquid lens droplet (shares SceneTex, zero idle cost)
    DockedEdgeBar   = 6, // Edge-flush docked glass bar: zero shadow, crisp edge bevel
    AmbientCloud    = 7, // iOS luminous melted color-cloud glass for large overlays & floating islands
    ModalDroplet    = 8, // Modal-safe liquid droplet sampling BgCloudTex (never punches sharp SceneTex hole)
    InvertedUtility = 9  // glass_strength=0, always-dark utility surface (F12 diagnostic HUD)
};

struct UiTokens {
    float            dpi_scale = 1.0f;
    float            raw_dpi_scale = 1.0f;
    float            ui_scale_mul = 1.0f;
    bool             is_dark = true;
    bool             glass_enabled = true;
    bool             rounded_corners = true;
    bool             is_cjk_locale = false;
    Language         resolved_language = Language::EnUs;
    std::string_view locale_bcp47 = "en-us";
    float            icon_stroke_weight = 1.0f;

    // Spacing scale in physical pixels (4 / 8 / 12 / 16 dp)
    float space_xs = 4.0f;
    float space_sm = 8.0f;
    float space_md = 12.0f;
    float space_lg = 16.0f;

    // Corner radius scale in physical pixels
    float radius_sm = 6.0f;
    float radius_md = 10.0f;
    float radius_lg = 14.0f;
    float radius_pill = 999.0f;

    // Typography scale in DIP (auto +1dp for CJK locales)
    float font_caption_dip = 11.0f;
    float font_body_dip = 12.0f;
    float font_subtitle_dip = 14.0f;
    float font_title_dip = 16.0f;

    // Conceptual WinUI 3 semantic tokens (0xAARRGGBB) — single source of truth from ThemePalette
    uint32_t bg_normal = 0x00000000u;                   // SubtleFillColorTransparent
    uint32_t bg_hover = 0x1AFFFFFFu;                    // SubtleFillColorSecondary
    uint32_t bg_active = 0x2EFFFFFFu;                   // SubtleFillColorTertiary
    uint32_t bg_disabled = 0x0FFFFFFFu;                 // SubtleFillColorDisabled

    uint32_t fg_normal = 0xFFF3F5F8u;                   // TextFillColorPrimary
    uint32_t fg_muted = 0xFFB0B7C3u;                    // TextFillColorSecondary
    uint32_t fg_disabled = 0x6BB0B7C3u;                 // TextFillColorDisabled
    uint32_t text_on_inverted_primary = 0xFFF2F5F9u;    // Light text on solid_background_inverted
    uint32_t text_on_inverted_secondary = 0xFFD0D7E2u;
    uint32_t text_on_inverted_tertiary = 0xFFB5C0D0u;
    uint32_t text_shadow_scrim = 0x80000000u;           // Drop shadow scrim behind floating icons

    uint32_t accent = 0xFF4CC2FFu;                      // AccentFillColorDefault (Dark: Light2, Light: Dark1)
    uint32_t accent_hover = 0xFF6CD0FFu;                // AccentFillColorSecondary
    uint32_t accent_text_primary = 0xFF4CC2FFu;         // AccentTextFillColorPrimary (Dark: Light2, Light: Accent >= 4.5:1)
    uint32_t accent_fg = 0xFF0A0D12u;                   // TextOnAccentFillColorPrimary
    uint32_t accent_fill_subtle = 0x334CC2FFu;          // Low-alpha accent selection/hover tint
    uint32_t accent_fill_medium = 0x614CC2FFu;          // Medium-alpha accent progress/sector tint
    uint32_t accent_fill_strong = 0x944CC2FFu;          // High-alpha accent fill tint

    uint32_t system_fill_success = 0xFF6CCB5Fu;
    uint32_t system_fill_success_subtle = 0x3D6CCB5Fu;
    uint32_t danger = 0xFFE5484Du;                      // SystemFillColorCritical
    uint32_t danger_hover = 0xFFF2555Au;
    uint32_t system_fill_critical_subtle = 0x38E5484Du;
    uint32_t danger_fg = 0xFFFFFFFFu;                   // TextOnCriticalPrimary
    uint32_t warning = 0xFFFFB74Du;                     // SystemFillColorCaution

    uint32_t divider = 0x2EFFFFFFu;                     // DividerStrokeColorDefault
    uint32_t border_subtle = 0x33FFFFFFu;               // ControlStrokeColorDefault
    uint32_t border_strong = 0x52FFFFFFu;               // ControlStrongStrokeColorDefault
    uint32_t surface_stroke_flyout = 0x66000000u;       // SurfaceStrokeColorFlyout

    uint32_t control_fill_default = 0x16FFFFFFu;        // ControlFillColorDefault
    uint32_t control_fill_secondary = 0x26FFFFFFu;      // ControlFillColorSecondary (hover)
    uint32_t control_fill_input_well = 0x2E000000u;     // ControlFillColorInputWell (recessed well)
    uint32_t control_thumb_fill = 0xFFFFFFFFu;          // ControlThumbFill

    uint32_t solid_background_base = 0xFA1B1E26u;       // SolidBackgroundFillColorBase (theme-adaptive flyout/tooltip)
    uint32_t solid_background_inverted = 0xCC101216u;   // SolidBackgroundFillColorInverted (always-dark utility)
    uint32_t layer_fill_default = 0x24080A10u;          // LayerFillColorDefault (rail / card / disc)
    uint32_t layer_fill_alt = 0x1EFFFFFFu;              // LayerFillColorAlt (subcard)
    uint32_t layer_fill_elevated = 0x7810131Au;         // LayerFillColorElevated (center hub)
    uint32_t acrylic_background_tint = 0x1614161Bu;     // AcrylicBackgroundFillColorDefault
    uint32_t smoke_fill_default = 0x55000000u;          // SmokeFillColorDefault (scrim dimmer)
    uint32_t smoke_fill_subtle = 0x33000000u;           // SmokeFillColorSubtle (scan strip)

    // Surface optical base tints (single-channel opacity driven via surface_opacity_scale)
    float    surface_opacity_scale = 1.0f;
    uint32_t capsule_tint = 0x2E1C1F26u;
    uint32_t frosted_tint = 0x6B181B22u;
    uint32_t docked_edge_tint = 0x4A1D222Eu;
    uint32_t ambient_cloud_tint = 0x451D222Eu;
    uint32_t droplet_tint = 0x101C1F26u;
    uint32_t modal_droplet_tint = 0x26363F4Eu;
    float    specular_alpha = 0.22f;
    float    noise_alpha = 0.010f;

    // Config-driven Liquid Glass optical engine multipliers (0=Crystal, 1=Frosted, 2=Custom)
    int32_t  glass_preset = 0;
    bool     glass_animations = true;
    bool     glass_show_borders = true;
    bool     glass_ambient_dimmer = true;
    float    glass_refraction_mul = 1.0f;
    float    glass_dispersion_mul = 1.0f;
    float    glass_frost_mul = 1.0f;
    float    glass_tint_density_mul = 1.0f;
    float    glass_specular_mul = 1.0f;
    float    glass_shadow_mul = 1.0f;
    float    glass_blur_radius_px = 18.0f;

    qv::rhi::SdfPrimitive BuildSurfacePrimitive(
        SurfaceVariant variant,
        const Rect& rect_px,
        float corner_radius_px = -1.0f,
        float opacity = 1.0f) const noexcept;
};

// Detects zh-* or ja-* locales for CJK +1dp typography compensation.
bool IsCjkLocale(std::string_view locale_bcp47) noexcept;

// Maps general.ui_scale_preset (0..11) to its preset scale factor (0 = Auto -> 1.0f, 1..11 -> 0.75f..3.00f).
float ResolveUiScalePresetMultiplier(int32_t preset) noexcept;

// Resolves effective UI scale: preset 0 (Auto) clamps raw OS DPI to [0.75, 4.0];
// presets 1..11 act as absolute scale overrides (75%..300%) independent of OS DPI.
float ResolveEffectiveUiScale(float raw_dpi_scale, int32_t preset) noexcept;

// Scales the alpha channel of an 0xAARRGGBB color by [0, 1].
uint32_t ScaleColorAlpha(uint32_t argb8, float alpha_mul) noexcept;

// Builds complete ThemePalette + UiTokens directly from AppConfig + OS theme snapshot + DPI + system locale.
UiTokens BuildUiTokens(const qv::core::AppConfig& cfg,
                       const qv::core::SystemThemeSnapshot& sys,
                       float dpi_scale,
                       std::string_view system_locale_bcp47 = "en-us",
                       float surface_opacity_scale = 1.0f,
                       const qv::core::ThemeMode* theme_override = nullptr,
                       qv::core::ThemePalette* out_palette = nullptr) noexcept;

// Legacy convenience overload resolving UiTokens from pre-resolved ThemePalette + DPI + locale + glass flag.
UiTokens ResolveUiTokens(const qv::core::ThemePalette& palette,
                         float dpi_scale,
                         std::string_view locale_bcp47 = "en-us",
                         bool glass_enabled = true,
                         float surface_opacity_scale = 1.0f) noexcept;

} // namespace qv::ui
