#include "qv_core/command_bus.h"
#include "qv_core/config_store.h"
#include "qv_pal/platform.h"
#include "qv_rhi/rhi_device.h"
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/toolbar_view.h"
#include "qv_ui/ui_tokens.h"
#include <gtest/gtest.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <thread>
#include <vector>

namespace {

TEST(GlassEngineTests, BuildUiTokensDrivesPresetsScaleRoundedCornersAndCjk) {
    qv::core::AppConfig cfg{};
    qv::core::SystemThemeSnapshot sys{};
    sys.system_is_dark = true;
    sys.accent_argb8 = 0xFF0078D4u;

    // 1) Crystal preset (0) + auto language resolved to zh-cn (+1dp CJK bump) + 125% UI scale preset (5).
    cfg.glass_preset = 0;
    cfg.language_bcp47 = "auto";
    cfg.ui_scale_preset = 5; // 1.25x
    cfg.rounded_corners = true;
    const auto tok_crystal = qv::ui::BuildUiTokens(cfg, sys, 1.0f, "zh-CN");
    EXPECT_TRUE(tok_crystal.is_dark);
    EXPECT_TRUE(tok_crystal.is_cjk_locale);
    EXPECT_EQ(tok_crystal.resolved_language, qv::ui::Language::ZhCn);
    EXPECT_FLOAT_EQ(tok_crystal.font_body_dip, 13.0f);
    EXPECT_NEAR(tok_crystal.dpi_scale, 1.25f, 0.001f);

    const qv::ui::Rect r{10.0f, 10.0f, 200.0f, 40.0f};
    const auto p_crystal = tok_crystal.BuildSurfacePrimitive(qv::ui::SurfaceVariant::ClearCapsule, r);
    const auto p_dock = tok_crystal.BuildSurfacePrimitive(qv::ui::SurfaceVariant::DockedEdgeBar, r);
    EXPECT_FLOAT_EQ(p_dock.corner_radius, 0.0f);
    EXPECT_FLOAT_EQ(p_dock.shadow_alpha, 0.0f);
    EXPECT_GT(p_dock.glass_strength, 0.9f);

    // 2) Frosted preset (1): stronger blur, weaker refraction & dispersion.
    cfg.glass_preset = 1;
    cfg.ui_scale_preset = 0;
    const auto tok_frosted = qv::ui::BuildUiTokens(cfg, sys, 1.0f, "en-US");
    EXPECT_FALSE(tok_frosted.is_cjk_locale);
    EXPECT_FLOAT_EQ(tok_frosted.font_body_dip, 12.0f);
    const auto p_frosted = tok_frosted.BuildSurfacePrimitive(qv::ui::SurfaceVariant::ClearCapsule, r);
    EXPECT_GT(p_frosted.blur_mix, p_crystal.blur_mix);
    EXPECT_LT(p_frosted.refraction_px, p_crystal.refraction_px);
    EXPECT_LT(p_frosted.dispersion_px, p_crystal.dispersion_px);
    EXPECT_GT(tok_frosted.glass_blur_radius_px, tok_crystal.glass_blur_radius_px);

    // 3) Custom preset (2) + rounded_corners=false + custom accent + icon_stroke_weight=Fine.
    cfg.glass_preset = 2;
    cfg.glass_refraction = 0.5f;
    cfg.glass_shadow = 1.6f;
    cfg.rounded_corners = false;
    cfg.accent_mode = 1;
    cfg.theme_custom_accent_r = 0.95f;
    cfg.theme_custom_accent_g = 0.25f;
    cfg.theme_custom_accent_b = 0.35f;
    cfg.theme_icon_stroke_weight = 1;
    const auto tok_custom = qv::ui::BuildUiTokens(cfg, sys, 1.0f, "en-US");
    EXPECT_FLOAT_EQ(tok_custom.radius_lg, 0.0f);
    EXPECT_LT(tok_custom.icon_stroke_weight, 1.0f);
    EXPECT_NE(tok_custom.accent, tok_crystal.accent);
    const auto p_custom = tok_custom.BuildSurfacePrimitive(qv::ui::SurfaceVariant::ClearCapsule, r);
    EXPECT_FLOAT_EQ(p_custom.corner_radius, 0.0f);
    EXPECT_GT(p_custom.shadow_alpha, p_crystal.shadow_alpha);
}

TEST(GlassEngineTests, WarpWhiteBackdropAttenuatesOuterShadowAndHonorsShadowMultiplier) {
    constexpr uint32_t kW = 256u;
    constexpr uint32_t kH = 128u;
    std::vector<uint8_t> white_bg(static_cast<size_t>(kW) * kH * 4u, 255u);
    std::vector<uint8_t> mid_bg(static_cast<size_t>(kW) * kH * 4u, 110u);
    for (size_t i = 3; i < mid_bg.size(); i += 4) mid_bg[i] = 255u;

    qv::core::AppConfig cfg{};
    cfg.glass_enabled = true;
    cfg.glass_preset = 2;
    cfg.glass_shadow = 1.0f;
    qv::core::SystemThemeSnapshot sys{};
    sys.system_is_dark = true;

    const auto tok_1x = qv::ui::BuildUiTokens(cfg, sys, 1.0f, "en-US");
    cfg.glass_shadow = 0.25f;
    const auto tok_low = qv::ui::BuildUiTokens(cfg, sys, 1.0f, "en-US");

    const qv::ui::Rect cap_r{40.0f, 32.0f, 176.0f, 40.0f};
    const auto p_1x = tok_1x.BuildSurfacePrimitive(qv::ui::SurfaceVariant::ClearCapsule, cap_r);
    const auto p_low = tok_low.BuildSurfacePrimitive(qv::ui::SurfaceVariant::ClearCapsule, cap_r);

    std::vector<uint8_t> out_white, out_mid, out_white_low;
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, white_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&p_1x, 1u), 1.0f, true, out_white));
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, mid_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&p_1x, 1u), 1.0f, true, out_mid));
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, white_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&p_low, 1u), 1.0f, true, out_white_low));

    // Measure shadow darkness fraction (1 - out/bg) 5px below the capsule bottom edge (y = 77, x = 128).
    const size_t sh_idx = (77u * kW + 128u) * 4u;
    const float dark_frac_white = (255.0f - static_cast<float>(out_white[sh_idx + 1])) / 255.0f;
    const float dark_frac_mid = (110.0f - static_cast<float>(out_mid[sh_idx + 1])) / 110.0f;
    const float dark_frac_white_low = (255.0f - static_cast<float>(out_white_low[sh_idx + 1])) / 255.0f;

    EXPECT_GT(dark_frac_mid, 0.08f);
    // White backdrop must attenuate outer shadow strength by ~35% compared to dark/mid backdrop.
    EXPECT_LT(dark_frac_white, dark_frac_mid * 0.80f);
    // Lower glass.shadow config multiplier linearly reduces shadow further.
    EXPECT_LT(dark_frac_white_low, dark_frac_white * 0.55f);
}

TEST(GlassEngineTests, WarpGlassDisabledSkipsKawaseBlurAndOutputsPureSolid) {
    constexpr uint32_t kW = 256u;
    constexpr uint32_t kH = 128u;
    // Alternating red/blue stripe backdrop that would leak through any translucency/refraction.
    std::vector<uint8_t> stripe_bg(static_cast<size_t>(kW) * kH * 4u, 255u);
    for (uint32_t y = 0; y < kH; ++y) {
        for (uint32_t x = 0; x < kW; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
            const bool left = (x < kW / 2u);
            stripe_bg[idx + 0] = left ? 240u : 20u;
            stripe_bg[idx + 1] = 30u;
            stripe_bg[idx + 2] = left ? 20u : 240u;
            stripe_bg[idx + 3] = 255u;
        }
    }

    qv::core::AppConfig cfg{};
    cfg.glass_enabled = false;
    qv::core::SystemThemeSnapshot sys{};
    sys.system_is_dark = true;
    const auto tok = qv::ui::BuildUiTokens(cfg, sys, 1.0f, "en-US");
    const qv::ui::Rect cap_r{40.0f, 36.0f, 176.0f, 56.0f};
    const auto prim = tok.BuildSurfacePrimitive(qv::ui::SurfaceVariant::ClearCapsule, cap_r);
    EXPECT_FLOAT_EQ(prim.glass_strength, 0.0f);

    bool blur_ran = true;
    std::vector<uint8_t> out;
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, stripe_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&prim, 1u),
        1.0f, tok.glass_enabled, out, &blur_ran));

    // Kawase Blur pass must be strictly skipped (blur_ms == 0.000ms).
    EXPECT_FALSE(blur_ran);

    // Output interior must be clean solid surface (near-identical across red and blue backdrop halves).
    const size_t left_pt = (64u * kW + 90u) * 4u;
    const size_t right_pt = (64u * kW + 166u) * 4u;
    EXPECT_LT(std::abs(int(out[left_pt + 0]) - int(out[right_pt + 0])), 18);
    EXPECT_LT(std::abs(int(out[left_pt + 2]) - int(out[right_pt + 2])), 18);
}

TEST(GlassEngineTests, WarpSmallControlClampsBevelRefractionPreservingCenter) {
    constexpr uint32_t kW = 160u;
    constexpr uint32_t kH = 96u;
    // Sharp vertical color edge right beside center so unclamped refraction would distort center pixels.
    std::vector<uint8_t> bg(static_cast<size_t>(kW) * kH * 4u, 255u);
    for (uint32_t y = 0; y < kH; ++y) {
        for (uint32_t x = 0; x < kW; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
            const bool top_half = (y < 44u);
            bg[idx + 0] = top_half ? 250u : 20u;
            bg[idx + 1] = top_half ? 20u : 240u;
            bg[idx + 2] = 30u;
            bg[idx + 3] = 255u;
        }
    }

    qv::core::AppConfig cfg{};
    cfg.glass_enabled = true;
    qv::core::SystemThemeSnapshot sys{};
    sys.system_is_dark = true;
    const auto tok = qv::ui::BuildUiTokens(cfg, sys, 1.0f, "en-US");

    // Tiny 18px-tall pill (min_half = 9px); force oversized edge_width=20px & refraction=24px.
    // Shader geometry clamp (edge_width <= min_half * 0.45 = 4.05px) must keep center row distortion-free!
    const qv::ui::Rect tiny_r{30.0f, 39.0f, 100.0f, 18.0f};
    auto p_refr = tok.BuildSurfacePrimitive(qv::ui::SurfaceVariant::ClearCapsule, tiny_r);
    p_refr.edge_width_px = 20.0f;
    p_refr.refraction_px = 24.0f;
    p_refr.noise_alpha = 0.0f;
    p_refr.specular_alpha = 0.0f;

    auto p_flat = p_refr;
    p_flat.refraction_px = 0.0f;

    std::vector<uint8_t> out_refr, out_flat;
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, bg.data(), std::span<const qv::rhi::SdfPrimitive>(&p_refr, 1u), 1.0f, true, out_refr));
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, bg.data(), std::span<const qv::rhi::SdfPrimitive>(&p_flat, 1u), 1.0f, true, out_flat));

    // Center pixels (y = 48, x = 60..100, depth = 9px > 4.05px clamped edge_width): strictly zero refraction distortion!
    int max_center_diff = 0;
    for (uint32_t x = 60u; x < 100u; ++x) {
        const size_t idx = (48u * kW + x) * 4u;
        for (int c = 0; c < 3; ++c) {
            max_center_diff = std::max(max_center_diff, std::abs(int(out_refr[idx + c]) - int(out_flat[idx + c])));
        }
    }
    EXPECT_EQ(max_center_diff, 0);
}

TEST(GlassEngineTests, WarpSplitBlackWhiteBackdropLocalGlobalLumaBlendKeepsBothSidesReadable) {
    constexpr uint32_t kW = 256u;
    constexpr uint32_t kH = 128u;
    // Left half pure black, right half pure white -> container avg = 0.50;
    // 50% container + 50% local LumaGrid gives left ~0.25 and right ~0.75.
    std::vector<uint8_t> split_bg(static_cast<size_t>(kW) * kH * 4u, 255u);
    for (uint32_t y = 0; y < kH; ++y) {
        for (uint32_t x = 0; x < kW; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
            const uint8_t v = (x < kW / 2u) ? 0u : 255u;
            split_bg[idx + 0] = v; split_bg[idx + 1] = v; split_bg[idx + 2] = v; split_bg[idx + 3] = 255u;
        }
    }

    qv::core::AppConfig cfg{};
    cfg.glass_enabled = true;
    qv::core::SystemThemeSnapshot sys{};
    const qv::ui::Rect cap_r{24.0f, 44.0f, 208.0f, 40.0f};

    // Dark theme: right white side must be noticeably smoked (< 205) instead of blinding raw white (~240),
    // while left black side stays rich dark (< 70).
    sys.system_is_dark = true;
    const auto tok_dark = qv::ui::BuildUiTokens(cfg, sys, 1.0f, "en-US");
    const auto p_dark = tok_dark.BuildSurfacePrimitive(qv::ui::SurfaceVariant::ClearCapsule, cap_r);
    std::vector<uint8_t> out_dark;
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, split_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&p_dark, 1u), 1.0f, true, out_dark));
    const size_t left_pt = (64u * kW + 64u) * 4u;
    const size_t right_pt = (64u * kW + 192u) * 4u;
    EXPECT_LT(out_dark[left_pt + 1], 70u);
    EXPECT_LT(out_dark[right_pt + 1], 205u);
    EXPECT_GT(out_dark[right_pt + 1], 115u);

    // Light theme: left black side must be noticeably lifted (> 100) for dark-ink readability,
    // while right white side remains crisp bright (> 225).
    sys.system_is_dark = false;
    cfg.theme_mode = 2u; // Light
    const auto tok_light = qv::ui::BuildUiTokens(cfg, sys, 1.0f, "en-US");
    const auto p_light = tok_light.BuildSurfacePrimitive(qv::ui::SurfaceVariant::ClearCapsule, cap_r);
    std::vector<uint8_t> out_light;
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, split_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&p_light, 1u), 1.0f, true, out_light));
    EXPECT_GT(out_light[left_pt + 1], 100u);
    EXPECT_GT(out_light[right_pt + 1], 225u);
}

TEST(GlassEngineTests, ToolbarLiquidDropletIsPureHoverWithoutToggleFighting) {
    class CountingBatcher final : public qv::rhi::ISdfUiBatcher {
    public:
        void SetGlassBlurEnabled(bool, float) noexcept override {}
        void SetDpiScale(float) noexcept override {}
        void PushPrimitive(const qv::rhi::SdfPrimitive& p) override { prims.push_back(p); }
        void PushGlyphQuad(const qv::rhi::GlyphQuad&) override {}
        void PushTextRun(std::string_view, float, float, float, float, uint32_t, std::string_view, bool) override {}
        bool RegisterVectorIcon(const qv::rhi::IconPathDesc&) override { return true; }
        bool PushVectorIcon(std::string_view, float, float, float, uint32_t) override { return true; }
        uint32_t ActiveGlassCount() const noexcept override { return 0; }
        uint32_t ActivePrimitiveCount() const noexcept override { return static_cast<uint32_t>(prims.size()); }
        uint32_t ActiveGlyphCount() const noexcept override { return 0; }
        void FlushUiPasses(void*) override {}
        std::vector<qv::rhi::SdfPrimitive> prims;
    };

    auto cmd_bus = qv::core::CreateCommandBus();
    qv::core::CommandDesc d1{};
    d1.id = 1u; d1.key = "view.zoom_100"; d1.required_mask = qv::core::WHEN_NONE;
    d1.query_badge = [](void*, uint32_t) { return qv::core::CommandBadge{0u, false, true}; };
    (void)cmd_bus->RegisterCommand(d1);

    qv::ui::ToolbarView tb;
    qv::ui::ToolbarRuntimeState st{};
    st.pinned = true; // Both Pin AND 1:1 are checked simultaneously!
    st.ui_animations_enabled = false;
    tb.ForceShowNow();

    qv::core::AppConfig cfg{};
    cfg.glass_enabled = true;
    qv::core::SystemThemeSnapshot sys{};
    const auto tok = qv::ui::BuildUiTokens(cfg, sys, 1.0f, "en-US");

    // 1) Idle (no hover): 1 main ClearCapsule + resting lightweight plinths for each active toggle (0 LiquidDroplets).
    CountingBatcher b_idle;
    (void)tb.Update(100u, 1280.0f, 800.0f, 1.0f, st, cmd_bus.get());
    tb.Emit(b_idle, tok, 1280.0f, 800.0f, st, cmd_bus.get());
    ASSERT_GE(b_idle.prims.size(), 3u);
    EXPECT_GT(b_idle.prims[0].glass_strength, 0.5f); // Main ClearCapsule
    for (size_t i = 1; i < b_idle.prims.size(); ++i) {
        EXPECT_FLOAT_EQ(b_idle.prims[i].glass_strength, 0.0f); // Radial accent backlight glow: zero glass-on-glass
        EXPECT_FLOAT_EQ(b_idle.prims[i].smin_k, -3.0f);
        EXPECT_FLOAT_EQ(b_idle.prims[i].border_width, 0.0f);
        EXPECT_GT(b_idle.prims[i].fill_rgba8 >> 24u, 0u);
    }

    // 2) Hover over a button adjacent to an active toggle: emits 1 pure-hover LiquidDroplet fused via C3 smin.
    qv::ui::Rect cap{}, scrub{}, pill{}, speed{};
    std::vector<qv::ui::ToolbarResolvedSlot> slots;
    ASSERT_TRUE(tb.ComputeLayout(1280.0f, 800.0f, 1.0f, st, cmd_bus.get(), cap, scrub, pill, speed, slots));
    ASSERT_FALSE(slots.empty());
    size_t hover_idx = 0u;
    for (size_t i = 0; i < slots.size(); ++i) {
        if (!slots[i].checked &&
            ((i > 0 && slots[i - 1].checked) || (i + 1 < slots.size() && slots[i + 1].checked))) {
            hover_idx = i;
            break;
        }
    }
    (void)tb.OnPointerMove(slots[hover_idx].rect_px.CenterX(), slots[hover_idx].rect_px.CenterY(),
                           116u, 1280.0f, 800.0f, 1.0f, st, cmd_bus.get());
    CountingBatcher b_hover;
    tb.Emit(b_hover, tok, 1280.0f, 800.0f, st, cmd_bus.get());
    ASSERT_EQ(b_hover.prims.size(), b_idle.prims.size() + 1u);
    const auto& droplet = b_hover.prims.back();
    EXPECT_GT(droplet.glass_strength, 0.5f);
    EXPECT_GT(droplet.smin_k, 1.0f);
    EXPECT_GT(droplet.partner_rect[2], 10.0f);

    // 3) Windows AccentPalette neon slot picking + integer RGB neonization resilience:
    //    real muted navy palette (#1A3A5B + slots), bright yellow (#FFB900), and gray (#4C4A48).
    auto check_auto_accent = [&](uint32_t raw_argb, bool is_dark, bool with_palette) {
        qv::core::SystemThemeSnapshot s_auto{};
        s_auto.system_is_dark = is_dark;
        s_auto.accent_argb8 = raw_argb;
        if (with_palette) {
            s_auto.accent_palette[0] = 0xFFCDE6EDu;
            s_auto.accent_palette[1] = 0xFFACC5D5u;
            s_auto.accent_palette[2] = 0xFF718CABu;
            s_auto.accent_palette[3] = 0xFF5B769Bu;
            s_auto.accent_palette[4] = 0xFF475C81u;
            s_auto.accent_palette[5] = 0xFF2E3C60u;
            s_auto.accent_palette[6] = 0xFF10173Au;
        }
        const auto t_auto = qv::ui::BuildUiTokens(cfg, s_auto, 1.0f, "en-US");
        if (with_palette) {
            EXPECT_EQ(t_auto.raw_accent, 0xFF5B769Bu);
        }
        const uint32_t gf = qv::ui::ResolveActiveGlowFill(t_auto, 1.0f);
        const uint32_t gi = qv::ui::ResolveActiveGlowInk(t_auto);
        const float a = static_cast<float>((gf >> 24u) & 0xFFu) / 255.0f;
        EXPECT_GE(a, 0.85f);
        const uint32_t gr = (gf >> 16u) & 0xFFu, gg = (gf >> 8u) & 0xFFu, gb = gf & 0xFFu;
        EXPECT_GE((std::max)(gr, (std::max)(gg, gb)), 80u);
        const float lg = qv::core::ComputeRelativeLuminance(gf);
        const float li = qv::core::ComputeRelativeLuminance(gi);
        const float cr = ((std::max)(lg, li) + 0.05f) / ((std::min)(lg, li) + 0.05f);
        EXPECT_GE(cr, 4.5f);
    };
    check_auto_accent(0xFF1A3A5Bu, true,  true);
    check_auto_accent(0xFF1A3A5Bu, false, true);
    check_auto_accent(0xFFFFB900u, true,  false);
    check_auto_accent(0xFFFFB900u, false, false);
    check_auto_accent(0xFF4C4A48u, true,  false);
    check_auto_accent(0xFF4C4A48u, false, false);
}

TEST(GlassEngineTests, WarpHorizontalTopEdgeRefractsVerticalWhiteLineLaterallyWhileCenterStaysFlat) {
    constexpr uint32_t kW = 256u;
    constexpr uint32_t kH = 128u;
    // Pure dark backdrop with a crisp 2px vertical white line at x = 80..81 crossing the capsule's top straight edge.
    std::vector<uint8_t> bg(static_cast<size_t>(kW) * kH * 4u, 0u);
    for (uint32_t y = 0; y < kH; ++y) {
        for (uint32_t x = 0; x < kW; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
            const uint8_t v = (x == 80u || x == 81u) ? 255u : 10u;
            bg[idx + 0] = v; bg[idx + 1] = v; bg[idx + 2] = v; bg[idx + 3] = 255u;
        }
    }

    qv::core::AppConfig cfg{};
    cfg.glass_enabled = true;
    qv::core::SystemThemeSnapshot sys{};
    sys.system_is_dark = true;
    const auto tok = qv::ui::BuildUiTokens(cfg, sys, 1.0f, "en-US");

    // Wide ClearCapsule (x=28..228, y=40..88, h=48 -> half_size=(100,24), edge_w ~ 10px).
    // At x = 80 (left of center x=128), top horizontal straight edge is at y = 40..48; center flat zone is at y = 64.
    const qv::ui::Rect cap_r{28.0f, 40.0f, 200.0f, 48.0f};
    auto p_refr = tok.BuildSurfacePrimitive(qv::ui::SurfaceVariant::ClearCapsule, cap_r);
    p_refr.blur_mix = 0.0f;
    p_refr.specular_alpha = 0.0f;
    p_refr.noise_alpha = 0.0f;
    p_refr.dispersion_px = 0.0f;

    auto p_flat = p_refr;
    p_flat.refraction_px = 0.0f;

    std::vector<uint8_t> out_refr, out_flat;
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, bg.data(), std::span<const qv::rhi::SdfPrimitive>(&p_refr, 1u), 1.0f, true, out_refr));
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, bg.data(), std::span<const qv::rhi::SdfPrimitive>(&p_flat, 1u), 1.0f, true, out_flat));

    auto find_peak_x = [&](const std::vector<uint8_t>& img, uint32_t y) -> int {
        int best_x = -1;
        int best_v = -1;
        for (uint32_t x = 64u; x <= 96u; ++x) {
            const int v = int(img[(static_cast<size_t>(y) * kW + x) * 4u + 1]);
            if (v > best_v) { best_v = v; best_x = static_cast<int>(x); }
        }
        return best_x;
    };

    // 1) In the top horizontal straight bevel band (y = 43, depth = 3px < edge_w), the vertical white line MUST shift laterally!
    const int rim_peak_flat = find_peak_x(out_flat, 43u);
    const int rim_peak_refr = find_peak_x(out_refr, 43u);
    EXPECT_GE(std::abs(rim_peak_refr - rim_peak_flat), 2);

    // 2) In the center flat zone (y = 64, depth = 24px > edge_w, t == 0), the line MUST remain unshifted (0 distortion)!
    const int ctr_peak_flat = find_peak_x(out_flat, 64u);
    const int ctr_peak_refr = find_peak_x(out_refr, 64u);
    EXPECT_EQ(ctr_peak_refr, ctr_peak_flat);
}

TEST(GlassEngineTests, WarpSameEpochNewPanelPromotesAndRendersLiveBackdropThenReuses) {
    constexpr uint32_t kW = 512u;
    constexpr uint32_t kH = 320u;
    // Top half dark blue, bottom half vivid bright green so any stale/black backdrop behind the
    // newly revealed bottom toolbar is immediately distinguishable from the live green canvas.
    std::vector<uint8_t> bg(static_cast<size_t>(kW) * kH * 4u, 255u);
    for (uint32_t y = 0; y < kH; ++y) {
        for (uint32_t x = 0; x < kW; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
            const bool bottom = (y >= kH / 2u);
            bg[idx + 0] = bottom ? 30u : 20u;
            bg[idx + 1] = bottom ? 220u : 40u;
            bg[idx + 2] = bottom ? 60u : 140u;
            bg[idx + 3] = 255u;
        }
    }

    qv::core::AppConfig cfg{};
    cfg.glass_enabled = true;
    cfg.glass_preset = 1; // Frosted (high blur_mix)
    qv::core::SystemThemeSnapshot sys{};
    sys.system_is_dark = true;
    const auto tok = qv::ui::BuildUiTokens(cfg, sys, 1.0f, "en-US");

    // Frame 1: only a small Zoom OSD pill at top-right (uses ROI fast path).
    auto p_osd = tok.BuildSurfacePrimitive(qv::ui::SurfaceVariant::ClearCapsule, qv::ui::Rect{396.0f, 16.0f, 96.0f, 32.0f});
    p_osd.noise_alpha = 0.0f;
    p_osd.specular_alpha = 0.0f;

    // Frame 2 & 3: reveal bottom toolbar well outside the Zoom OSD ROI on the SAME canvas_epoch.
    auto p_toolbar = tok.BuildSurfacePrimitive(qv::ui::SurfaceVariant::ClearCapsule, qv::ui::Rect{96.0f, 240.0f, 320.0f, 48.0f});
    p_toolbar.noise_alpha = 0.0f;
    p_toolbar.specular_alpha = 0.0f;
    p_toolbar.blur_mix = 1.0f;

    const qv::rhi::SdfPrimitive frame1_prims[] = {p_osd};
    const qv::rhi::SdfPrimitive frame2_prims[] = {p_osd, p_toolbar};
    const qv::rhi::WarpSdfUiFrameSpec seq[] = {
        {bg.data(), frame1_prims, 10u, 1.0f, true, 18.0f},
        {bg.data(), frame2_prims, 10u, 1.0f, true, 18.0f},
        {bg.data(), frame2_prims, 10u, 1.0f, true, 18.0f},
    };

    std::vector<qv::rhi::WarpSdfUiFrameResult> res;
    ASSERT_TRUE(qv::rhi::RenderSdfUiSequenceOffscreenWarpForTesting(kW, kH, seq, res));
    ASSERT_EQ(res.size(), 3u);

    // Frame 1: initial ROI blur runs.
    EXPECT_TRUE(res[0].blur_ran);
    EXPECT_FALSE(res[0].blur_reused);

    // Frame 2: new toolbar falls outside OSD ROI -> promotes and reruns blur on same epoch.
    EXPECT_TRUE(res[1].blur_ran);
    EXPECT_FALSE(res[1].blur_reused);
    const size_t tb_center = (264u * kW + 256u) * 4u;
    EXPECT_GT(res[1].rgba8[tb_center + 1], 110u); // Live bright green backdrop, not black/stale!
    EXPECT_GT(int(res[1].rgba8[tb_center + 1]), int(res[1].rgba8[tb_center + 0]) + 40);

    // Frame 3: unchanged glass rects on same epoch -> reuses snapshot with 0 GPU blur cost.
    EXPECT_FALSE(res[2].blur_ran);
    EXPECT_TRUE(res[2].blur_reused);
}

TEST(GlassEngineTests, WarpHighRadiusFrostedGlassHasZeroStaleBorderBleed) {
    constexpr uint32_t kW = 640u;
    constexpr uint32_t kH = 480u;

    // Frame 1 seeds scene_tex_ with bright magenta across the entire viewport.
    std::vector<uint8_t> magenta_bg(static_cast<size_t>(kW) * kH * 4u, 255u);
    for (size_t i = 0; i < magenta_bg.size(); i += 4u) {
        magenta_bg[i + 0] = 255u;
        magenta_bg[i + 1] = 0u;
        magenta_bg[i + 2] = 255u;
        magenta_bg[i + 3] = 255u;
    }

    // Frame 2 switches canvas_epoch to a pure green backdrop; ROI copy leaves stale magenta
    // in scene_tex_ outside the ROI box. High-radius blur (48px @ 1.5x DPI -> k_scale = 2.2)
    // must keep mip scissors strictly inside copied texels with zero magenta bleed.
    std::vector<uint8_t> green_bg(static_cast<size_t>(kW) * kH * 4u, 255u);
    for (size_t i = 0; i < green_bg.size(); i += 4u) {
        green_bg[i + 0] = 16u;
        green_bg[i + 1] = 210u;
        green_bg[i + 2] = 24u;
        green_bg[i + 3] = 255u;
    }

    qv::core::AppConfig cfg{};
    cfg.glass_enabled = true;
    cfg.glass_preset = 1; // Frosted
    qv::core::SystemThemeSnapshot sys{};
    sys.system_is_dark = true;
    const auto tok = qv::ui::BuildUiTokens(cfg, sys, 1.5f, "en-US");

    // Full-screen glass primitive on Frame 1 forces full-viewport copy of magenta into scene_tex_.
    auto p_full = tok.BuildSurfacePrimitive(qv::ui::SurfaceVariant::ClearCapsule, qv::ui::Rect{0.0f, 0.0f, float(kW), float(kH)});
    // Small centered glass capsule on Frame 2 takes the ROI-scissored path (< 35% of viewport).
    auto p_small = tok.BuildSurfacePrimitive(qv::ui::SurfaceVariant::ClearCapsule, qv::ui::Rect{270.0f, 216.0f, 100.0f, 48.0f});
    p_small.blur_mix = 1.0f;
    p_small.noise_alpha = 0.0f;
    p_small.specular_alpha = 0.0f;
    p_small.refraction_px = 0.0f;
    p_small.dispersion_px = 0.0f;
    p_small.border_width = 0.0f;

    const qv::rhi::SdfPrimitive f1_prims[] = {p_full};
    const qv::rhi::SdfPrimitive f2_prims[] = {p_small};
    const qv::rhi::WarpSdfUiFrameSpec seq[] = {
        {magenta_bg.data(), f1_prims, 1u, 1.5f, true, 48.0f},
        {green_bg.data(),   f2_prims, 2u, 1.5f, true, 48.0f},
    };

    std::vector<qv::rhi::WarpSdfUiFrameResult> res;
    ASSERT_TRUE(qv::rhi::RenderSdfUiSequenceOffscreenWarpForTesting(kW, kH, seq, res));
    ASSERT_EQ(res.size(), 2u);
    EXPECT_TRUE(res[1].blur_ran);

    // Check interior pixels across the entire capsule (including near its left/right/top/bottom edges):
    // zero stale magenta bleed means R and B stay low and G stays strongly dominant everywhere.
    uint8_t max_r = 0u;
    uint8_t max_b = 0u;
    uint8_t min_g = 255u;
    for (uint32_t y = 222u; y <= 258u; ++y) {
        for (uint32_t x = 280u; x <= 360u; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
            max_r = std::max(max_r, res[1].rgba8[idx + 0]);
            min_g = std::min(min_g, res[1].rgba8[idx + 1]);
            max_b = std::max(max_b, res[1].rgba8[idx + 2]);
        }
    }
    EXPECT_LT(max_r, 55u);
    EXPECT_LT(max_b, 65u);
    EXPECT_GT(min_g, 110u);
}

TEST(GlassEngineTests, WarpBlurRadiusChangeOnSameEpochInvalidatesAndReruns) {
    constexpr uint32_t kW = 256u;
    constexpr uint32_t kH = 160u;
    std::vector<uint8_t> bg(static_cast<size_t>(kW) * kH * 4u, 128u);
    for (size_t i = 3; i < bg.size(); i += 4u) bg[i] = 255u;

    qv::core::AppConfig cfg{};
    cfg.glass_enabled = true;
    qv::core::SystemThemeSnapshot sys{};
    sys.system_is_dark = true;
    const auto tok = qv::ui::BuildUiTokens(cfg, sys, 1.0f, "en-US");
    const auto prim = tok.BuildSurfacePrimitive(qv::ui::SurfaceVariant::ClearCapsule, qv::ui::Rect{64.0f, 56.0f, 128.0f, 48.0f});

    const qv::rhi::SdfPrimitive prims[] = {prim};
    const qv::rhi::WarpSdfUiFrameSpec seq[] = {
        {bg.data(), prims, 5u, 1.0f, true, 10.0f},
        {bg.data(), prims, 5u, 1.0f, true, 10.0f},
        {bg.data(), prims, 5u, 1.0f, true, 36.0f},
        {bg.data(), prims, 5u, 1.0f, true, 36.0f},
    };

    std::vector<qv::rhi::WarpSdfUiFrameResult> res;
    ASSERT_TRUE(qv::rhi::RenderSdfUiSequenceOffscreenWarpForTesting(kW, kH, seq, res));
    ASSERT_EQ(res.size(), 4u);

    EXPECT_TRUE(res[0].blur_ran);
    EXPECT_FALSE(res[0].blur_reused);

    EXPECT_FALSE(res[1].blur_ran);
    EXPECT_TRUE(res[1].blur_reused);

    // Changing blur_radius_px_ on the same canvas_epoch must invalidate and rerun Kawase pass.
    EXPECT_TRUE(res[2].blur_ran);
    EXPECT_FALSE(res[2].blur_reused);

    EXPECT_FALSE(res[3].blur_ran);
    EXPECT_TRUE(res[3].blur_reused);
}

TEST(GlassEngineTests, UiScalePresetsOverrideDpiSupport400AutoAndMatchInputHitboxes) {
    static constexpr float kExpected[12] = {
        2.00f, 0.75f, 0.90f, 1.00f, 1.10f, 1.25f, 1.50f, 1.75f, 2.00f, 2.25f, 2.50f, 3.00f
    };
    qv::core::AppConfig cfg{};
    qv::core::SystemThemeSnapshot sys{};
    for (int32_t preset = 0; preset <= 11; ++preset) {
        cfg.ui_scale_preset = preset;
        EXPECT_FLOAT_EQ(qv::ui::ResolveEffectiveUiScale(2.0f, preset), kExpected[preset]);
        const auto tok = qv::ui::BuildUiTokens(cfg, sys, 2.0f, "en-US");
        EXPECT_FLOAT_EQ(tok.raw_dpi_scale, 2.0f);
        EXPECT_FLOAT_EQ(tok.dpi_scale, kExpected[preset]);
    }
    // Auto (0) supports up to 400% OS DPI and clamps outside [0.75, 4.0].
    cfg.ui_scale_preset = 0;
    EXPECT_FLOAT_EQ(qv::ui::BuildUiTokens(cfg, sys, 4.0f, "en-US").dpi_scale, 4.0f);
    EXPECT_FLOAT_EQ(qv::ui::BuildUiTokens(cfg, sys, 5.0f, "en-US").dpi_scale, 4.0f);
    EXPECT_FLOAT_EQ(qv::ui::BuildUiTokens(cfg, sys, 0.5f, "en-US").dpi_scale, 0.75f);

    // Input-vs-render scale parity: preset 3 (100%) on 200% OS DPI must hit rendered button center.
    cfg.ui_scale_preset = 3;
    const auto tok_100 = qv::ui::BuildUiTokens(cfg, sys, 2.0f, "en-US");
    qv::ui::ToolbarView tb;
    qv::ui::ToolbarRuntimeState st{};
    st.pinned = true;
    st.ui_animations_enabled = false;
    tb.ForceShowNow();
    qv::ui::Rect cap{}, scrub{}, pill{}, speed{};
    std::vector<qv::ui::ToolbarResolvedSlot> slots;
    ASSERT_TRUE(tb.ComputeLayout(1920.0f, 1080.0f, tok_100.dpi_scale, st, nullptr, cap, scrub, pill, speed, slots));
    ASSERT_FALSE(slots.empty());
    (void)tb.Update(100u, 1920.0f, 1080.0f, tok_100.dpi_scale, st, nullptr);
    const auto hit = tb.OnPointerMove(slots[0].rect_px.CenterX(), slots[0].rect_px.CenterY(),
                                      116u, 1920.0f, 1080.0f, tok_100.dpi_scale, st, nullptr);
    EXPECT_TRUE(hit.consumed);
    // 400% Auto layout scales past 300% without clamping to 3.0f.
    qv::ui::Rect cap3{}, cap4{};
    ASSERT_TRUE(tb.ComputeLayout(3840.0f, 2160.0f, 3.0f, st, nullptr, cap3, scrub, pill, speed, slots));
    ASSERT_TRUE(tb.ComputeLayout(3840.0f, 2160.0f, 4.0f, st, nullptr, cap4, scrub, pill, speed, slots));
    EXPECT_GT(cap4.h, cap3.h * 1.25f);
}

TEST(GlassEngineTests, WarpAmbientCloudMeltsHighContrastPreservesColorAndHandlesExtremes) {
    constexpr uint32_t kW = 512u;
    constexpr uint32_t kH = 256u;

    // 1) Busy high-contrast colorful checkerboard (vivid cyan / sunset orange).
    std::vector<uint8_t> busy_bg(static_cast<size_t>(kW) * kH * 4u, 255u);
    for (uint32_t y = 0; y < kH; ++y) {
        for (uint32_t x = 0; x < kW; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
            const bool alt = (((x / 8u) + (y / 8u)) & 1u) != 0u;
            busy_bg[idx + 0] = alt ? 250u : 20u;
            busy_bg[idx + 1] = alt ? 110u : 210u;
            busy_bg[idx + 2] = alt ? 35u : 245u;
            busy_bg[idx + 3] = 255u;
        }
    }
    // 2) Pure white, pure black, and transparent (A=0) backdrops.
    std::vector<uint8_t> white_bg(static_cast<size_t>(kW) * kH * 4u, 255u);
    std::vector<uint8_t> black_bg(static_cast<size_t>(kW) * kH * 4u, 0u);
    for (size_t i = 3u; i < black_bg.size(); i += 4u) black_bg[i] = 255u;
    std::vector<uint8_t> trans_bg(static_cast<size_t>(kW) * kH * 4u, 0u);

    qv::core::AppConfig cfg{};
    cfg.glass_enabled = true;
    cfg.glass_preset = 0; // Crystal -> AmbientCloud blur_mix = 1.92
    qv::core::SystemThemeSnapshot sys{};
    sys.system_is_dark = true;
    const auto tok = qv::ui::BuildUiTokens(cfg, sys, 1.0f, "en-US");
    auto p_cloud = tok.BuildSurfacePrimitive(
        qv::ui::SurfaceVariant::AmbientCloud, qv::ui::Rect{0.0f, 0.0f, float(kW), float(kH)}, 0.0f, 1.0f);
    EXPECT_GT(p_cloud.blur_mix, 1.5f);
    EXPECT_LE(p_cloud.blur_mix, 2.0f);
    p_cloud.noise_alpha = 0.0f;
    p_cloud.specular_alpha = 0.0f;

    std::vector<uint8_t> out_busy, out_white, out_black, out_trans;
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, busy_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&p_cloud, 1u), 1.0f, true, out_busy));
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, white_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&p_cloud, 1u), 1.0f, true, out_white));
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, black_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&p_cloud, 1u), 1.0f, true, out_black));
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, trans_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&p_cloud, 1u), 1.0f, true, out_trans));

    // (a) Melted variance drops sharply relative to source checkerboard.
    auto compute_luma_var = [&](const std::vector<uint8_t>& img) -> double {
        double sum = 0.0, sum2 = 0.0;
        size_t n = 0u;
        for (uint32_t y = 80u; y < 176u; ++y) {
            for (uint32_t x = 160u; x < 352u; ++x) {
                const size_t i = (static_cast<size_t>(y) * kW + x) * 4u;
                const double l = (0.2126 * img[i] + 0.7152 * img[i + 1] + 0.0722 * img[i + 2]) / 255.0;
                sum += l; sum2 += l * l; ++n;
            }
        }
        const double mean = sum / static_cast<double>(n);
        return std::max(0.0, sum2 / static_cast<double>(n) - mean * mean);
    };
    const double src_var = compute_luma_var(busy_bg);
    const double dst_var = compute_luma_var(out_busy);
    EXPECT_LT(dst_var, src_var * 0.15);

    // (b) Color presence / warmth preserved (not crushed to gray mud or dead black).
    const size_t mid_i = (128u * kW + 256u) * 4u;
    const float mid_luma = (0.2126f * out_busy[mid_i] + 0.7152f * out_busy[mid_i + 1] + 0.0722f * out_busy[mid_i + 2]) / 255.0f;
    EXPECT_GT(mid_luma, 0.18f);
    EXPECT_LT(mid_luma, 0.58f);

    // (c) Pure white backdrop compresses smoothly to readable luminous dark-glass band (no blinding white).
    const float w_luma = (0.2126f * out_white[mid_i] + 0.7152f * out_white[mid_i + 1] + 0.0722f * out_white[mid_i + 2]) / 255.0f;
    EXPECT_GT(w_luma, 0.22f);
    EXPECT_LT(w_luma, 0.52f);

    // (d) Pure black backdrop lifts subtly into velvety dark glass (not dead 0).
    EXPECT_GT(out_black[mid_i + 2], out_black[mid_i + 0]); // cool blue-slate velvet lift
    EXPECT_GE(out_black[mid_i + 2], 12u);

    // (e) Transparent backdrop (A=0) stays translucent (does NOT become opaque black).
    EXPECT_LT(out_trans[mid_i + 3], 128u);
}

TEST(GlassEngineTests, WarpAmbientCloudSameEpochPromotionFromCapsuleThenSteadyReuse) {
    constexpr uint32_t kW = 512u;
    constexpr uint32_t kH = 256u;
    std::vector<uint8_t> vivid_bg(static_cast<size_t>(kW) * kH * 4u, 255u);
    for (uint32_t y = 0; y < kH; ++y) {
        for (uint32_t x = 0; x < kW; ++x) {
            const size_t i = (static_cast<size_t>(y) * kW + x) * 4u;
            vivid_bg[i + 0] = static_cast<uint8_t>((x * 255u) / kW);
            vivid_bg[i + 1] = 180u;
            vivid_bg[i + 2] = static_cast<uint8_t>(255u - (x * 255u) / kW);
            vivid_bg[i + 3] = 255u;
        }
    }

    qv::core::AppConfig cfg{};
    cfg.glass_enabled = true;
    qv::core::SystemThemeSnapshot sys{};
    sys.system_is_dark = true;
    const auto tok = qv::ui::BuildUiTokens(cfg, sys, 1.0f, "en-US");

    auto p_cap = tok.BuildSurfacePrimitive(qv::ui::SurfaceVariant::ClearCapsule, qv::ui::Rect{200.0f, 16.0f, 112.0f, 32.0f});
    auto p_cloud = tok.BuildSurfacePrimitive(qv::ui::SurfaceVariant::AmbientCloud, qv::ui::Rect{0.0f, 0.0f, float(kW), float(kH)}, 0.0f, 1.0f);
    p_cloud.noise_alpha = 0.0f;
    p_cloud.specular_alpha = 0.0f;

    const qv::rhi::SdfPrimitive f1[] = {p_cap};
    const qv::rhi::SdfPrimitive f2[] = {p_cloud};
    const qv::rhi::WarpSdfUiFrameSpec seq[] = {
        {vivid_bg.data(), f1, 77u, 1.0f, true, 18.0f},
        {vivid_bg.data(), f2, 77u, 1.0f, true, 18.0f},
        {vivid_bg.data(), f2, 77u, 1.0f, true, 18.0f},
        {vivid_bg.data(), f2, 77u, 1.0f, true, 26.0f},
    };
    std::vector<qv::rhi::WarpSdfUiFrameResult> res;
    ASSERT_TRUE(qv::rhi::RenderSdfUiSequenceOffscreenWarpForTesting(kW, kH, seq, res));
    ASSERT_EQ(res.size(), 4u);
    EXPECT_TRUE(res[0].blur_ran);
    EXPECT_TRUE(res[1].blur_ran);   // Same-epoch promotion populates cloud_levels[0..1]
    EXPECT_FALSE(res[2].blur_ran);  // Steady-state reuses cloud snapshot
    EXPECT_TRUE(res[2].blur_reused);
    EXPECT_TRUE(res[3].blur_ran);   // Blur radius change invalidates cloud snapshot

    // Left vs right of gradient cloud must retain clear chromatic hue separation (not monochrome).
    const size_t left_i = (128u * kW + 64u) * 4u;
    const size_t right_i = (128u * kW + 448u) * 4u;
    EXPECT_GT(int(res[1].rgba8[left_i + 2]), int(res[1].rgba8[left_i + 0]) + 15);
    EXPECT_GT(int(res[1].rgba8[right_i + 0]), int(res[1].rgba8[right_i + 2]) + 15);
}

TEST(GlassEngineTests, PopupWindowPooledLifecycleAndDCompTakeover) {
    auto rhi = qv::rhi::CreateD3D11RhiDevice(nullptr);
    ASSERT_NE(rhi, nullptr);

    qv::pal::PopupCallbacks cb{};
    auto popup = qv::pal::CreateWin32PopupWindow(nullptr, cb);
    ASSERT_NE(popup, nullptr);
    void* hwnd = popup->NativeHandle();
    ASSERT_NE(hwnd, nullptr);

    rhi->BeginAsyncInit(hwnd, true);
    for (int i = 0; i < 200 && !rhi->IsGpuReady(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(rhi->IsGpuReady());

    popup->ConfigureBackdrop(0, true, true, true);
    popup->ShowAtPx(100, 100, 220, 160);
    EXPECT_TRUE(popup->IsVisible());
    rhi->BeginFrame(hwnd, 0x00000000u);
    rhi->EndFrameAndPresent(hwnd, false);
    EXPECT_TRUE(rhi->CommitAtomicTakeover(hwnd));

    popup->Hide();
    EXPECT_FALSE(popup->IsVisible());

    // Warm re-show & reconfigure to Mica (light theme)
    popup->ConfigureBackdrop(1, true, false, true);
    popup->ShowAtPx(120, 120, 240, 180);
    EXPECT_TRUE(popup->IsVisible());
    rhi->BeginFrame(hwnd, 0x00000000u);
    rhi->EndFrameAndPresent(hwnd, false);

    rhi->OnWindowDestroyed(hwnd);
    popup.reset();
}

TEST(GlassEngineTests, WarpAnalyticRadialWedgeAndLineSegmentRenderCrisply) {
    constexpr uint32_t kW = 256u;
    constexpr uint32_t kH = 256u;
    std::vector<uint8_t> bg(static_cast<size_t>(kW) * kH * 4u, 0u);
    for (size_t i = 0; i < bg.size(); i += 4u) {
        bg[i + 0u] = 16u;  // R (RGBA8)
        bg[i + 1u] = 18u;  // G
        bg[i + 2u] = 22u;  // B
        bg[i + 3u] = 255u; // A
    }

    // 1. Analytic radial ring-sector wedge (smin_k = -1.0f) centered at (128, 128), +X sector.
    qv::rhi::SdfPrimitive wedge{};
    wedge.rect[0] = 28.0f;
    wedge.rect[1] = 28.0f;
    wedge.rect[2] = 200.0f;
    wedge.rect[3] = 200.0f;
    wedge.corner_radius = 100.0f;
    wedge.squircle_n = 2.0f;
    wedge.glass_strength = 0.0f;
    wedge.smin_k = -1.0f;
    wedge.partner_corner_radius = 28.0f;
    wedge.partner_rect[0] = 0.0f;                  // center angle (+X)
    wedge.partner_rect[1] = 0.78539816f;           // half angle (pi/4)
    wedge.partner_rect[2] = 3.0f;                  // outer rim arc thickness (px)
    wedge.partner_rect[3] = 0.02f;                 // angular inset (rad)
    wedge.fill_rgba8 = 0x552288FFu;                // translucent blue fill
    wedge.border_rgba8 = 0xFF2288FFu;              // solid blue outer rim arc

    std::vector<uint8_t> out_w;
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, bg.data(), std::span<const qv::rhi::SdfPrimitive>(&wedge, 1u), 1.0f, false, out_w));

    auto px = [&](const std::vector<uint8_t>& buf, uint32_t x, uint32_t y, uint32_t c) -> int {
        return static_cast<int>(buf[(static_cast<size_t>(y) * kW + x) * 4u + c]);
    };
    const int bg_b = px(bg, 128u, 128u, 2u);
    const int interior_b = px(out_w, 128u + 64u, 128u, 2u);
    const int rim_b = px(out_w, 128u + 98u, 128u, 2u);
    const int opposite_b = px(out_w, 128u - 64u, 128u, 2u);
    const int hole_b = px(out_w, 128u, 128u, 2u);
    EXPECT_GT(interior_b, bg_b + 35);
    EXPECT_GT(rim_b, interior_b + 40);
    EXPECT_EQ(opposite_b, bg_b);
    EXPECT_EQ(hole_b, bg_b);

    // 2. Analytic anti-aliased line segment (smin_k = -2.0f) from (40, 40) to (216, 216).
    qv::rhi::SdfPrimitive seg{};
    seg.rect[0] = 40.0f;
    seg.rect[1] = 40.0f;
    seg.rect[2] = 176.0f;
    seg.rect[3] = 176.0f;
    seg.squircle_n = 2.0f;
    seg.border_width = 2.0f;
    seg.glass_strength = 0.0f;
    seg.smin_k = -2.0f;
    seg.partner_rect[0] = 40.0f;
    seg.partner_rect[1] = 40.0f;
    seg.partner_rect[2] = 216.0f;
    seg.partner_rect[3] = 216.0f;
    seg.fill_rgba8 = 0xFFFF6622u; // solid orange (R=0xFF, G=0x66, B=0x22)

    std::vector<uint8_t> out_s;
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, bg.data(), std::span<const qv::rhi::SdfPrimitive>(&seg, 1u), 1.0f, false, out_s));

    const int bg_r = px(bg, 128u, 128u, 0u);
    EXPECT_GT(px(out_s, 128u, 128u, 0u), 220);
    EXPECT_EQ(px(out_s, 128u, 60u, 0u), bg_r);
}

TEST(GlassEngineTests, WarpCurvedArcBorderMatchesStraightEdgeLuminance) {
    constexpr uint32_t kW = 256u;
    constexpr uint32_t kH = 96u;
    std::vector<uint8_t> bg(static_cast<size_t>(kW) * kH * 4u, 0u);
    for (size_t i = 0; i < bg.size(); i += 4u) {
        bg[i + 0u] = 24u; bg[i + 1u] = 26u; bg[i + 2u] = 32u; bg[i + 3u] = 255u;
    }

    qv::rhi::SdfPrimitive pill{};
    pill.rect[0] = 28.0f; pill.rect[1] = 24.0f; pill.rect[2] = 200.0f; pill.rect[3] = 48.0f;
    pill.corner_radius = 24.0f;
    pill.squircle_n = 2.0f;
    pill.fill_rgba8 = 0x2E000000u;
    pill.border_rgba8 = 0xFFFF8000u; // bright orange 1.5px border
    pill.border_width = 1.5f;
    pill.glass_strength = 0.0f;

    std::vector<uint8_t> out;
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, bg.data(), std::span<const qv::rhi::SdfPrimitive>(&pill, 1u), 1.0f, false, out));

    auto luma_at = [&](uint32_t x, uint32_t y) -> float {
        const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
        return 0.2126f * out[idx + 0u] + 0.7152f * out[idx + 1u] + 0.0722f * out[idx + 2u];
    };
    float top_max = 0.0f, left_max = 0.0f, right_max = 0.0f;
    for (uint32_t y = 22u; y <= 28u; ++y) top_max = std::max(top_max, luma_at(128u, y));
    for (uint32_t x = 26u; x <= 32u; ++x) left_max = std::max(left_max, luma_at(x, 48u));
    for (uint32_t x = 224u; x <= 230u; ++x) right_max = std::max(right_max, luma_at(x, 48u));
    // Also verify diagonal curved arc at ~45 deg from left cap center (52, 48) radius 24 -> (~35, 31).
    float arc_max = 0.0f;
    for (uint32_t y = 29u; y <= 35u; ++y) {
        for (uint32_t x = 33u; x <= 39u; ++x) arc_max = std::max(arc_max, luma_at(x, y));
    }
    EXPECT_GT(top_max, 110.0f);
    EXPECT_GE(left_max, top_max * 0.80f);
    EXPECT_GE(right_max, top_max * 0.80f);
    EXPECT_GE(arc_max, top_max * 0.80f);
}

TEST(GlassEngineTests, WarpModalDropletStaysDarkAndSamplesBgCloud) {
    qv::core::AppConfig cfg{};
    cfg.glass_enabled = true;
    cfg.glass_preset = 0;
    qv::core::SystemThemeSnapshot sys{};
    sys.system_is_dark = true;
    const auto dark_tok = qv::ui::BuildUiTokens(cfg, sys, 1.0f, "en-US");
    const auto md = dark_tok.BuildSurfacePrimitive(qv::ui::SurfaceVariant::ModalDroplet,
                                                   qv::ui::Rect{48.0f, 32.0f, 160.0f, 40.0f}, 10.0f, 1.0f);
    EXPECT_GT(md.blur_mix, 1.1f);
    const float r = ((md.fill_rgba8 >> 16u) & 0xFFu) / 255.0f;
    const float g = ((md.fill_rgba8 >> 8u) & 0xFFu) / 255.0f;
    const float b = (md.fill_rgba8 & 0xFFu) / 255.0f;
    EXPECT_LT(0.2126f * r + 0.7152f * g + 0.0722f * b, 0.50f);

    // High-contrast vertical black/white stripes behind ModalDroplet must be heavily melted (not sharp SceneTex hole).
    constexpr uint32_t kW = 256u, kH = 128u;
    std::vector<uint8_t> bg(static_cast<size_t>(kW) * kH * 4u, 255u);
    for (uint32_t y = 0; y < kH; ++y) {
        for (uint32_t x = 0; x < kW; ++x) {
            const uint8_t v = ((x / 4u) % 2u == 0u) ? 0u : 255u;
            const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
            bg[idx + 0u] = v; bg[idx + 1u] = v; bg[idx + 2u] = v; bg[idx + 3u] = 255u;
        }
    }
    std::vector<uint8_t> out;
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, bg.data(), std::span<const qv::rhi::SdfPrimitive>(&md, 1u), 1.0f, true, out));
    uint8_t min_l = 255u, max_l = 0u;
    for (uint32_t x = 100u; x < 156u; ++x) {
        const size_t idx = (52u * kW + x) * 4u;
        min_l = std::min(min_l, out[idx + 0u]);
        max_l = std::max(max_l, out[idx + 0u]);
    }
    EXPECT_LT(static_cast<int>(max_l - min_l), 28);
}

} // namespace
