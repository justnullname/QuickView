#include "qv_pal/platform.h"
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/debug_hud.h"
#include <gtest/gtest.h>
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

} // namespace
