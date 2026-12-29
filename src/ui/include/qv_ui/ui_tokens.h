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
    ClearCapsule  = 0, // Crystal-clear liquid glass: G3 corners, low blur, clamped bevel refraction
    FrostedPanel  = 1, // Floating frosted panel: medium-high blur, soft downward shadow
    SolidUtility  = 2, // glass_strength=0, pure translucent dark utility card (F12 HUD / Tooltip)
    MicaHost      = 3, // zero internal blur/fill, lets Win11 system Mica shine through
    SubCard       = 4, // nested subtle container inside FrostedPanel / DockedEdgeBar / SolidUtility
    LiquidDroplet = 5, // Interactive hover liquid lens droplet (shares SceneTex, zero idle cost)
    DockedEdgeBar = 6, // Edge-flush docked glass bar: zero shadow, crisp edge bevel
    AmbientCloud  = 7, // iOS luminous melted color-cloud glass for large overlays & floating islands
    ModalDroplet  = 8  // Modal-safe liquid droplet sampling BgCloudTex (never punches sharp SceneTex hole)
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

    // Semantic state colors (0xAARRGGBB) derived from ThemePalette
    uint32_t bg_normal = 0x00000000u;
    uint32_t bg_hover = 0x26FFFFFFu;
    uint32_t bg_active = 0x3DFFFFFFu;
    uint32_t bg_disabled = 0x10FFFFFFu;

    uint32_t fg_normal = 0xFFF3F5F8u;
    uint32_t fg_muted = 0xFFB0B7C3u;
    uint32_t fg_disabled = 0x66B0B7C3u;

    uint32_t raw_accent = 0xFF0078D4u; // Pre-clamped Windows/custom accent hue for vivid radial glow
    uint32_t accent = 0xFF4CC2FFu;
    uint32_t accent_hover = 0xFF6CD0FFu;
    uint32_t accent_fg = 0xFF0A0D12u;

    uint32_t danger = 0xFFE53935u;
    uint32_t danger_hover = 0xFFEF5350u;
    uint32_t danger_fg = 0xFFFFFFFFu;

    uint32_t warning = 0xFFFFB74Du;
    uint32_t divider = 0x2EFFFFFFu;
    uint32_t border_subtle = 0x33FFFFFFu;
    uint32_t border_strong = 0x59FFFFFFu;

    // Underlying surface optical base colors (single-channel opacity driven via surface_opacity_scale)
    float    surface_opacity_scale = 1.0f;
    uint32_t capsule_tint = 0x2E1C1F26u;
    uint32_t frosted_tint = 0x6B181B22u;
    uint32_t docked_edge_tint = 0x4A1D222Eu;
    uint32_t ambient_cloud_tint = 0x451D222Eu;
    uint32_t solid_utility_fill = 0xCC101216u;
    uint32_t subcard_fill = 0x1EFFFFFFu;
    uint32_t secondary_fill = 0xB022262Eu;
    uint32_t secondary_hover = 0xCC303540u;
    uint32_t secondary_active = 0xCC256428u;
    uint32_t secondary_active_hover = 0xE62E7D32u;
    uint32_t secondary_active_border = 0x9966BB6Au;
    uint32_t secondary_active_fg = 0xFFE8F5E9u;
    uint32_t secondary_fg = 0xFFD8DEE9u;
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

// High-contrast radial accent backlight glow (peak center RGBA8) and opposite-polarity
// icon ink for active/locked toggle buttons in Toolbar and WindowControls.
uint32_t ResolveActiveGlowFill(const UiTokens& tok, float opacity) noexcept;
uint32_t ResolveActiveGlowInk(const UiTokens& tok) noexcept;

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
