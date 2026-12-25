#include "qv_core/theme_system.h"
#include "qv_pal/platform.h"
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/gallery_view.h"
#include "qv_ui/info_panel.h"
#include "qv_ui/ui_tokens.h"
#include <gtest/gtest.h>
#include <cmath>
#include <string>
#include <vector>

namespace {

struct RecordedTextRun {
    std::string text;
    float       x = 0.0f;
    float       y = 0.0f;
    float       max_w = 0.0f;
    float       font_size_px = 0.0f;
};

struct RecordedMeasureCall {
    std::string text;
    float       font_size_px = 0.0f;
};

struct RecordedIconCall {
    std::string icon_id;
    float       x = 0.0f;
    float       y = 0.0f;
    float       size_px = 0.0f;
};

class RecordingSdfUiBatcher final : public qv::rhi::ISdfUiBatcher {
public:
    std::vector<qv::rhi::SdfPrimitive> primitives;
    std::vector<RecordedTextRun>       text_runs;
    mutable std::vector<RecordedMeasureCall> measure_calls;
    std::vector<RecordedIconCall>      icons;

    void Clear() {
        primitives.clear();
        text_runs.clear();
        measure_calls.clear();
        icons.clear();
    }

    void SetGlassBlurEnabled(bool, float) noexcept override {}
    void SetDpiScale(float) noexcept override {}
    void PushPrimitive(const qv::rhi::SdfPrimitive& prim) override { primitives.push_back(prim); }
    void PushGlyphQuad(const qv::rhi::GlyphQuad&) override {}
    void PushTextRun(std::string_view utf8_text, float x, float y, float max_w,
                     float font_size_dip, uint32_t, std::string_view, bool) override {
        text_runs.push_back(RecordedTextRun{std::string(utf8_text), x, y, max_w, font_size_dip});
    }
    float MeasureTextWidthPx(std::string_view utf8_text, float font_size_dip,
                             std::string_view locale_bcp47, bool bold) const noexcept override {
        measure_calls.push_back(RecordedMeasureCall{std::string(utf8_text), font_size_dip});
        return qv::rhi::ISdfUiBatcher::MeasureTextWidthPx(utf8_text, font_size_dip, locale_bcp47, bold);
    }
    bool RegisterVectorIcon(const qv::rhi::IconPathDesc&) override { return true; }
    bool PushVectorIcon(std::string_view icon_id, float x, float y, float size_px, uint32_t) override {
        icons.push_back(RecordedIconCall{std::string(icon_id), x, y, size_px});
        return true;
    }
    uint32_t ActiveGlassCount() const noexcept override { return 0u; }
    uint32_t ActivePrimitiveCount() const noexcept override { return static_cast<uint32_t>(primitives.size()); }
    uint32_t ActiveGlyphCount() const noexcept override { return 0u; }
    void FlushUiPasses(void*) override {}
};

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

TEST(ThemeSystemTests, InfoPanelResolveEffectiveScaleMatchesV6AbsoluteOverrides) {
    qv::ui::InfoPanel panel;
    qv::ui::InfoPanelConfig cfg = panel.Config();

    const float expected_at_2x[6] = {2.0f, 1.0f, 1.25f, 1.50f, 1.75f, 2.00f};
    for (int32_t preset = 0; preset <= 5; ++preset) {
        cfg.scale_preset = preset;
        panel.SetConfig(cfg);
        EXPECT_NEAR(panel.ResolveEffectiveScale(2.0f), expected_at_2x[preset], 1e-4f);
    }

    // Preset 0 follows global 300%, while preset 5 overrides 100% display to exact 200%.
    cfg.scale_preset = 0;
    panel.SetConfig(cfg);
    EXPECT_NEAR(panel.ResolveEffectiveScale(3.0f), 3.0f, 1e-4f);

    cfg.scale_preset = 5;
    panel.SetConfig(cfg);
    EXPECT_NEAR(panel.ResolveEffectiveScale(1.0f), 2.0f, 1e-4f);

    // Compact v6 English abbreviations remain preserved.
    EXPECT_EQ(qv::ui::InfoPanel::LocalizedFieldLabel(qv::ui::Language::ZhCn, "Exp"), "Exp");
    EXPECT_EQ(qv::ui::InfoPanel::LocalizedFieldLabel(qv::ui::Language::JaJp, "W.Bal"), "W.Bal");
}

TEST(ThemeSystemTests, InfoPanelEmitScalesTextIconsAndRowReserveAcrossDpi) {
    qv::ui::InfoPanelData data{};
    data.file_name_utf8 = "landscape_hdr_test_image_2026.avif";
    data.image_width = 3840;
    data.image_height = 2160;
    data.zoom_scale = 1.0f;
    data.file_size_bytes = 4u * 1024u * 1024u;
    data.camera_utf8 = "Sony ILCE-7M4";
    data.exposure_utf8 = "ISO 400 f/8.0 1/60s";
    data.exposure_bias_utf8 = "+0.3 EV";
    data.has_histogram = true;
    data.hist_map_range = 2.0f;
    data.hist_r[128] = 100u;
    data.hist_g[128] = 100u;
    data.hist_b[128] = 100u;

    const qv::core::ThemePalette pal{};
    RecordingSdfUiBatcher batcher;

    // 200% and 300% global scale with preset 0 (Global): Compact and Full text runs + measurements use font_caption_dip * s.
    for (float scale : {2.0f, 3.0f}) {
        const auto tokens = qv::ui::ResolveUiTokens(pal, scale, "en-us", true);
        const float expected_px = tokens.font_caption_dip * scale;

        qv::ui::InfoPanel panel;
        panel.SetMode(qv::ui::InfoPanelMode::Compact);
        batcher.Clear();
        panel.Emit(batcher, tokens, 3840.0f, 2160.0f, 0.0f, data);
        ASSERT_FALSE(batcher.text_runs.empty());
        ASSERT_FALSE(batcher.measure_calls.empty());
        for (const auto& tr : batcher.text_runs) {
            EXPECT_NEAR(tr.font_size_px, expected_px, 1e-3f);
        }
        for (const auto& mc : batcher.measure_calls) {
            EXPECT_NEAR(mc.font_size_px, expected_px, 1e-3f);
        }

        panel.SetMode(qv::ui::InfoPanelMode::Full);
        batcher.Clear();
        panel.Emit(batcher, tokens, 3840.0f, 2160.0f, 0.0f, data);
        ASSERT_GE(batcher.text_runs.size(), 4u);
        ASSERT_FALSE(batcher.measure_calls.empty());
        for (const auto& tr : batcher.text_runs) {
            EXPECT_NEAR(tr.font_size_px, expected_px, 1e-3f);
        }
        for (const auto& mc : batcher.measure_calls) {
            EXPECT_NEAR(mc.font_size_px, expected_px, 1e-3f);
        }
    }

    // Compact mode at InfoPanelScale preset 5 (200%) on a 100% display: '+' and 'x' icons render at 2.0f scale.
    {
        const auto tokens_1x = qv::ui::ResolveUiTokens(pal, 1.0f, "en-us", true);
        qv::ui::InfoPanel panel;
        qv::ui::InfoPanelConfig cfg = panel.Config();
        cfg.scale_preset = 5;
        panel.SetConfig(cfg);
        panel.SetMode(qv::ui::InfoPanelMode::Compact);

        batcher.Clear();
        panel.Emit(batcher, tokens_1x, 1920.0f, 1080.0f, 0.0f, data);
        bool saw_plus = false;
        bool saw_close = false;
        for (const auto& ic : batcher.icons) {
            if (ic.icon_id == "ui.plus") {
                saw_plus = true;
                EXPECT_NEAR(ic.size_px, qv::ui::DpToPx(9.0f, 2.0f), 1e-3f);
            } else if (ic.icon_id == "ui.close") {
                saw_close = true;
                EXPECT_NEAR(ic.size_px, qv::ui::DpToPx(8.5f, 2.0f), 1e-3f);
            }
        }
        EXPECT_TRUE(saw_plus);
        EXPECT_TRUE(saw_close);
        ASSERT_FALSE(batcher.text_runs.empty());
        EXPECT_NEAR(batcher.text_runs[0].font_size_px, tokens_1x.font_caption_dip * 2.0f, 1e-3f);

        // Full mode HDR histogram marker also scales with effective scale 2.0f.
        panel.SetMode(qv::ui::InfoPanelMode::Full);
        batcher.Clear();
        panel.Emit(batcher, tokens_1x, 1920.0f, 1080.0f, 0.0f, data);
        ASSERT_FALSE(batcher.primitives.empty());
        EXPECT_NEAR(batcher.primitives.back().rect[2], qv::ui::DpToPx(1.0f, 2.0f), 1e-3f);
    }

    // Row 0 sits below top-right '-'/'x' buttons (24dp breathing room), so full value_max_w is available
    // without losing 38dp to button reserve; long filenames still truncate cleanly at 300% scale.
    {
        qv::ui::InfoPanel panel;
        qv::ui::InfoPanelData d{};
        d.file_name_utf8 = "ABCDEFGHIJKLMNOP"; // 16 chars -> ~295.7px <= 300px, fits cleanly now
        panel.BuildRows(d, 300.0f, 33.0f, nullptr, 3.0f);
        ASSERT_EQ(panel.Rows().size(), 1u);
        EXPECT_FALSE(panel.Rows()[0].truncated);

        d.file_name_utf8 = "ABCDEFGHIJKLMNOPQR"; // 18 chars -> ~332.6px > 300px, must truncate
        panel.BuildRows(d, 300.0f, 33.0f, nullptr, 3.0f);
        ASSERT_EQ(panel.Rows().size(), 1u);
        EXPECT_TRUE(panel.Rows()[0].truncated);
    }
}

TEST(ThemeSystemTests, GalleryAndFilmstripScaleTextAndHitTestsAtHighDpi) {
    const qv::core::ThemePalette pal{};
    RecordingSdfUiBatcher batcher;

    qv::ui::GalleryItemView item{};
    item.name_utf8 = "kyoto_autumn_temple.jpg";
    item.full_path_utf8 = "D:\\Photos\\Kyoto\\kyoto_autumn_temple.jpg";
    item.ext_upper = "JPG";
    item.format_utf8 = "JPEG";
    item.image_width = 4000;
    item.image_height = 3000;
    item.size_bytes = 3u * 1024u * 1024u;
    item.is_cloud_placeholder = true;

    std::vector<qv::ui::GalleryItemView> items(4, item);
    qv::ui::GalleryDataSource src{};
    src.items = items;
    src.active_nav_index = 0;

    for (float scale : {2.0f, 3.0f}) {
        const auto tokens = qv::ui::ResolveUiTokens(pal, scale, "zh-cn", true);
        const float expected_body_px = tokens.font_body_dip * scale;
        const float expected_caption_px = tokens.font_caption_dip * scale;

        // FullGrid Detail mode with multi-selection: title uses font_body_dip * s; meta, Auto, and selected count use font_caption_dip * s.
        qv::ui::GalleryView gv;
        gv.SetViewStyle(qv::ui::GalleryViewStyle::Detail);
        gv.Open(qv::ui::GalleryMode::FullGrid, 0, 1000u);
        // Ctrl-click first item to enable multi-select count label in bottom bar.
        const float pad = qv::ui::DpToPx(24.0f, scale);
        (void)gv.OnPointerDown(pad + 10.0f, pad + 10.0f, 1010u, true, false, false, 3840.0f, 2160.0f, scale, src);
        ASSERT_EQ(gv.MultiSelectedCount(), 1u);

        batcher.Clear();
        gv.Emit(batcher, tokens, 3840.0f, 2160.0f, src);
        bool saw_title = false;
        bool saw_meta = false;
        bool saw_auto = false;
        bool saw_msel = false;
        const std::string_view auto_lbl = qv::ui::GalleryView::LocalizedAutoLabel(tokens.resolved_language);
        const std::string msel_lbl = qv::ui::GalleryView::FormatSelectedCount(1u, tokens.resolved_language);
        for (const auto& tr : batcher.text_runs) {
            if (tr.text.find("kyoto_autumn") != std::string::npos) {
                saw_title = true;
                EXPECT_NEAR(tr.font_size_px, expected_body_px, 1e-3f);
            } else if (tr.text.find("4000") != std::string::npos) {
                saw_meta = true;
                EXPECT_NEAR(tr.font_size_px, expected_caption_px, 1e-3f);
            } else if (tr.text == auto_lbl) {
                saw_auto = true;
                EXPECT_NEAR(tr.font_size_px, expected_caption_px, 1e-3f);
            } else if (tr.text == msel_lbl) {
                saw_msel = true;
                EXPECT_NEAR(tr.font_size_px, expected_caption_px, 1e-3f);
            }
        }
        EXPECT_TRUE(saw_title);
        EXPECT_TRUE(saw_meta);
        EXPECT_TRUE(saw_auto);
        EXPECT_TRUE(saw_msel);

        // Empty state uses font_body_dip * s.
        qv::ui::GalleryDataSource empty_src{};
        batcher.Clear();
        gv.Emit(batcher, tokens, 3840.0f, 2160.0f, empty_src);
        bool saw_empty = false;
        const std::string_view empty_lbl = qv::ui::GalleryView::LocalizedEmptyState(tokens.resolved_language);
        for (const auto& tr : batcher.text_runs) {
            if (tr.text == empty_lbl) {
                saw_empty = true;
                EXPECT_NEAR(tr.font_size_px, expected_body_px, 1e-3f);
            }
        }
        EXPECT_TRUE(saw_empty);

        // Filmstrip Cloud badge uses font_caption_dip * s.
        gv.Open(qv::ui::GalleryMode::Filmstrip, 0, 1020u);
        batcher.Clear();
        gv.Emit(batcher, tokens, 3840.0f, 2160.0f, src);
        bool saw_cloud = false;
        const std::string_view cloud_lbl = qv::ui::GalleryView::LocalizedCloudBadge(tokens.resolved_language);
        for (const auto& tr : batcher.text_runs) {
            if (tr.text == cloud_lbl) {
                saw_cloud = true;
                EXPECT_NEAR(tr.font_size_px, expected_caption_px, 1e-3f);
            }
        }
        EXPECT_TRUE(saw_cloud);
    }

    // 300% FullGrid checkbox hit-test: clicking inside rendered checkbox (18..66px from cell origin) toggles multi-select.
    {
        const float s = 3.0f;
        const float pad = qv::ui::DpToPx(24.0f, s);
        qv::ui::GalleryView gv;
        gv.SetViewStyle(qv::ui::GalleryViewStyle::Grid);
        gv.Open(qv::ui::GalleryMode::FullGrid, 0, 2000u);

        // Click at (42, 42) inside cell 0 — center of rendered checkbox [18..66] and well past unscaled 26px.
        const auto act = gv.OnPointerDown(pad + 42.0f, pad + 42.0f, 2010u, false, false, false, 3840.0f, 2160.0f, s, src);
        EXPECT_TRUE(act.consumed);
        EXPECT_EQ(gv.MultiSelectedCount(), 1u);
        EXPECT_TRUE(gv.IsMultiSelected(0u));
    }

    // 300% Filmstrip thumbnail bottom-half hit-test hits item 0 accurately.
    {
        const float s = 3.0f;
        qv::ui::GalleryView gv;
        gv.Open(qv::ui::GalleryMode::Filmstrip, 0, 3000u);
        const float strip_h = gv.FilmstripHeightPx(3840.0f, 2160.0f, s, 0u, 0u);
        const float top_m = qv::ui::DpToPx(qv::ui::GalleryView::kFilmstripTopMarginDp, s);
        const float outer_x = qv::ui::DpToPx(10.0f, s);
        const float side_margin = outer_x + qv::ui::DpToPx(40.0f, s);
        // Bottom edge of cell 0 sits near strip_h - gap - 8dp; click in the lower quarter of cell 0.
        const float pref_cell_dp = std::clamp(gv.Config().filmstrip_height_dp, 80.0f, 300.0f);
        const float cell_dp = qv::ui::FilmstripPolicy::ComputeAdaptiveCellDp(pref_cell_dp, 3840.0f, 2160.0f, s, 0u, 0u);
        const float cell_px = qv::ui::DpToPx(cell_dp, s);
        const float gap_px = std::max(qv::ui::DpToPx(8.0f, s), std::floor(cell_px * 0.10f + 0.5f));
        const float cell_y = top_m + gap_px + qv::ui::DpToPx(4.0f, s);
        ASSERT_LT(cell_y + cell_px, strip_h);

        // Click 2px above the bottom of cell 0 (would miss if HitTestFilmstripItem used unscaled DpToPx(4, 1)).
        const float cx = side_margin + cell_px * 0.5f;
        const float cy = cell_y + cell_px - 2.0f;
        const auto down = gv.OnPointerDown(cx, cy, 3010u, false, false, false, 3840.0f, 2160.0f, s, src);
        EXPECT_TRUE(down.consumed);
        const auto act = gv.OnPointerUp(cx, cy, 3020u, 3840.0f, 2160.0f, s, src);
        EXPECT_TRUE(act.consumed);
        EXPECT_EQ(act.open_index, 0);
    }
}

} // namespace
