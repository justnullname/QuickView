#pragma once
#include "qv_core/theme_system.h"
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/ui_layout.h"
#include <cstdint>
#include <string_view>

namespace qv::ui {

enum class SurfaceVariant : uint8_t {
    ClearCapsule  = 0, // Crystal-clear liquid glass: G3 corners, low blur (0.25), clamped bevel refraction
    FrostedPanel  = 1, // 12-16dp frosted panel: high blur (0.85), weak bevel, steady readability
    SolidUtility  = 2, // glass_strength=0, pure translucent dark utility card (F12 HUD)
    MicaHost      = 3, // zero internal blur/fill, lets Win11 system Mica shine through
    SubCard       = 4, // nested subtle container inside FrostedPanel / SolidUtility
    LiquidDroplet = 5  // Interactive hover/active liquid lens droplet (shares SceneTex, C3 smin fusion)
};

struct UiTokens {
    float            dpi_scale = 1.0f;
    bool             is_dark = true;
    bool             glass_enabled = true;
    bool             is_cjk_locale = false;
    std::string_view locale_bcp47 = "en-us";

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
    uint32_t capsule_tint = 0x42202228u;
    uint32_t frosted_tint = 0xAD1E2026u; // ~68% tint
    uint32_t solid_utility_fill = 0xCC101216u;
    uint32_t subcard_fill = 0x22FFFFFFu;
    uint32_t secondary_fill = 0xB022262Eu;
    uint32_t secondary_hover = 0xCC303540u;
    uint32_t secondary_active = 0xCC256428u;
    uint32_t secondary_active_hover = 0xE62E7D32u;
    uint32_t secondary_active_border = 0x9966BB6Au;
    uint32_t secondary_active_fg = 0xFFE8F5E9u;
    uint32_t secondary_fg = 0xFFD8DEE9u;
    float    specular_alpha = 0.22f;
    float    noise_alpha = 0.012f;

    qv::rhi::SdfPrimitive BuildSurfacePrimitive(
        SurfaceVariant variant,
        const Rect& rect_px,
        float corner_radius_px = -1.0f,
        float opacity = 1.0f) const noexcept;
};

// Detects zh-* or ja-* locales for CJK +1dp typography compensation.
bool IsCjkLocale(std::string_view locale_bcp47) noexcept;

// Scales the alpha channel of an 0xAARRGGBB color by [0, 1].
uint32_t ScaleColorAlpha(uint32_t argb8, float alpha_mul) noexcept;

// Resolves complete UiTokens from ThemePalette + DPI + locale + glass setting.
UiTokens ResolveUiTokens(const qv::core::ThemePalette& palette,
                         float dpi_scale,
                         std::string_view locale_bcp47 = "en-us",
                         bool glass_enabled = true,
                         float surface_opacity_scale = 1.0f) noexcept;

} // namespace qv::ui
