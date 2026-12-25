#include "qv_pal/platform.h"
#include "qv_rhi/rhi_device.h"
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/debug_hud.h"
#include "qv_ui/icon_library.h"
#include "qv_ui/toolbar_view.h"
#include "qv_ui/ui_tokens.h"
#include <gtest/gtest.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

TEST(SdfAtlasTests, SvgPathScanlineRasterizerProducesCleanAntiAliasedAlpha) {
    // 24x24 filled square from (4,4) to (20,20)
    std::vector<uint8_t> alpha;
    ASSERT_TRUE(qv::rhi::RasterizeSvgPathAlpha("M 4 4 H 20 V 20 H 4 Z", 24.0f, 24u, 24u, 4u, alpha));
    ASSERT_EQ(alpha.size(), 24u * 24u);

    // Center must be solid 255; corners must be transparent 0
    EXPECT_EQ(alpha[12u * 24u + 12u], 255u);
    EXPECT_EQ(alpha[0u * 24u + 0u], 0u);
    EXPECT_EQ(alpha[23u * 24u + 23u], 0u);

    // Curved circle-like diamond via quadratic bezier should have partial anti-aliased edge pixels
    std::vector<uint8_t> curve_alpha;
    ASSERT_TRUE(qv::rhi::RasterizeSvgPathAlpha(
        "M 12 2 Q 22 2 22 12 Q 22 22 12 22 Q 2 22 2 12 Q 2 2 12 2 Z",
        24.0f, 24u, 24u, 4u, curve_alpha));
    uint32_t partial_edges = 0;
    for (uint8_t a : curve_alpha) {
        if (a > 0u && a < 255u) ++partial_edges;
    }
    EXPECT_GT(partial_edges, 8u);
    EXPECT_EQ(curve_alpha[12u * 24u + 12u], 255u);
}

TEST(SdfAtlasTests, ShelfPackAtlasTriggersLruEvictionWhenFull) {
    auto atlas = qv::rhi::CreateCpuGlyphAtlasForTesting(128u, 128u);
    ASSERT_NE(atlas, nullptr);

    std::vector<uint8_t> glyph_bmp(24u * 24u, 200u);
    qv::rhi::GlyphQuad quad{};

    // Insert enough 24x24 glyphs across multiple frames to overflow 128x128 (max ~25 glyphs)
    for (uint32_t i = 1; i <= 40; ++i) {
        atlas->BeginFrame();
        qv::rhi::GlyphKey key{};
        key.font_face_hash = 0x12345678ull;
        key.glyph_id = i;
        key.font_size_px_x4 = 96u;
        ASSERT_TRUE(atlas->AcquireGlyphQuad(key, glyph_bmp.data(), 24u, 24u, 24u,
                                            0.0f, 0.0f, 0xFFFFFFFFu, quad))
            << "Failed at glyph " << i;
        EXPECT_GT(quad.uv_rect[2], quad.uv_rect[0]);
        EXPECT_GT(quad.uv_rect[3], quad.uv_rect[1]);
    }

    const auto stats = atlas->GetStats();
    EXPECT_GT(stats.eviction_count, 0ull);
    EXPECT_GT(stats.entry_count, 0u);
    EXPECT_LE(stats.entry_count, 40u);

    // Most recently inserted glyph must still be resident (hit)
    qv::rhi::GlyphKey hot{};
    hot.font_face_hash = 0x12345678ull;
    hot.glyph_id = 40u;
    hot.font_size_px_x4 = 96u;
    const uint64_t hits_before = stats.hit_count;
    ASSERT_TRUE(atlas->AcquireGlyphQuad(hot, glyph_bmp.data(), 24u, 24u, 24u,
                                        0.0f, 0.0f, 0xFFFFFFFFu, quad));
    EXPECT_EQ(atlas->GetStats().hit_count, hits_before + 1ull);
}

TEST(SdfAtlasTests, FlatHashIndexPreservesHotEntriesAcrossRepeatedEvictions) {
    auto atlas = qv::rhi::CreateCpuGlyphAtlasForTesting(128u, 128u);
    ASSERT_NE(atlas, nullptr);
    std::vector<uint8_t> bmp(16u * 16u, 180u);
    qv::rhi::GlyphQuad q{};
    std::vector<float> expected_u0(200u, -1.0f);

    // Push 200 distinct glyphs across frames (forces multiple rehashes + LRU compactions).
    for (uint32_t i = 0u; i < 200u; ++i) {
        atlas->BeginFrame();
        qv::rhi::GlyphKey k{};
        k.font_face_hash = 0xCAFEBABE12340000ull;
        k.glyph_id = i + 1u;
        k.font_size_px_x4 = 64u;
        ASSERT_TRUE(atlas->AcquireGlyphQuad(k, bmp.data(), 16u, 16u, 16u, 0.0f, 0.0f, 0xFFFFFFFFu, q));
        expected_u0[i] = q.uv_rect[0];
    }
    const auto st = atlas->GetStats();
    EXPECT_GT(st.eviction_count, 50ull);

    // Recent glyphs must hit immediately without adding misses.
    const uint64_t misses_before = st.miss_count;
    const uint64_t hits_before = st.hit_count;
    for (uint32_t i = 195u; i < 200u; ++i) {
        qv::rhi::GlyphKey k{};
        k.font_face_hash = 0xCAFEBABE12340000ull;
        k.glyph_id = i + 1u;
        k.font_size_px_x4 = 64u;
        ASSERT_TRUE(atlas->AcquireGlyphQuad(k, bmp.data(), 16u, 16u, 16u, 0.0f, 0.0f, 0xFFFFFFFFu, q));
        EXPECT_GT(q.uv_rect[2], q.uv_rect[0]);
    }
    EXPECT_EQ(atlas->GetStats().miss_count, misses_before);
    EXPECT_EQ(atlas->GetStats().hit_count, hits_before + 5ull);
}

TEST(SdfAtlasTests, VectorIconRegistrationAndCachingInAtlas) {
    auto atlas = qv::rhi::CreateCpuGlyphAtlasForTesting(256u, 256u);
    ASSERT_TRUE(atlas->RegisterVectorIcon(qv::rhi::IconPathDesc{"grid", "M 3 3 H 21 V 21 H 3 Z", 24.0f}));

    qv::rhi::GlyphQuad q1{}, q2{};
    ASSERT_TRUE(atlas->AcquireIconQuad("grid", 10.0f, 20.0f, 24.0f, 0xFFFFFFFFu, q1));
    const uint64_t hits_before = atlas->GetStats().hit_count;
    ASSERT_TRUE(atlas->AcquireIconQuad("grid", 30.0f, 40.0f, 24.0f, 0xFF00FF00u, q2));
    EXPECT_EQ(atlas->GetStats().hit_count, hits_before + 1ull);
    EXPECT_FLOAT_EQ(q1.uv_rect[0], q2.uv_rect[0]);
    EXPECT_FLOAT_EQ(q1.uv_rect[1], q2.uv_rect[1]);
}

TEST(SdfAtlasTests, DirectWriteZeroD2DGlyphRasterizerProducesAlphaBitmaps) {
    auto platform = qv::pal::CreateWin32Platform();
    ASSERT_NE(platform, nullptr);

    struct Counter {
        uint32_t glyph_count = 0;
        uint32_t non_empty_pixels = 0;
    } ctr{};

    const bool ok = platform->GlyphRasterizer().RasterizeTextLayout(
        "FPS: 60.0 | GPU: 0.12ms", 400.0f, 40.0f, 12.0f, "mono", false,
        [](void* ctx, uint64_t font_hash, uint32_t, float, float, const qv::rhi::GlyphBitmapOut& bmp) {
            auto* c = static_cast<Counter*>(ctx);
            if (font_hash != 0 && bmp.pixels && bmp.width > 0 && bmp.height > 0) {
                ++c->glyph_count;
                for (uint32_t i = 0; i < bmp.width * bmp.height; ++i) {
                    if (bmp.pixels[i] > 0) ++c->non_empty_pixels;
                }
            }
        },
        &ctr);
    EXPECT_TRUE(ok);
    EXPECT_GT(ctr.glyph_count, 5u);
    EXPECT_GT(ctr.non_empty_pixels, 20u);
}

TEST(SdfAtlasTests, DebugHudZeroCostWhenHiddenAndZeroGlassWhenVisible) {
    class RecordingBatcher final : public qv::rhi::ISdfUiBatcher {
    public:
        void SetGlassBlurEnabled(bool, float) noexcept override {}
        void SetDpiScale(float) noexcept override {}
        void PushPrimitive(const qv::rhi::SdfPrimitive& p) override {
            prims.push_back(p);
            if (p.glass_strength > 0.001f) ++glass_cnt;
        }
        void PushGlyphQuad(const qv::rhi::GlyphQuad&) override {}
        void PushTextRun(std::string_view, float, float, float, float, uint32_t, std::string_view, bool) override {
            ++text_runs;
        }
        bool RegisterVectorIcon(const qv::rhi::IconPathDesc&) override { return true; }
        bool PushVectorIcon(std::string_view, float, float, float, uint32_t) override { return true; }
        uint32_t ActiveGlassCount() const noexcept override { return glass_cnt; }
        uint32_t ActivePrimitiveCount() const noexcept override { return static_cast<uint32_t>(prims.size()); }
        uint32_t ActiveGlyphCount() const noexcept override { return 0; }
        void FlushUiPasses(void*) override {}

        std::vector<qv::rhi::SdfPrimitive> prims;
        uint32_t glass_cnt = 0;
        uint32_t text_runs = 0;
    };

    qv::ui::DebugHud hud;
    qv::ui::DebugHudSnapshot snap{};
    RecordingBatcher b;

    // Hidden -> strictly 0 primitives and 0 text runs
    hud.Emit(b, 1280.0f, 800.0f, 1.0f, snap);
    EXPECT_EQ(b.prims.size(), 0u);
    EXPECT_EQ(b.text_runs, 0u);

    // Visible -> pure translucent card (0 glass primitives) + button + 5 text runs (button + 4 lines)
    hud.ToggleVisible();
    hud.Emit(b, 1280.0f, 800.0f, 1.0f, snap);
    EXPECT_EQ(b.glass_cnt, 0u);
    EXPECT_EQ(b.prims.size(), 2u);
    EXPECT_EQ(b.text_runs, 5u);
    EXPECT_EQ(b.prims[0].fill_rgba8, 0xCC101216u);
    EXPECT_FLOAT_EQ(b.prims[0].glass_strength, 0.0f);

    // Hit-test the top-right [Grid: OFF/ON] button
    const float btn_cx = b.prims[1].rect[0] + b.prims[1].rect[2] * 0.5f;
    const float btn_cy = b.prims[1].rect[1] + b.prims[1].rect[3] * 0.5f;
    EXPECT_TRUE(hud.HitTestGridButton(btn_cx, btn_cy));
    EXPECT_FALSE(hud.HitTestGridButton(5.0f, 5.0f));
}

TEST(SdfAtlasTests, WarpOffscreenRefractionHollowShadowAndSminFusion) {
    constexpr uint32_t kW = 256u;
    constexpr uint32_t kH = 128u;

    // 1) Sharp macro color split (red left, blue right) across the left bevel edge so
    // Kawase blur retains a strong horizontal gradient for refraction verification.
    std::vector<uint8_t> stripe_bg(static_cast<size_t>(kW) * kH * 4u, 255u);
    for (uint32_t y = 0; y < kH; ++y) {
        for (uint32_t x = 0; x < kW; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
            const bool left_half = (x < 46u);
            stripe_bg[idx + 0] = left_half ? 250u : 15u;
            stripe_bg[idx + 1] = 20u;
            stripe_bg[idx + 2] = left_half ? 15u : 250u;
            stripe_bg[idx + 3] = 255u;
        }
    }

    const qv::core::ThemePalette pal{};
    const auto tokens = qv::ui::ResolveUiTokens(pal, 1.0f, "en-us", true);
    const qv::ui::Rect cap_r{40.0f, 24.0f, 176.0f, 80.0f};
    qv::rhi::SdfPrimitive refr_prim = tokens.BuildSurfacePrimitive(qv::ui::SurfaceVariant::ClearCapsule, cap_r, 32.0f, 1.0f);
    refr_prim.refraction_px = 6.0f;
    refr_prim.noise_alpha = 0.0f;
    refr_prim.specular_alpha = 0.0f;

    qv::rhi::SdfPrimitive flat_prim = refr_prim;
    flat_prim.refraction_px = 0.0f;

    std::vector<uint8_t> out_refr, out_flat;
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, stripe_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&refr_prim, 1u), 1.0f, true, out_refr));
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, stripe_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&flat_prim, 1u), 1.0f, true, out_flat));

    // Center flat zone (t >= 1) must have strictly zero refraction distortion.
    int max_center_diff = 0;
    for (uint32_t y = 56u; y < 72u; ++y) {
        for (uint32_t x = 104u; x < 152u; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
            for (int c = 0; c < 3; ++c) {
                max_center_diff = std::max(max_center_diff, std::abs(int(out_refr[idx + c]) - int(out_flat[idx + c])));
            }
        }
    }
    EXPECT_EQ(max_center_diff, 0);

    // Bevel rim zone (2..5 px inside left vertical edge) must exhibit real refraction shift.
    int max_bevel_diff = 0;
    for (uint32_t y = 54u; y < 74u; ++y) {
        for (uint32_t x = 42u; x <= 46u; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
            for (int c = 0; c < 3; ++c) {
                max_bevel_diff = std::max(max_bevel_diff, std::abs(int(out_refr[idx + c]) - int(out_flat[idx + c])));
            }
        }
    }
    EXPECT_GT(max_bevel_diff, 8);

    // FrostedPanel renders cleanly without NaN/crash and tints backdrop.
    qv::rhi::SdfPrimitive frost_prim = tokens.BuildSurfacePrimitive(qv::ui::SurfaceVariant::FrostedPanel, cap_r, 14.0f, 1.0f);
    std::vector<uint8_t> out_frost;
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, stripe_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&frost_prim, 1u), 1.0f, true, out_frost));
    EXPECT_EQ(out_frost.size(), stripe_bg.size());

    // 2) Hollow outer shadow strictly outside shape (d > 0); zero bleed inside (d < 0).
    std::vector<uint8_t> empty_bg(static_cast<size_t>(kW) * kH * 4u, 0u);
    qv::rhi::SdfPrimitive shadow_only{};
    cap_r.ToArray(shadow_only.rect);
    shadow_only.corner_radius = 20.0f;
    shadow_only.squircle_n = 4.0f;
    shadow_only.fill_rgba8 = 0x00000000u;
    shadow_only.border_rgba8 = 0x00000000u;
    shadow_only.border_width = 0.0f;
    shadow_only.shadow_sigma = 8.0f;
    shadow_only.shadow_alpha = 0.85f;
    shadow_only.glass_strength = 0.0f;

    std::vector<uint8_t> out_shadow;
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, empty_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&shadow_only, 1u), 1.0f, false, out_shadow));
    // Deep interior (d < -10): alpha must be strictly 0 (zero shadow bleed).
    const size_t inner_idx = (64u * kW + 128u) * 4u;
    EXPECT_EQ(out_shadow[inner_idx + 3], 0u);
    // Just outside top edge (y = 20, d = +4): strictly zero top dark fog bleed!
    const size_t top_outer_idx = (20u * kW + 128u) * 4u;
    EXPECT_EQ(out_shadow[top_outer_idx + 3], 0u);
    // Just outside bottom edge (y = 108, d = +4): downward-offset outer shadow is visibly present.
    const size_t bot_outer_idx = (108u * kW + 128u) * 4u;
    EXPECT_GT(out_shadow[bot_outer_idx + 3], 30u);

    // 3) Polynomial smooth-min (smin) creates a smooth bridge in the gap between two adjacent capsules.
    qv::rhi::SdfPrimitive pair_no_smin{};
    pair_no_smin.rect[0] = 36.0f; pair_no_smin.rect[1] = 44.0f;
    pair_no_smin.rect[2] = 84.0f; pair_no_smin.rect[3] = 40.0f;
    pair_no_smin.corner_radius = 20.0f;
    pair_no_smin.squircle_n = 4.5f;
    pair_no_smin.fill_rgba8 = 0xFF3399FFu;
    pair_no_smin.glass_strength = 0.0f;
    pair_no_smin.partner_rect[0] = 132.0f; pair_no_smin.partner_rect[1] = 44.0f;
    pair_no_smin.partner_rect[2] = 84.0f;  pair_no_smin.partner_rect[3] = 40.0f;
    pair_no_smin.partner_corner_radius = 20.0f;
    pair_no_smin.smin_k = 0.0f;

    qv::rhi::SdfPrimitive pair_smin = pair_no_smin;
    pair_smin.smin_k = 28.0f;

    std::vector<uint8_t> out_no_smin, out_smin;
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, empty_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&pair_no_smin, 1u), 1.0f, false, out_no_smin));
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, empty_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&pair_smin, 1u), 1.0f, false, out_smin));

    // Midpoint of the 12px gap between x=120 and x=132 is x=126, y=64.
    const size_t gap_idx = (64u * kW + 126u) * 4u;
    EXPECT_EQ(out_no_smin[gap_idx + 3], 0u);
    EXPECT_GT(out_smin[gap_idx + 3], 180u);
}

TEST(SdfAtlasTests, CrystalGlassOnWhiteAndTransparentBackdropNeverTurnsOpaqueBlack) {
    constexpr uint32_t kW = 256u;
    constexpr uint32_t kH = 128u;
    std::vector<uint8_t> white_bg(static_cast<size_t>(kW) * kH * 4u, 255u);
    std::vector<uint8_t> transparent_bg(static_cast<size_t>(kW) * kH * 4u, 0u);

    const qv::core::ThemePalette dark_pal{};
    const auto tok_full = qv::ui::ResolveUiTokens(dark_pal, 1.0f, "en-us", true, 1.0f);
    const auto tok_half = qv::ui::ResolveUiTokens(dark_pal, 1.0f, "en-us", true, 0.5f);
    const qv::ui::Rect cap_r{28.0f, 44.0f, 200.0f, 40.0f};

    const qv::rhi::SdfPrimitive p_full = tok_full.BuildSurfacePrimitive(qv::ui::SurfaceVariant::ClearCapsule, cap_r, -1.0f, 1.0f);
    const qv::rhi::SdfPrimitive p_half = tok_half.BuildSurfacePrimitive(qv::ui::SurfaceVariant::ClearCapsule, cap_r, -1.0f, 1.0f);

    std::vector<uint8_t> out_white_full, out_white_half, out_trans;
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, white_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&p_full, 1u), 1.0f, true, out_white_full));
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, white_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&p_half, 1u), 1.0f, true, out_white_half));
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, transparent_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&p_full, 1u), 1.0f, true, out_trans));

    const size_t center_idx = (64u * kW + 128u) * 4u;
    // 1) Dark-theme smoked crystal attenuation on pure white (~0.63 transmission floor -> ~0.55 sRGB):
    //    bright enough to stay smoked-crystal (never dead gray), while pure-white icon + 0.46 drop shadow stays crisp.
    EXPECT_GE(out_white_full[center_idx + 1], 128u);
    EXPECT_LE(out_white_full[center_idx + 1], 162u);

    // 2) Single-channel linear opacity: 50% opacity scale produces ~50% tint delta on white.
    const float delta_full = 255.0f - static_cast<float>(out_white_full[center_idx + 1]);
    const float delta_half = 255.0f - static_cast<float>(out_white_half[center_idx + 1]);
    ASSERT_GT(delta_full, 20.0f);
    EXPECT_NEAR(delta_half / delta_full, 0.50f, 0.12f);

    // 3) Transparent/Mica backdrop (RGBA=0,0,0,0) must stay translucent (alpha < 120), never opaque black!
    EXPECT_GT(out_trans[center_idx + 3], 20u);
    EXPECT_LT(out_trans[center_idx + 3], 120u);
}

TEST(SdfAtlasTests, LiquidDropletSpringConvergesAndStopsAnimation) {
    qv::ui::ToolbarView tb;
    qv::ui::ToolbarRuntimeState st{};
    st.pinned = true;
    st.ui_animations_enabled = true;
    tb.ForceShowNow();

    // Hover first button, then move to second button to excite spring + ripple.
    (void)tb.Update(100u, 1280.0f, 800.0f, 1.0f, st, nullptr);
    (void)tb.OnPointerMove(500.0f, 750.0f, 116u, 1280.0f, 800.0f, 1.0f, st, nullptr);
    (void)tb.OnPointerDown(500.0f, 750.0f, 132u, 1280.0f, 800.0f, 1.0f, st, nullptr, {});

    // Advance 60 frames (~960ms): spring + ripple must converge and stop redraw polling.
    uint64_t t = 148u;
    for (int i = 0; i < 60; ++i) {
        (void)tb.Update(t, 1280.0f, 800.0f, 1.0f, st, nullptr);
        t += 16u;
    }
    EXPECT_FALSE(tb.IsAnimating());
}

TEST(SdfAtlasTests, AdaptiveIconStaysPureWhiteOnMidGrayAndTurnsCharcoalOnWhite) {
    constexpr uint32_t kW = 256u;
    constexpr uint32_t kH = 128u;
    std::vector<uint8_t> gray_bg(static_cast<size_t>(kW) * kH * 4u, 128u);
    for (size_t i = 3; i < gray_bg.size(); i += 4) gray_bg[i] = 255u;
    std::vector<uint8_t> white_bg(static_cast<size_t>(kW) * kH * 4u, 255u);
    // Mottled marble: 75% mid-gray + 25% bright white vein under the icon itself -> container avg < 0.68 -> stays pure white!
    std::vector<uint8_t> mottled_bg = gray_bg;
    for (uint32_t y = 40u; y < 88u; ++y) {
        for (uint32_t x = 112u; x < 144u; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
            mottled_bg[idx + 0] = 250u; mottled_bg[idx + 1] = 250u; mottled_bg[idx + 2] = 250u;
        }
    }

    const qv::core::ThemePalette dark_pal{};
    const auto tok = qv::ui::ResolveUiTokens(dark_pal, 1.0f, "en-us", true, 1.0f);
    const qv::ui::Rect cap_r{28.0f, 44.0f, 200.0f, 40.0f};
    float cap_arr[4]{};
    cap_r.ToArray(cap_arr);
    const qv::rhi::SdfPrimitive cap_prim = tok.BuildSurfacePrimitive(qv::ui::SurfaceVariant::ClearCapsule, cap_r, -1.0f, 1.0f);

    const qv::rhi::IconPathDesc sq_icon{"test.sq", "M 2 2 H 22 V 22 H 2 Z", 24.0f};
    const float icon_r[4] = {116.0f, 52.0f, 24.0f, 24.0f};

    std::vector<uint8_t> out_gray, out_white, out_mottled;
    ASSERT_TRUE(qv::rhi::RenderSdfUiWithIconOffscreenWarpForTesting(
        kW, kH, gray_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&cap_prim, 1u),
        sq_icon, icon_r, 0xFFF3F5F8u, true, cap_arr, 1.0f, true, out_gray));
    ASSERT_TRUE(qv::rhi::RenderSdfUiWithIconOffscreenWarpForTesting(
        kW, kH, white_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&cap_prim, 1u),
        sq_icon, icon_r, 0xFFF3F5F8u, true, cap_arr, 1.0f, true, out_white));
    ASSERT_TRUE(qv::rhi::RenderSdfUiWithIconOffscreenWarpForTesting(
        kW, kH, mottled_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&cap_prim, 1u),
        sq_icon, icon_r, 0xFFF3F5F8u, true, cap_arr, 1.0f, true, out_mottled));

    const size_t ic_center = (64u * kW + 128u) * 4u;
    // 1) 50% mid-gray backdrop: icon stays crisp pure white (#F8FAFC).
    EXPECT_GE(out_gray[ic_center + 0], 235u);
    EXPECT_GE(out_gray[ic_center + 1], 235u);
    EXPECT_GE(out_gray[ic_center + 2], 235u);

    // 2) Pure white backdrop (dark theme iOS smoked crystal): glass optically attenuates to smoked crystal
    //    while icon stays crisp pure white (#F8FAFC) with 0.46 dark drop shadow.
    EXPECT_GE(out_white[ic_center + 0], 235u);
    EXPECT_GE(out_white[ic_center + 1], 235u);
    EXPECT_GE(out_white[ic_center + 2], 235u);
    const size_t glass_pt = (64u * kW + 70u) * 4u;
    EXPECT_GE(out_white[glass_pt + 1], 128u);
    EXPECT_LE(out_white[glass_pt + 1], 162u);

    // 3) Mottled marble: icon stays pure white without flicker.
    EXPECT_GE(out_mottled[ic_center + 0], 235u);
    EXPECT_GE(out_mottled[ic_center + 1], 235u);
    EXPECT_GE(out_mottled[ic_center + 2], 235u);
}

TEST(SdfAtlasTests, LightThemeGlassOnBlackAndWhiteBackdropMaintainsContrast) {
    constexpr uint32_t kW = 256u;
    constexpr uint32_t kH = 128u;
    std::vector<uint8_t> black_bg(static_cast<size_t>(kW) * kH * 4u, 0u);
    for (size_t i = 3; i < black_bg.size(); i += 4) black_bg[i] = 255u;
    std::vector<uint8_t> white_bg(static_cast<size_t>(kW) * kH * 4u, 255u);

    qv::core::SystemThemeSnapshot sys{};
    sys.system_is_dark = false;
    const auto light_pal = qv::core::ResolveThemePalette(qv::core::ThemeMode::Light, sys);
    const auto tok = qv::ui::ResolveUiTokens(light_pal, 1.0f, "en-us", true, 1.0f);

    const qv::ui::Rect cap_r{28.0f, 44.0f, 200.0f, 40.0f};
    float cap_arr[4]{};
    cap_r.ToArray(cap_arr);
    const qv::rhi::SdfPrimitive cap_prim = tok.BuildSurfacePrimitive(qv::ui::SurfaceVariant::ClearCapsule, cap_r, -1.0f, 1.0f);
    const qv::rhi::IconPathDesc sq_icon{"test.sq_light", "M 2 2 H 22 V 22 H 2 Z", 24.0f};
    const float icon_r[4] = {116.0f, 52.0f, 24.0f, 24.0f};

    std::vector<uint8_t> out_black, out_white;
    ASSERT_TRUE(qv::rhi::RenderSdfUiWithIconOffscreenWarpForTesting(
        kW, kH, black_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&cap_prim, 1u),
        sq_icon, icon_r, tok.fg_normal, true, cap_arr, 1.0f, true, out_black));
    ASSERT_TRUE(qv::rhi::RenderSdfUiWithIconOffscreenWarpForTesting(
        kW, kH, white_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&cap_prim, 1u),
        sq_icon, icon_r, tok.fg_normal, true, cap_arr, 1.0f, true, out_white));

    auto srgb_to_lin = [](float v) -> float {
        return (v <= 0.04045f) ? (v / 12.92f) : std::pow((v + 0.055f) / 1.055f, 2.4f);
    };
    auto pixel_luma = [&](const std::vector<uint8_t>& buf, size_t idx) -> float {
        return 0.2126f * srgb_to_lin(buf[idx + 0] / 255.0f)
             + 0.7152f * srgb_to_lin(buf[idx + 1] / 255.0f)
             + 0.0722f * srgb_to_lin(buf[idx + 2] / 255.0f);
    };

    const size_t ic_center = (64u * kW + 128u) * 4u;
    const size_t glass_pt = (64u * kW + 70u) * 4u;

    // 1) Light theme on pure black: bright white crystal lift (~0.68..0.80 sRGB) + deep charcoal icon >= 5.5:1 contrast.
    EXPECT_GE(out_black[glass_pt + 1], 168u);
    EXPECT_LE(out_black[glass_pt + 1], 215u);
    EXPECT_LE(out_black[ic_center + 1], 40u);
    const float cr_black = (pixel_luma(out_black, glass_pt) + 0.05f) / (pixel_luma(out_black, ic_center) + 0.05f);
    EXPECT_GE(cr_black, 5.5f);

    // 2) Light theme on pure white: bright crystal glass + deep charcoal icon >= 12:1 contrast.
    EXPECT_GE(out_white[glass_pt + 1], 230u);
    EXPECT_LE(out_white[ic_center + 1], 40u);
    const float cr_white = (pixel_luma(out_white, glass_pt) + 0.05f) / (pixel_luma(out_white, ic_center) + 0.05f);
    EXPECT_GE(cr_white, 12.0f);
}

TEST(SdfAtlasTests, EvenOddHollowIconRasterizesCleanCutout) {
    const auto icons = qv::ui::GetBuiltInIcons();
    std::string_view info_d;
    for (const auto& ic : icons) {
        if (ic.icon_id == "view.info") {
            info_d = ic.svg_path_d;
            break;
        }
    }
    ASSERT_FALSE(info_d.empty());
    std::vector<uint8_t> alpha;
    ASSERT_TRUE(qv::rhi::RasterizeSvgPathAlpha(info_d, 24.0f, 32u, 32u, 4u, alpha));
    // Hollow area inside the info circle to the left of the "i" stem (x=9, y=16) must stay transparent.
    EXPECT_EQ(alpha[16u * 32u + 9u], 0u);
    // The "i" stem at center (x=16, y=18) must have strong coverage.
    EXPECT_GT(alpha[18u * 32u + 16u], 180u);
}

TEST(SdfAtlasTests, InterleavedTexturedQuadPreservesSubsequentSdfAndGlyphs) {
    constexpr uint32_t kW = 256u;
    constexpr uint32_t kH = 128u;
    std::vector<uint8_t> black_bg(static_cast<size_t>(kW) * kH * 4u, 0u);
    for (size_t i = 3; i < black_bg.size(); i += 4) black_bg[i] = 255u;

    // Solid opaque red 32x32 texture
    constexpr uint32_t kTex = 32u;
    std::vector<uint8_t> red_tex(static_cast<size_t>(kTex) * kTex * 4u, 0u);
    for (size_t i = 0; i < red_tex.size(); i += 4) {
        red_tex[i + 0] = 255u;
        red_tex[i + 1] = 0u;
        red_tex[i + 2] = 0u;
        red_tex[i + 3] = 255u;
    }

    const qv::core::ThemePalette dark_pal{};
    const auto tok = qv::ui::ResolveUiTokens(dark_pal, 1.0f, "en-us", true, 1.0f);

    // SDF #0: ClearCapsule on the left (10..70, 20..108)
    const qv::rhi::SdfPrimitive sdf0 = tok.BuildSurfacePrimitive(
        qv::ui::SurfaceVariant::ClearCapsule, qv::ui::Rect{10.0f, 20.0f, 60.0f, 88.0f}, 12.0f, 1.0f);

    // TexturedQuad in middle (80..140, 20..108), clipped to (90..130, 20..108)
    const float tex_dst[4] = {80.0f, 20.0f, 60.0f, 88.0f};
    const float tex_clip[4] = {90.0f, 20.0f, 40.0f, 88.0f};

    // SDF #1: Solid blue capsule on the right (150..240, 20..108)
    qv::rhi::SdfPrimitive sdf1{};
    sdf1.rect[0] = 150.0f; sdf1.rect[1] = 20.0f; sdf1.rect[2] = 90.0f; sdf1.rect[3] = 88.0f;
    sdf1.corner_radius = 12.0f;
    sdf1.squircle_n = 4.0f;
    sdf1.fill_rgba8 = 0xFF1060F0u;
    sdf1.glass_strength = 0.0f;

    const qv::rhi::IconPathDesc sq_icon{"test.interleaved_sq", "M 2 2 H 22 V 22 H 2 Z", 24.0f};
    const float icon0_r[4] = {98.0f, 52.0f, 24.0f, 24.0f};   // Over red textured quad
    const float icon1_r[4] = {183.0f, 52.0f, 24.0f, 24.0f};  // Over blue SDF #1

    std::vector<uint8_t> out;
    ASSERT_TRUE(qv::rhi::RenderInterleavedSdfTexGlyphOffscreenWarpForTesting(
        kW, kH, black_bg.data(), sdf0, red_tex.data(), kTex, kTex,
        tex_dst, tex_clip, sq_icon, icon0_r, sdf1, icon1_r, out));

    auto px = [&](uint32_t x, uint32_t y) -> const uint8_t* {
        return &out[(static_cast<size_t>(y) * kW + x) * 4u];
    };

    // 1) TexturedQuad inside clip_rect (x=94, y=30) must be exact red (never blank/invisible).
    const uint8_t* p_tex_in = px(94u, 30u);
    EXPECT_GE(p_tex_in[0], 245u);
    EXPECT_LE(p_tex_in[1], 10u);
    EXPECT_LE(p_tex_in[2], 10u);

    // 2) TexturedQuad outside clip_rect (x=84, y=30) must remain clipped to black background.
    const uint8_t* p_tex_out = px(84u, 30u);
    EXPECT_LE(p_tex_out[0], 10u);
    EXPECT_LE(p_tex_out[1], 10u);
    EXPECT_LE(p_tex_out[2], 10u);

    // 3) Icon #0 after TexturedQuad (x=110, y=64) must be crisp pure white.
    const uint8_t* p_ic0 = px(110u, 64u);
    EXPECT_GE(p_ic0[0], 240u);
    EXPECT_GE(p_ic0[1], 240u);
    EXPECT_GE(p_ic0[2], 240u);

    // 4) SDF #1 after TexturedQuad (x=160, y=30) must be exact blue (base_instance=1 works).
    const uint8_t* p_sdf1 = px(160u, 30u);
    EXPECT_LE(p_sdf1[0], 30u);
    EXPECT_GE(p_sdf1[1], 80u);
    EXPECT_GE(p_sdf1[2], 225u);

    // 5) Icon #1 after SDF #1 (x=195, y=64) must be crisp pure white (scissor reset & base_instance=1).
    const uint8_t* p_ic1 = px(195u, 64u);
    EXPECT_GE(p_ic1[0], 240u);
    EXPECT_GE(p_ic1[1], 240u);
    EXPECT_GE(p_ic1[2], 240u);
}

TEST(SdfAtlasTests, MidFrameAtlasCompactionPinsCurrentFrameGlyphsAndReResolvesUvs) {
    // 1) CPU atlas: entries touched in the current frame stay resident across mid-frame compaction.
    auto atlas = qv::rhi::CreateCpuGlyphAtlasForTesting(128u, 128u);
    ASSERT_NE(atlas, nullptr);
    std::vector<uint8_t> glyph_bmp(24u * 24u, 220u);
    qv::rhi::GlyphQuad quad{};

    for (uint32_t i = 1u; i <= 18u; ++i) {
        atlas->BeginFrame();
        qv::rhi::GlyphKey k{0xAABBCCDDull, i, 96u, 0u, false};
        ASSERT_TRUE(atlas->AcquireGlyphQuad(k, glyph_bmp.data(), 24u, 24u, 24u, 0.0f, 0.0f, 0xFFFFFFFFu, quad));
    }

    // Current frame inserts 12 new glyphs, overflowing 128x128 and triggering EvictLruAndCompact mid-frame.
    atlas->BeginFrame();
    for (uint32_t i = 101u; i <= 112u; ++i) {
        qv::rhi::GlyphKey k{0xAABBCCDDull, i, 96u, 0u, false};
        ASSERT_TRUE(atlas->AcquireGlyphQuad(k, glyph_bmp.data(), 24u, 24u, 24u, 0.0f, 0.0f, 0xFFFFFFFFu, quad));
    }
    EXPECT_GT(atlas->GetStats().eviction_count, 0ull);
    for (uint32_t i = 101u; i <= 112u; ++i) {
        const uint64_t hits_before = atlas->GetStats().hit_count;
        qv::rhi::GlyphKey k{0xAABBCCDDull, i, 96u, 0u, false};
        ASSERT_TRUE(atlas->AcquireGlyphQuad(k, glyph_bmp.data(), 24u, 24u, 24u, 0.0f, 0.0f, 0xFFFFFFFFu, quad));
        EXPECT_EQ(atlas->GetStats().hit_count, hits_before + 1ull) << "Current-frame glyph " << i << " was evicted";
    }

    // 2) WARP end-to-end: text glyph (green) and vector icon (blue) pushed before mid-frame compaction
    //    must re-resolve to their compacted UVs and render intact.
    constexpr uint32_t kW = 256u;
    constexpr uint32_t kH = 64u;
    std::vector<uint8_t> black_bg(static_cast<size_t>(kW) * kH * 4u, 0u);
    for (size_t i = 3; i < black_bg.size(); i += 4) black_bg[i] = 255u;

    std::vector<uint8_t> out;
    ASSERT_TRUE(qv::rhi::RenderMidFrameAtlasCompactionOffscreenWarpForTesting(kW, kH, black_bg.data(), out));
    auto px = [&](uint32_t x, uint32_t y) -> const uint8_t* {
        return &out[(static_cast<size_t>(y) * kW + x) * 4u];
    };

    const uint8_t* p_text = px(32u, 32u);
    EXPECT_LE(p_text[0], 15u);
    EXPECT_GE(p_text[1], 240u);
    EXPECT_LE(p_text[2], 15u);

    const uint8_t* p_icon = px(80u, 32u);
    EXPECT_LE(p_icon[0], 15u);
    EXPECT_LE(p_icon[1], 15u);
    EXPECT_GE(p_icon[2], 240u);
}

TEST(SdfAtlasTests, OverlappingSdfAndGlyphPreservesPaintersOrderWithoutTexturedQuads) {
    constexpr uint32_t kW = 256u;
    constexpr uint32_t kH = 128u;
    std::vector<uint8_t> black_bg(static_cast<size_t>(kW) * kH * 4u, 0u);
    for (size_t i = 3; i < black_bg.size(); i += 4) black_bg[i] = 255u;

    qv::rhi::SdfPrimitive lower_sdf{};
    lower_sdf.rect[0] = 16.0f; lower_sdf.rect[1] = 16.0f;
    lower_sdf.rect[2] = 128.0f; lower_sdf.rect[3] = 96.0f;
    lower_sdf.fill_rgba8 = 0xFFD02020u;
    lower_sdf.glass_strength = 0.0f;

    qv::rhi::SdfPrimitive upper_sdf{};
    upper_sdf.rect[0] = 32.0f; upper_sdf.rect[1] = 32.0f;
    upper_sdf.rect[2] = 96.0f; upper_sdf.rect[3] = 64.0f;
    upper_sdf.fill_rgba8 = 0xFF1060F0u;
    upper_sdf.glass_strength = 0.0f;

    const qv::rhi::IconPathDesc sq_icon{"test.zorder_sq", "M 0 0 H 24 V 24 H 0 Z", 24.0f};
    const float lower_icon_r[4] = {40.0f, 48.0f, 32.0f, 32.0f}; // Covered by upper_sdf
    const float upper_icon_r[4] = {84.0f, 52.0f, 24.0f, 24.0f}; // Drawn on top of upper_sdf

    std::vector<uint8_t> out;
    ASSERT_TRUE(qv::rhi::RenderOverlappingSdfGlyphNoTexOffscreenWarpForTesting(
        kW, kH, black_bg.data(), lower_sdf, sq_icon, lower_icon_r, 0xFFFFFFFFu,
        upper_sdf, upper_icon_r, 0xFF00FF00u, out));

    auto px = [&](uint32_t x, uint32_t y) -> const uint8_t* {
        return &out[(static_cast<size_t>(y) * kW + x) * 4u];
    };

    // Lower-Z white icon center (56, 64) must be occluded by higher-Z opaque blue SDF #1.
    const uint8_t* p_covered = px(56u, 64u);
    EXPECT_LE(p_covered[0], 30u);
    EXPECT_GE(p_covered[1], 80u);
    EXPECT_LE(p_covered[1], 115u);
    EXPECT_GE(p_covered[2], 225u);

    // Higher-Z green icon center (96, 64) must remain visible on top of SDF #1.
    const uint8_t* p_top = px(96u, 64u);
    EXPECT_LE(p_top[0], 20u);
    EXPECT_GE(p_top[1], 235u);
    EXPECT_LE(p_top[2], 20u);
}

TEST(SdfAtlasTests, NonGlassShadowIsConsistentOutsideGlassRoiAndWithPopulatedLumaGrid) {
    constexpr uint32_t kW = 512u;
    constexpr uint32_t kH = 256u;
    std::vector<uint8_t> white_bg(static_cast<size_t>(kW) * kH * 4u, 255u);

    const qv::core::ThemePalette dark_pal{};
    const auto tok = qv::ui::ResolveUiTokens(dark_pal, 1.0f, "en-us", true, 1.0f);
    const qv::rhi::SdfPrimitive left_glass = tok.BuildSurfacePrimitive(
        qv::ui::SurfaceVariant::ClearCapsule, qv::ui::Rect{16.0f, 32.0f, 64.0f, 40.0f}, 16.0f, 1.0f);

    qv::rhi::SdfPrimitive right_non_glass{};
    right_non_glass.rect[0] = 340.0f; right_non_glass.rect[1] = 32.0f;
    right_non_glass.rect[2] = 140.0f; right_non_glass.rect[3] = 40.0f;
    right_non_glass.corner_radius = 12.0f;
    right_non_glass.squircle_n = 4.0f;
    right_non_glass.fill_rgba8 = 0xFF20242Au;
    right_non_glass.shadow_sigma = 8.0f;
    right_non_glass.shadow_alpha = 0.80f;
    right_non_glass.glass_strength = 0.0f;

    // Reference: non-glass shadowed primitive rendered alone with blur disabled (no luma_grid).
    std::vector<uint8_t> out_ref;
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, white_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&right_non_glass, 1u),
        1.0f, false, out_ref));

    // Case A: glass ROI on far left + non-glass primitive outside ROI on far right.
    const qv::rhi::SdfPrimitive pair_prims[2] = {left_glass, right_non_glass};
    std::vector<uint8_t> out_roi;
    ASSERT_TRUE(qv::rhi::RenderSdfUiOffscreenWarpForTesting(
        kW, kH, white_bg.data(), std::span<const qv::rhi::SdfPrimitive>(pair_prims, 2u),
        1.0f, true, out_roi));

    // Case B: persistent batcher where Frame 1 populates bright white luma_grid on the right side,
    // and Frame 2 reuses the snapshot while rendering the non-glass primitive on the right.
    const qv::rhi::SdfPrimitive right_glass = tok.BuildSurfacePrimitive(
        qv::ui::SurfaceVariant::ClearCapsule, qv::ui::Rect{340.0f, 32.0f, 140.0f, 40.0f}, 16.0f, 1.0f);
    const qv::rhi::SdfPrimitive frame1_prims[2] = {left_glass, right_glass};
    const qv::rhi::WarpSdfUiFrameSpec seq[2] = {
        {white_bg.data(), std::span<const qv::rhi::SdfPrimitive>(frame1_prims, 2u), 1u, 1.0f, true, 12.0f},
        {white_bg.data(), std::span<const qv::rhi::SdfPrimitive>(pair_prims, 2u), 1u, 1.0f, true, 12.0f}
    };
    std::vector<qv::rhi::WarpSdfUiFrameResult> seq_out;
    ASSERT_TRUE(qv::rhi::RenderSdfUiSequenceOffscreenWarpForTesting(kW, kH, seq, seq_out));
    ASSERT_EQ(seq_out.size(), 2u);

    // Sample shadow 5px below right_non_glass (y = 77, x = 410): must be dark and pixel-identical across all 3 runs.
    const size_t sh_idx = (77u * kW + 410u) * 4u;
    EXPECT_LT(out_ref[sh_idx + 1], 235u);
    for (int c = 0; c < 4; ++c) {
        EXPECT_EQ(out_roi[sh_idx + c], out_ref[sh_idx + c]);
        EXPECT_EQ(seq_out[1].rgba8[sh_idx + c], out_ref[sh_idx + c]);
    }
}

TEST(SdfAtlasTests, DirectWritePinnedFontIdsPreventCrossFontAliasingAndSkipCachedRasterization) {
    auto platform = qv::pal::CreateWin32Platform();
    ASSERT_NE(platform, nullptr);
    auto& rast = platform->GlyphRasterizer();

    auto collect_first_font_id = [&](std::string_view text, float size_dip,
                                     std::string_view locale, bool bold) -> uint64_t {
        uint64_t fid = 0u;
        (void)rast.RasterizeTextLayout(
            text, 400.0f, 40.0f, size_dip, locale, bold,
            [](void* ctx, uint64_t font_hash, uint32_t, float, float, const qv::rhi::GlyphBitmapOut&) {
                auto* out = static_cast<uint64_t*>(ctx);
                if (*out == 0u && font_hash != 0u) *out = font_hash;
            },
            &fid);
        return fid;
    };

    const uint64_t ui_reg = collect_first_font_id("Test_Image.svg 21/21 559x1628", 12.0f, "zh-CN", false);
    const uint64_t ui_bold = collect_first_font_id("125%", 14.0f, "zh-CN", true);
    const uint64_t mono_reg = collect_first_font_id("FPS: 35.7 | GPU: 0.00ms", 12.0f, "mono", false);
    const uint64_t mono_bold = collect_first_font_id("Grid: OFF", 11.0f, "mono", true);

    ASSERT_NE(ui_reg, 0u);
    ASSERT_NE(ui_bold, 0u);
    ASSERT_NE(mono_reg, 0u);
    ASSERT_NE(mono_bold, 0u);
    EXPECT_EQ(ui_reg & 0x8000000000000000ull, 0ull);
    EXPECT_EQ(mono_reg & 0x8000000000000000ull, 0ull);
    EXPECT_NE(ui_reg, mono_reg);
    EXPECT_NE(ui_reg, ui_bold);
    EXPECT_NE(mono_reg, mono_bold);

    // Interleave CJK/English/Mono/Bold layouts across 40 frames to pressure DirectWrite's internal cache.
    for (int i = 0; i < 40; ++i) {
        (void)collect_first_font_id("\xE6\xB5\x8B\xE8\xAF\x95\xE5\x9B\xBE\xE7\x89\x87 100%", 12.0f, "zh-CN", false);
        EXPECT_EQ(collect_first_font_id("559x1628 (0.9MP)@12%", 12.0f, "zh-CN", false), ui_reg);
        EXPECT_EQ(collect_first_font_id("Swap: BGRA8 SDR | Peak:80nits", 12.0f, "mono", false), mono_reg);
        EXPECT_EQ(collect_first_font_id("125%", 14.0f, "zh-CN", true), ui_bold);
        EXPECT_EQ(collect_first_font_id("Grid: OFF", 11.0f, "mono", true), mono_bold);
    }

    // Verify RasterizeTextLayoutCached skips on_glyph rasterization when try_hit_cached returns true.
    struct CacheProbeCtx {
        std::vector<std::pair<uint64_t, uint32_t>> cached;
        uint32_t hit_calls = 0u;
        uint32_t raster_calls = 0u;
    } probe{};

    auto try_hit = [](void* vctx, uint64_t fh, uint32_t gid, float, float) -> bool {
        auto* p = static_cast<CacheProbeCtx*>(vctx);
        for (const auto& kv : p->cached) {
            if (kv.first == fh && kv.second == gid) {
                ++p->hit_calls;
                return true;
            }
        }
        return false;
    };
    auto on_miss = [](void* vctx, uint64_t fh, uint32_t gid, float, float, const qv::rhi::GlyphBitmapOut&) {
        auto* p = static_cast<CacheProbeCtx*>(vctx);
        ++p->raster_calls;
        p->cached.emplace_back(fh, gid);
    };

    ASSERT_TRUE(rast.RasterizeTextLayoutCached("FPS: 35.7 | 21/21", 400.0f, 40.0f, 12.0f, "mono", false,
                                               try_hit, on_miss, &probe));
    const uint32_t first_misses = probe.raster_calls;
    ASSERT_GT(first_misses, 5u);

    probe.hit_calls = 0u;
    probe.raster_calls = 0u;
    ASSERT_TRUE(rast.RasterizeTextLayoutCached("FPS: 35.7 | 21/21", 400.0f, 40.0f, 12.0f, "mono", false,
                                               try_hit, on_miss, &probe));
    EXPECT_EQ(probe.raster_calls, 0u);
    EXPECT_GE(probe.hit_calls, first_misses);
}

TEST(SdfAtlasTests, UiTexturedQuadAll8D4StatesMatchUberCanvas) {
    // 2x2 asymmetric RGBA8 texture: TL=Red, TR=Green, BL=Blue, BR=Yellow.
    const uint8_t tex_rgba[16] = {
        255,   0,   0, 255,    0, 255,   0, 255,
          0,   0, 255, 255,  255, 255,   0, 255,
    };

    auto rhi = qv::rhi::CreateD3D11RhiDevice(nullptr);
    ASSERT_NE(rhi, nullptr);
    ASSERT_TRUE(rhi->BeginAsyncInit(nullptr, true));
    for (int i = 0; i < 300 && !rhi->IsGpuReady(); ++i) ::Sleep(10);
    ASSERT_TRUE(rhi->IsGpuReady());

    qv::core::PixelFrame pf{};
    pf.width = 2;
    pf.height = 2;
    pf.format = qv::core::PixelFormat::RGBA8;
    pf.planes[0] = {const_cast<uint8_t*>(tex_rgba), 2, 2, 8};
    const auto h_tex = rhi->UploadPixelFrame(pf, false);
    ASSERT_NE(h_tex, qv::rhi::kInvalidTexture);

    HMODULE d3d11_mod = ::LoadLibraryW(L"d3d11.dll");
    HMODULE comp_mod = ::LoadLibraryW(L"d3dcompiler_47.dll");
    ASSERT_NE(d3d11_mod, nullptr);
    ASSERT_NE(comp_mod, nullptr);
    auto create_dev = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(::GetProcAddress(d3d11_mod, "D3D11CreateDevice"));
    auto compile_file = reinterpret_cast<decltype(&::D3DCompileFromFile)>(
        ::GetProcAddress(comp_mod, "D3DCompileFromFile"));
    ASSERT_NE(create_dev, nullptr);
    ASSERT_NE(compile_file, nullptr);

    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    const D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL out_fl = D3D_FEATURE_LEVEL_11_0;
    ASSERT_TRUE(SUCCEEDED(create_dev(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                     fls, 2, D3D11_SDK_VERSION, &dev, &out_fl, &ctx)));

    const std::string hlsl_utf8 = std::string(QV_FIXTURES_DIR) + "/../../src/rhi/shaders/ui_textured_quad.hlsl";
    const std::u16string hlsl_u16 = qv::pal::Utf8ToUtf16(hlsl_utf8);
    ID3DBlob* vs_blob = nullptr;
    ID3DBlob* ps_blob = nullptr;
    ID3DBlob* err_blob = nullptr;
    ASSERT_TRUE(SUCCEEDED(compile_file(reinterpret_cast<LPCWSTR>(hlsl_u16.c_str()), nullptr, nullptr,
                                       "VSMain", "vs_5_0", 0, 0, &vs_blob, &err_blob)))
        << (err_blob ? static_cast<const char*>(err_blob->GetBufferPointer()) : "");
    if (err_blob) { err_blob->Release(); err_blob = nullptr; }
    ASSERT_TRUE(SUCCEEDED(compile_file(reinterpret_cast<LPCWSTR>(hlsl_u16.c_str()), nullptr, nullptr,
                                       "PSMain", "ps_5_0", 0, 0, &ps_blob, &err_blob)))
        << (err_blob ? static_cast<const char*>(err_blob->GetBufferPointer()) : "");
    if (err_blob) { err_blob->Release(); err_blob = nullptr; }

    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ASSERT_TRUE(SUCCEEDED(dev->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &vs)));
    ASSERT_TRUE(SUCCEEDED(dev->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &ps)));
    vs_blob->Release();
    ps_blob->Release();

    struct alignas(16) TestUiTexQuadCb {
        float    viewport_size[2] = {16.0f, 16.0f};
        float    inv_viewport_size[2] = {1.0f / 16.0f, 1.0f / 16.0f};
        float    dst_rect[4] = {0.0f, 0.0f, 16.0f, 16.0f};
        float    uv_rect[4] = {0.0f, 0.0f, 1.0f, 1.0f};
        float    clip_rect[4] = {};
        float    corner_radius_px = 0.0f;
        float    opacity = 1.0f;
        uint32_t ortho_rot_flip = 0u;
        uint32_t input_pix_fmt = static_cast<uint32_t>(qv::core::PixelFormat::RGBA8);
        uint32_t yuv_matrix = 0u;
        float    is_premultiplied = 0.0f;
        float    is_hdr_scrgb = 0.0f;
        float    paper_white_scrgb = 1.0f;
        float    highlight_uv_rect[4] = {};
        float    outside_dim_alpha = 0.0f;
        float    _pad[3] = {};
    };
    static_assert(sizeof(TestUiTexQuadCb) == 128);

    D3D11_TEXTURE2D_DESC td{};
    td.Width = 2; td.Height = 2; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init_tex{tex_rgba, 8u, 0u};
    ID3D11Texture2D* src_tex = nullptr;
    ID3D11ShaderResourceView* src_srv = nullptr;
    ASSERT_TRUE(SUCCEEDED(dev->CreateTexture2D(&td, &init_tex, &src_tex)));
    ASSERT_TRUE(SUCCEEDED(dev->CreateShaderResourceView(src_tex, nullptr, &src_srv)));

    D3D11_TEXTURE2D_DESC rtd{};
    rtd.Width = 16; rtd.Height = 16; rtd.MipLevels = 1; rtd.ArraySize = 1;
    rtd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rtd.SampleDesc.Count = 1;
    rtd.Usage = D3D11_USAGE_DEFAULT; rtd.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D* rt_tex = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    ASSERT_TRUE(SUCCEEDED(dev->CreateTexture2D(&rtd, nullptr, &rt_tex)));
    ASSERT_TRUE(SUCCEEDED(dev->CreateRenderTargetView(rt_tex, nullptr, &rtv)));

    rtd.Usage = D3D11_USAGE_STAGING; rtd.BindFlags = 0; rtd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* staging = nullptr;
    ASSERT_TRUE(SUCCEEDED(dev->CreateTexture2D(&rtd, nullptr, &staging)));

    D3D11_BUFFER_DESC cbd{sizeof(TestUiTexQuadCb), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    ID3D11Buffer* cb = nullptr;
    ASSERT_TRUE(SUCCEEDED(dev->CreateBuffer(&cbd, nullptr, &cb)));

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11SamplerState* samp = nullptr;
    ASSERT_TRUE(SUCCEEDED(dev->CreateSamplerState(&sd, &samp)));

    std::array<std::array<uint32_t, 4>, 8> signatures{};
    const uint32_t pts[4][2] = {{4u, 4u}, {12u, 4u}, {4u, 12u}, {12u, 12u}};

    for (uint32_t d4 = 0u; d4 < 8u; ++d4) {
        qv::rhi::UberCanvasUniforms u{};
        u.viewport_size[0] = 16.0f; u.viewport_size[1] = 16.0f;
        u.image_size[0] = 2.0f; u.image_size[1] = 2.0f;
        u.zoom_scale = 8.0f;
        u.ortho_rot_flip = d4;
        u.filter_mode = static_cast<uint32_t>(qv::rhi::SampleFilterMode::Point);
        u.input_pix_fmt = static_cast<uint32_t>(qv::core::PixelFormat::RGBA8);
        std::vector<uint8_t> uber_out(16u * 16u * 4u, 0u);
        ASSERT_TRUE(rhi->RenderCanvasToRgba8ForTesting(
            16u, 16u, h_tex, qv::rhi::kInvalidTexture, qv::rhi::kInvalidTexture, nullptr, u, uber_out.data()));

        TestUiTexQuadCb qcb{};
        qcb.ortho_rot_flip = d4;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        ASSERT_TRUE(SUCCEEDED(ctx->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)));
        std::memcpy(mapped.pData, &qcb, sizeof(qcb));
        ctx->Unmap(cb, 0);

        const float clear_col[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        ctx->ClearRenderTargetView(rtv, clear_col);
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        D3D11_VIEWPORT vp{0.0f, 0.0f, 16.0f, 16.0f, 0.0f, 1.0f};
        ctx->RSSetViewports(1, &vp);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->VSSetConstantBuffers(0, 1, &cb);
        ctx->PSSetConstantBuffers(0, 1, &cb);
        ctx->PSSetShaderResources(0, 1, &src_srv);
        ctx->PSSetSamplers(0, 1, &samp);
        ctx->Draw(6, 0);

        ctx->CopyResource(staging, rt_tex);
        ASSERT_TRUE(SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped)));
        for (size_t q = 0; q < 4u; ++q) {
            const uint32_t x = pts[q][0], y = pts[q][1];
            const uint8_t* qp = static_cast<const uint8_t*>(mapped.pData) + y * mapped.RowPitch + x * 4u;
            const uint8_t* up = &uber_out[(y * 16u + x) * 4u];
            EXPECT_NEAR(qp[0], up[0], 2) << "d4=" << d4 << " q=" << q;
            EXPECT_NEAR(qp[1], up[1], 2) << "d4=" << d4 << " q=" << q;
            EXPECT_NEAR(qp[2], up[2], 2) << "d4=" << d4 << " q=" << q;
            signatures[d4][q] = (static_cast<uint32_t>(qp[0]) << 16u) |
                                (static_cast<uint32_t>(qp[1]) << 8u) |
                                static_cast<uint32_t>(qp[2]);
        }
        ctx->Unmap(staging, 0);
    }

    for (uint32_t a = 0u; a < 8u; ++a) {
        for (uint32_t b = a + 1u; b < 8u; ++b) {
            EXPECT_NE(signatures[a], signatures[b]) << "Duplicate D4 state between " << a << " and " << b;
        }
    }

    samp->Release(); cb->Release(); staging->Release(); rtv->Release(); rt_tex->Release();
    src_srv->Release(); src_tex->Release(); ps->Release(); vs->Release();
    ctx->Release(); dev->Release();
    rhi->ReleaseTexture(h_tex);
}

TEST(SdfAtlasTests, GlyphAtlasFlatHashLookupsAcrossHitsMissesGrowthAndCompaction) {
    auto atlas = qv::rhi::CreateCpuGlyphAtlasForTesting(256u, 256u);
    ASSERT_NE(atlas, nullptr);

    std::vector<uint8_t> bmp(12u * 12u, 210u);
    qv::rhi::GlyphQuad quad{};

    // Insert > 64 distinct entries to force flat index_table_ growth/rehash without evicting yet.
    std::vector<qv::rhi::GlyphKey> keys;
    std::vector<std::array<float, 4>> uvs;
    keys.reserve(96u);
    uvs.reserve(96u);
    for (uint32_t i = 0u; i < 96u; ++i) {
        qv::rhi::GlyphKey k{};
        k.font_face_hash = 0x10000000ull + (i & 3u);
        k.glyph_id = 10u + (i >> 2u);
        k.font_size_px_x4 = static_cast<uint16_t>(48u + ((i & 1u) * 8u));
        k.subpixel_bin = static_cast<uint8_t>(i & 3u);
        k.is_cleartype = ((i & 4u) != 0u);
        ASSERT_TRUE(atlas->AcquireGlyphQuad(k, bmp.data(), 12u, 12u, 12u, 0.0f, 0.0f, 0xFFFFFFFFu, quad));
        keys.push_back(k);
        uvs.push_back({quad.uv_rect[0], quad.uv_rect[1], quad.uv_rect[2], quad.uv_rect[3]});
    }
    EXPECT_EQ(atlas->GetStats().miss_count, 96ull);
    EXPECT_EQ(atlas->GetStats().entry_count, 96u);

    // Every inserted key must hit with exact UV rect and zero additional misses.
    const uint64_t hits_before = atlas->GetStats().hit_count;
    for (size_t i = 0; i < keys.size(); ++i) {
        ASSERT_TRUE(atlas->AcquireGlyphQuad(keys[i], bmp.data(), 12u, 12u, 12u, 0.0f, 0.0f, 0xFFFFFFFFu, quad));
        EXPECT_FLOAT_EQ(quad.uv_rect[0], uvs[i][0]);
        EXPECT_FLOAT_EQ(quad.uv_rect[1], uvs[i][1]);
        EXPECT_FLOAT_EQ(quad.uv_rect[2], uvs[i][2]);
        EXPECT_FLOAT_EQ(quad.uv_rect[3], uvs[i][3]);
    }
    EXPECT_EQ(atlas->GetStats().hit_count, hits_before + keys.size());
    EXPECT_EQ(atlas->GetStats().miss_count, 96ull);

    // Keys differing only in subpixel_bin or is_cleartype must miss cleanly (no aliasing).
    qv::rhi::GlyphKey variant = keys[0];
    variant.is_cleartype = !variant.is_cleartype;
    ASSERT_TRUE(atlas->AcquireGlyphQuad(variant, bmp.data(), 12u, 12u, 12u, 0.0f, 0.0f, 0xFFFFFFFFu, quad));
    EXPECT_EQ(atlas->GetStats().miss_count, 97ull);

    // Overflow across multiple frames to trigger repeated LRU compactions and index_table_ rebuilds.
    std::vector<uint8_t> big_bmp(32u * 32u, 180u);
    for (uint32_t i = 1u; i <= 80u; ++i) {
        atlas->BeginFrame();
        qv::rhi::GlyphKey k{0xFEEDFACEull, i, 128u, 0u, false};
        ASSERT_TRUE(atlas->AcquireGlyphQuad(k, big_bmp.data(), 32u, 32u, 32u, 0.0f, 0.0f, 0xFFFFFFFFu, quad));
    }
    EXPECT_GT(atlas->GetStats().eviction_count, 0ull);

    // Most recent glyph must hit after compaction; evicted early glyph must re-insert cleanly.
    const uint64_t hits_after_compact = atlas->GetStats().hit_count;
    qv::rhi::GlyphKey recent{0xFEEDFACEull, 80u, 128u, 0u, false};
    ASSERT_TRUE(atlas->AcquireGlyphQuad(recent, big_bmp.data(), 32u, 32u, 32u, 0.0f, 0.0f, 0xFFFFFFFFu, quad));
    EXPECT_EQ(atlas->GetStats().hit_count, hits_after_compact + 1ull);

    const uint64_t misses_before_reinsert = atlas->GetStats().miss_count;
    ASSERT_TRUE(atlas->AcquireGlyphQuad(keys[0], bmp.data(), 12u, 12u, 12u, 0.0f, 0.0f, 0xFFFFFFFFu, quad));
    EXPECT_EQ(atlas->GetStats().miss_count, misses_before_reinsert + 1ull);
}

TEST(SdfAtlasTests, BlurPyramidReusesDownLevel1AcrossDynamicAndReusedFrames) {
    constexpr uint32_t kW = 256u;
    constexpr uint32_t kH = 128u;
    std::vector<uint8_t> split_bg(static_cast<size_t>(kW) * kH * 4u, 255u);
    for (uint32_t y = 0u; y < kH; ++y) {
        for (uint32_t x = 0u; x < kW; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kW + x) * 4u;
            const bool left = (x < kW / 2u);
            split_bg[idx + 0] = left ? 240u : 20u;
            split_bg[idx + 1] = left ? 40u : 200u;
            split_bg[idx + 2] = left ? 40u : 240u;
            split_bg[idx + 3] = 255u;
        }
    }

    const qv::core::ThemePalette dark_pal{};
    const auto tok = qv::ui::ResolveUiTokens(dark_pal, 1.0f, "en-us", true, 1.0f);
    const qv::rhi::SdfPrimitive panel = tok.BuildSurfacePrimitive(
        qv::ui::SurfaceVariant::FrostedPanel, qv::ui::Rect{64.0f, 24.0f, 128.0f, 80.0f}, 14.0f, 1.0f);

    const qv::rhi::WarpSdfUiFrameSpec seq[3] = {
        {split_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&panel, 1u), 1u, 1.0f, true, 18.0f},
        {split_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&panel, 1u), 1u, 1.0f, true, 18.0f},
        {split_bg.data(), std::span<const qv::rhi::SdfPrimitive>(&panel, 1u), 2u, 1.0f, true, 18.0f},
    };
    std::vector<qv::rhi::WarpSdfUiFrameResult> out;
    ASSERT_TRUE(qv::rhi::RenderSdfUiSequenceOffscreenWarpForTesting(kW, kH, seq, out));
    ASSERT_EQ(out.size(), 3u);
    EXPECT_TRUE(out[0].blur_ran);
    EXPECT_FALSE(out[0].blur_reused);
    EXPECT_FALSE(out[1].blur_ran);
    EXPECT_TRUE(out[1].blur_reused);
    EXPECT_TRUE(out[2].blur_ran);
    EXPECT_EQ(out[0].rgba8, out[1].rgba8);
    EXPECT_EQ(out[0].rgba8, out[2].rgba8);

    // Center pixel on the color seam must show blurred mixing of red/cyan (neither pure left nor pure right).
    const size_t c = (64u * kW + 128u) * 4u;
    EXPECT_GT(out[0].rgba8[c + 0], 50u);
    EXPECT_GT(out[0].rgba8[c + 2], 50u);
}

} // namespace
