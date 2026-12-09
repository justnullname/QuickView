#include "qv_core/theme_system.h"
#include "qv_pal/platform.h"
#include <gtest/gtest.h>

namespace {

TEST(ThemeSystemTests, ContrastClampingEnforcesReadabilityOnDarkAndLightSurfaces) {
    // Extremely dark accent (#080818) on dark surface (#202226) must be lifted to >= 4.5:1
    const uint32_t dark_surface = 0xFF202226u;
    const uint32_t clamped_dark = qv::core::ClampAccentForContrast(0xFF080818u, dark_surface, true, 4.5f);
    EXPECT_GE(qv::core::ComputeContrastRatio(clamped_dark, dark_surface), 4.5f);

    // Extremely bright accent (#F5F5FF) on light surface (#F7F8FA) must be darkened to >= 4.5:1
    const uint32_t light_surface = 0xFFF7F8FAu;
    const uint32_t clamped_light = qv::core::ClampAccentForContrast(0xFFF5F5FFu, light_surface, false, 4.5f);
    EXPECT_GE(qv::core::ComputeContrastRatio(clamped_light, light_surface), 4.5f);

    // Already compliant accent remains unchanged
    const uint32_t good_accent = 0xFF4CC2FFu;
    EXPECT_EQ(qv::core::ClampAccentForContrast(good_accent, dark_surface, true, 4.5f), good_accent);
}

TEST(ThemeSystemTests, ResolveThemePaletteRespectsModeOverrideAndAccentTextContrast) {
    qv::core::SystemThemeSnapshot sys{};
    sys.system_is_dark = false;
    sys.accent_argb8 = 0xFF101010u;

    const auto dark_pal = qv::core::ResolveThemePalette(qv::core::ThemeMode::Dark, sys);
    EXPECT_TRUE(dark_pal.is_dark);
    EXPECT_GE(qv::core::ComputeContrastRatio(dark_pal.accent, dark_pal.surface_bg), 4.5f);
    EXPECT_GE(qv::core::ComputeContrastRatio(dark_pal.accent, dark_pal.accent_text), 4.5f);

    const auto sys_pal = qv::core::ResolveThemePalette(qv::core::ThemeMode::System, sys);
    EXPECT_FALSE(sys_pal.is_dark);
    EXPECT_GE(qv::core::ComputeContrastRatio(sys_pal.accent, sys_pal.surface_bg), 4.5f);
    EXPECT_GE(qv::core::ComputeContrastRatio(sys_pal.accent, sys_pal.accent_text), 4.5f);
}

TEST(ThemeSystemTests, QueryWin32SystemThemeReturnsOpaqueAccent) {
    const auto snap = qv::pal::QueryWin32SystemTheme();
    EXPECT_EQ((snap.accent_argb8 >> 24u) & 0xFFu, 0xFFu);
}

} // namespace
