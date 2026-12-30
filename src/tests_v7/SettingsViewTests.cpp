#include "qv_core/config_store.h"
#include "qv_core/hotkey_table.h"
#include "qv_core/mouse_gesture_table.h"
#include "qv_core/input_arbiter.h"
#include "qv_core/theme_system.h"
#include "qv_ui/settings_schema.h"
#include "qv_ui/settings_view.h"
#include "qv_ui/ui_root.h"
#include "qv_ui/ui_tokens.h"
#include "qv_ui/widgets.h"
#include <gtest/gtest.h>
#include <cmath>
#include <string>
#include <vector>

namespace {

using namespace qv::ui;

constexpr uint32_t kVkTab = 0x09u;
constexpr uint32_t kVkReturn = 0x0Du;
constexpr uint32_t kVkEscape = 0x1Bu;

class SpyBatcher final : public qv::rhi::ISdfUiBatcher {
public:
    void SetGlassBlurEnabled(bool, float) noexcept override {}
    void SetDpiScale(float) noexcept override {}
    void PushPrimitive(const qv::rhi::SdfPrimitive& prim) override { prims.push_back(prim); }
    void PushGlyphQuad(const qv::rhi::GlyphQuad&) override {}
    void PushTextRun(std::string_view text, float, float, float, float, uint32_t,
                     std::string_view, bool) override {
        texts.emplace_back(text);
    }
    bool RegisterVectorIcon(const qv::rhi::IconPathDesc&) override { return true; }
    bool PushVectorIcon(std::string_view icon_id, float, float, float, uint32_t) override {
        icons.emplace_back(icon_id);
        return true;
    }
    uint32_t ActiveGlassCount() const noexcept override {
        uint32_t n = 0u;
        for (const auto& p : prims) if (p.glass_strength > 0.01f) ++n;
        return n;
    }
    uint32_t ActivePrimitiveCount() const noexcept override { return static_cast<uint32_t>(prims.size()); }
    uint32_t ActiveGlyphCount() const noexcept override { return static_cast<uint32_t>(texts.size()); }
    void FlushUiPasses(void*) override {}

    std::vector<qv::rhi::SdfPrimitive> prims;
    std::vector<std::string>           texts;
    std::vector<std::string>           icons;
};

UiTokens MakeTokens(const qv::core::AppConfig& cfg, std::string_view locale = "en-us", float dpi = 1.0f) {
    qv::core::SystemThemeSnapshot sys{};
    sys.system_is_dark = true;
    sys.accent_argb8 = 0xFF0078D7u;
    return BuildUiTokens(cfg, sys, dpi, locale, 1.0f);
}

const SettingControlDesc* FindByKey(std::string_view json_key) {
    for (const auto& d : GetSettingsSchema()) {
        if (d.json_key == json_key) return &d;
    }
    return nullptr;
}

TEST(SettingsViewTests, SevenSectionsAndConditionalVisibility) {
    EXPECT_EQ(GetSettingsSections().size(), 7u);
    qv::core::ConfigStore store;
    auto& cfg = store.Config();

    const auto* glass_preset = FindByKey("glass.preset");
    const auto* glass_refract = FindByKey("glass.refraction");
    const auto* check_updates = FindByKey("general.check_updates");
    const auto* plugins_empty = FindByKey("plugins.status");
    const auto* plugins_auto = FindByKey("general.auto_update_plugins");
    ASSERT_NE(glass_preset, nullptr);
    ASSERT_NE(glass_refract, nullptr);
    ASSERT_NE(check_updates, nullptr);
    ASSERT_NE(plugins_empty, nullptr);
    ASSERT_NE(plugins_auto, nullptr);

    // Crystal / Frosted hide custom glass sliders; Custom reveals them.
    cfg.glass_enabled = true;
    cfg.glass_preset = 0;
    EXPECT_TRUE(IsSettingVisible(*glass_preset, cfg, 0u));
    EXPECT_FALSE(IsSettingVisible(*glass_refract, cfg, 0u));
    cfg.glass_preset = 1;
    EXPECT_FALSE(IsSettingVisible(*glass_refract, cfg, 0u));
    cfg.glass_preset = 2;
    EXPECT_TRUE(IsSettingVisible(*glass_refract, cfg, 0u));

    // Glass disabled hides preset & custom sliders.
    cfg.glass_enabled = false;
    EXPECT_FALSE(IsSettingVisible(*glass_preset, cfg, 0u));
    EXPECT_FALSE(IsSettingVisible(*glass_refract, cfg, 0u));

    // MSIX hides check_updates.
    cfg.msix_packaged = false;
    EXPECT_TRUE(IsSettingVisible(*check_updates, cfg, 0u));
    cfg.msix_packaged = true;
    EXPECT_FALSE(IsSettingVisible(*check_updates, cfg, 0u));

    // Zero Cognitive Bloat: uninstalled plugins stay hidden.
    EXPECT_TRUE(IsSettingVisible(*plugins_empty, cfg, 0u));
    EXPECT_FALSE(IsSettingVisible(*plugins_auto, cfg, 0u));
    EXPECT_FALSE(IsSettingVisible(*plugins_empty, cfg, 2u));
    EXPECT_TRUE(IsSettingVisible(*plugins_auto, cfg, 2u));

    // Single visual GestureWheelEditor replaces legacy 4+8 stacked dropdowns; 26 HotkeyBind rows present.
    int wheel_editors = 0, hotkey_rows = 0, legacy_gw_dropdowns = 0;
    for (const auto& d : GetSettingsSchema()) {
        if (d.kind == SettingControlKind::GestureWheelEditor) ++wheel_editors;
        if (d.kind == SettingControlKind::HotkeyBind) ++hotkey_rows;
        if (d.json_key == "controls.gesture_wheel_actions4" ||
            d.json_key == "controls.gesture_wheel_actions8") ++legacy_gw_dropdowns;
    }
    EXPECT_EQ(wheel_editors, 1);
    EXPECT_EQ(hotkey_rows, 26);
    EXPECT_EQ(legacy_gw_dropdowns, 0);
}

TEST(SettingsViewTests, FourChannelEightLanguageLiveSearchAndCaseFolding) {
    const auto* refract = FindByKey("glass.refraction");
    const auto* dwell = FindByKey("gallery.dwell_time");
    ASSERT_NE(refract, nullptr);
    ASSERT_NE(dwell, nullptr);

    // Channel 1: active language CJK label.
    EXPECT_TRUE(MatchesSettingsSearch(*refract, Language::ZhCn, "折射"));
    EXPECT_TRUE(MatchesSettingsSearch(*dwell, Language::ZhCn, "画廊"));

    // Channel 2: Cyrillic case folding (uppercase query matches mixed-case Russian label).
    EXPECT_TRUE(MatchesSettingsSearch(*refract, Language::RuRu, "ПРЕЛОМЛЕНИЕ"));
    EXPECT_TRUE(MatchesSettingsSearch(*refract, Language::RuRu, "СТЕКЛО"));

    // Channel 3: English canonical label even under Chinese UI.
    EXPECT_TRUE(MatchesSettingsSearch(*refract, Language::ZhCn, "refraction"));

    // Channel 4: JSON config key.
    EXPECT_TRUE(MatchesSettingsSearch(*refract, Language::JaJp, "glass.refraction"));
    EXPECT_TRUE(MatchesSettingsSearch(*dwell, Language::DeDe, "gallery.dwell_time"));

    // Latin-1 case folding helper check.
    EXPECT_EQ(FoldSettingsCodepoint(0x00C9u), 0x00E9u); // É -> é
    EXPECT_EQ(FoldSettingsCodepoint(0x00DCu), 0x00FCu); // Ü -> ü
    EXPECT_EQ(FoldSettingsCodepoint(0x0401u), 0x0451u); // Ё -> ё

    // Non-matching token returns false.
    EXPECT_FALSE(MatchesSettingsSearch(*refract, Language::EnUs, "xyznonexistent"));
}

TEST(SettingsViewTests, CanonicalAmbientCloudZeroGlassOnGlassAndNarrowRail) {
    qv::core::ConfigStore store;
    const auto tokens = MakeTokens(store.Config(), "en-us", 1.0f);
    SettingsView sv;
    sv.Open(SettingsSection::Appearance);

    SpyBatcher spy;
    sv.Emit(spy, tokens, 1280.0f, 800.0f, store.Config());

    // Strictly 1 glass surface (outer AmbientCloud modal island) -> ZERO glass-on-glass!
    EXPECT_EQ(spy.ActiveGlassCount(), 1u);

    // ZERO SubCard fog primitives inside SettingsView.
    int subcard_matches = 0;
    for (const auto& p : spy.prims) {
        if (p.glass_strength <= 0.01f && p.fill_rgba8 == tokens.layer_fill_alt && p.fill_rgba8 != 0u) {
            ++subcard_matches;
        }
    }
    EXPECT_EQ(subcard_matches, 0);

    const Rect panel = sv.ComputePanelRect(1280.0f, 800.0f, 1.0f);
    const auto expected = tokens.BuildSurfacePrimitive(SurfaceVariant::AmbientCloud, panel, 16.0f, 1.0f);
    bool found_match = false;
    for (const auto& p : spy.prims) {
        if (p.glass_strength > 0.01f) {
            EXPECT_NEAR(p.blur_mix, expected.blur_mix, 1e-4f);
            EXPECT_NEAR(p.refraction_px, expected.refraction_px, 1e-4f);
            EXPECT_NEAR(p.specular_alpha, expected.specular_alpha, 1e-4f);
            EXPECT_EQ(p.fill_rgba8, expected.fill_rgba8);
            EXPECT_EQ(p.border_width, 0.0f);
            found_match = true;
        }
    }
    EXPECT_TRUE(found_match);

    // Narrow viewport collapses sidebar cleanly without crashing.
    SpyBatcher narrow_spy;
    sv.Emit(narrow_spy, tokens, 480.0f, 520.0f, store.Config());
    EXPECT_EQ(narrow_spy.ActiveGlassCount(), 1u);
}

TEST(SettingsViewTests, EscPriorityChainImeContainmentAndCtrlF) {
    qv::core::ConfigStore store;
    const auto tokens = MakeTokens(store.Config(), "zh-cn", 1.0f);
    SettingsView sv;
    sv.Open(SettingsSection::General);

    // Ctrl+F focuses search bar.
    auto r = sv.OnKeyDown('F', qv::core::MOD_CTRL, tokens, store.Config());
    EXPECT_TRUE(r.consumed);
    EXPECT_EQ(sv.ActiveTextField(), &sv.SearchField());
    EXPECT_TRUE(sv.SearchField().IsFocused());

    // IME composing absorbs Esc without clearing or closing!
    sv.SearchField().SetText("折");
    sv.SearchField().SetComposition("she", 3u);
    r = sv.OnKeyDown(kVkEscape, 0u, tokens, store.Config());
    EXPECT_TRUE(r.consumed);
    EXPECT_FALSE(r.closed);
    EXPECT_TRUE(sv.IsOpen());
    EXPECT_EQ(sv.SearchField().Text(), "折");

    // End composition: Esc #1 clears text, Esc #2 blurs search, Esc #3 closes Settings!
    sv.SearchField().ClearComposition();
    r = sv.OnKeyDown(kVkEscape, 0u, tokens, store.Config());
    EXPECT_FALSE(r.closed);
    EXPECT_TRUE(sv.SearchField().Text().empty());
    EXPECT_TRUE(sv.SearchField().IsFocused());

    r = sv.OnKeyDown(kVkEscape, 0u, tokens, store.Config());
    EXPECT_FALSE(r.closed);
    EXPECT_FALSE(sv.SearchField().IsFocused());
    EXPECT_EQ(sv.ActiveTextField(), nullptr);

    r = sv.OnKeyDown(kVkEscape, 0u, tokens, store.Config());
    EXPECT_TRUE(r.closed);
    EXPECT_FALSE(sv.IsOpen());
}

TEST(SettingsViewTests, SliderInlineNumericEditAndPerRowReset) {
    qv::core::ConfigStore store;
    auto& cfg = store.Config();
    cfg.glass_enabled = true;
    cfg.glass_preset = 2; // Custom so glass.refraction slider is visible
    cfg.glass_refraction = 1.0f;

    const auto tokens = MakeTokens(cfg, "en-us", 1.0f);
    SettingsView sv;
    sv.Open(SettingsSection::Appearance);
    // Filter to glass.refraction so row position is deterministic inside viewport.
    sv.SearchField().SetText("glass.refraction");
    SpyBatcher spy;
    sv.Emit(spy, tokens, 1280.0f, 800.0f, cfg);

    // Row geometry: content_y = panel.y + kTopBarDp(52) + pad_y(10) = panel.y + 62; y_cur starts +4 => center = +66 + 21.
    const Rect panel = sv.ComputePanelRect(1280.0f, 800.0f, 1.0f);
    const float row_cy = panel.y + SettingsView::kTopBarDp + 10.0f + 4.0f + SettingsView::kRowHeightDp * 0.5f;
    const float ctrl_right = panel.Right() - 22.0f - 10.0f - 8.0f; // pad_x + sb_track_w + row_right_pad
    const float ctrl_left = ctrl_right - 244.0f;
    const float body_x = (ctrl_left + ctrl_right) * 0.5f;

    // Left 22dp stepper decreases value by step (0.05).
    auto pd_l = sv.OnPointerDown(ctrl_left + 10.0f, row_cy, 1280.0f, 800.0f, tokens, cfg);
    EXPECT_TRUE(pd_l.config_changed);
    EXPECT_NEAR(cfg.glass_refraction, 0.95f, 1e-4f);

    // Right 22dp stepper increases value by step (0.05).
    auto pd_r = sv.OnPointerDown(ctrl_right - 10.0f, row_cy, 1280.0f, 800.0f, tokens, cfg);
    EXPECT_TRUE(pd_r.config_changed);
    EXPECT_NEAR(cfg.glass_refraction, 1.00f, 1e-4f);

    // Drag body >= 4px scrubs live without entering inline edit.
    (void)sv.OnPointerDown(body_x, row_cy, 1280.0f, 800.0f, tokens, cfg);
    auto pm = sv.OnPointerMove(body_x + 30.0f, row_cy, 1280.0f, 800.0f, tokens, cfg);
    EXPECT_TRUE(pm.config_changed);
    EXPECT_FALSE(sv.IsInlineEditing());
    (void)sv.OnPointerUp(&cfg);
    EXPECT_FALSE(sv.IsInlineEditing());

    // Click body without drag -> MouseUp(&cfg) opens inline numeric TextField inside pill.
    (void)sv.OnPointerDown(body_x, row_cy, 1280.0f, 800.0f, tokens, cfg);
    auto pu = sv.OnPointerUp(&cfg);
    EXPECT_TRUE(pu.consumed);
    EXPECT_TRUE(sv.IsInlineEditing());
    EXPECT_NE(sv.ActiveTextField(), nullptr);

    // Enter out-of-range value "9.5" -> commits clamped to 1.50!
    sv.ActiveTextField()->SetText("9.5");
    auto pk = sv.OnKeyDown(kVkReturn, 0u, tokens, cfg);
    EXPECT_TRUE(pk.config_changed);
    EXPECT_FALSE(sv.IsInlineEditing());
    EXPECT_NEAR(cfg.glass_refraction, 1.5f, 1e-4f);

    // Per-row reset restores glass.refraction to default without touching glass_preset.
    const auto* refract = FindByKey("glass.refraction");
    ASSERT_NE(refract, nullptr);
    EXPECT_TRUE(refract->is_modified(cfg));
    refract->reset_default(cfg);
    EXPECT_FALSE(refract->is_modified(cfg));
    EXPECT_EQ(cfg.glass_preset, 2);
}

TEST(SettingsViewTests, SegmentedGlassAccentHighlightPillSliderAndCtrlTab) {
    qv::core::ConfigStore store;
    auto& cfg = store.Config();
    cfg.glass_enabled = true;
    const auto tokens = MakeTokens(cfg, "zh-cn", 1.0f);
    ASSERT_TRUE(tokens.glass_enabled);

    // DrawSegmentedControl renders modern 2dp-inset solid accent capsule without candy gloss stripe.
    SpyBatcher seg_spy;
    std::string_view items[] = {"Hover", "Click"};
    widgets::SegmentedOpts so{};
    so.items = items;
    so.selected_index = 1;
    widgets::DrawSegmentedControl(seg_spy, tokens, Rect{0.0f, 0.0f, 200.0f, 26.0f}, so);
    bool found_accent_inset = false;
    bool found_candy_gloss = false;
    for (const auto& p : seg_spy.prims) {
        if (p.fill_rgba8 == 0x28FFFFFFu) found_candy_gloss = true;
        if (p.fill_rgba8 == tokens.accent) {
            EXPECT_NEAR(p.rect[0], 102.0f, 0.5f);
            EXPECT_NEAR(p.rect[1], 2.0f, 0.5f);
            EXPECT_NEAR(p.rect[2], 96.0f, 0.5f);
            EXPECT_NEAR(p.rect[3], 22.0f, 0.5f);
            found_accent_inset = true;
        }
    }
    EXPECT_TRUE(found_accent_inset);
    EXPECT_FALSE(found_candy_gloss);

    // DrawPillSlider emits hover stepper icons when hovered and not editing.
    SpyBatcher ps_spy;
    widgets::PillSliderOpts ps{};
    ps.value_01 = 0.5f;
    ps.value_text = "1.00";
    ps.hovered = true;
    ps.sub_hover = 1;
    widgets::DrawPillSlider(ps_spy, tokens, Rect{0.0f, 0.0f, 236.0f, 26.0f}, ps);
    EXPECT_GE(ps_spy.icons.size(), 2u);
    EXPECT_EQ(ps_spy.icons[0], "nav.prev");
    EXPECT_EQ(ps_spy.icons[1], "nav.next");

    // Ctrl+Tab / Ctrl+Shift+Tab cycles sections cleanly and clears search.
    SettingsView sv;
    sv.Open(SettingsSection::General);
    sv.SearchField().SetText("glass");
    auto r = sv.OnKeyDown(kVkTab, qv::core::MOD_CTRL, tokens, cfg);
    EXPECT_TRUE(r.consumed);
    EXPECT_EQ(sv.ActiveSection(), SettingsSection::Appearance);
    EXPECT_TRUE(sv.SearchField().Text().empty());

    (void)sv.OnKeyDown(kVkTab, qv::core::MOD_CTRL | qv::core::MOD_SHIFT, tokens, cfg);
    EXPECT_EQ(sv.ActiveSection(), SettingsSection::General);
    (void)sv.OnKeyDown(kVkTab, qv::core::MOD_CTRL | qv::core::MOD_SHIFT, tokens, cfg);
    EXPECT_EQ(sv.ActiveSection(), SettingsSection::System);

    // Schema label/control fixes: SortDirection & 2-way Segmented expand trigger.
    const auto* sort_dir = FindByKey("general.sort_ascending");
    ASSERT_NE(sort_dir, nullptr);
    EXPECT_EQ(sort_dir->label_id, StringId::Settings_Label_SortDirection);
    EXPECT_EQ(GetString(Language::ZhCn, sort_dir->label_id), "排序方向");

    const auto* expand = FindByKey("gallery.expand_on_click_only");
    ASSERT_NE(expand, nullptr);
    EXPECT_EQ(expand->kind, SettingControlKind::Segmented);
    EXPECT_EQ(expand->option_count, 2u);
}

TEST(SettingsViewTests, GlassCapOpaqueDropdownAndSidebarSpringDormancy) {
    qv::core::ConfigStore store;
    auto& cfg = store.Config();
    cfg.glass_enabled = true;
    const auto tokens = MakeTokens(cfg, "en-us", 1.0f);

    SettingsView sv;
    sv.Open(SettingsSection::General);
    SpyBatcher idle_spy;
    sv.Emit(idle_spy, tokens, 1280.0f, 800.0f, cfg);
    // Idle Settings emits strictly 1 glass primitive (AmbientCloud only).
    EXPECT_EQ(idle_spy.ActiveGlassCount(), 1u);

    // Hover sidebar item 2 -> spring droplet activates, converges, and returns false (dormant).
    const Rect panel = sv.ComputePanelRect(1280.0f, 800.0f, 1.0f);
    const float sb_x = panel.x + 12.0f + 60.0f;
    const float sb_y2 = panel.y + 12.0f + 52.0f + 45.0f * 2.0f + 20.0f;
    (void)sv.OnPointerMove(sb_x, sb_y2, 1280.0f, 800.0f, tokens, cfg);
    EXPECT_TRUE(sv.Update(16u, 1.0f, true));
    SpyBatcher hov_spy;
    sv.Emit(hov_spy, tokens, 1280.0f, 800.0f, cfg);
    EXPECT_LE(hov_spy.ActiveGlassCount(), 3u);
    EXPECT_GE(hov_spy.ActiveGlassCount(), 2u);
    bool dormant = false;
    for (uint64_t t = 32u; t < 2000u; t += 16u) {
        if (!sv.Update(t, 1.0f, true)) { dormant = true; break; }
    }
    EXPECT_TRUE(dormant);
    EXPECT_FALSE(sv.NeedsAnimTick());

    // Open language dropdown (first interactive row under General header) -> opaque alpha >= 0xF5.
    const float row_cy = panel.y + SettingsView::kTopBarDp + 10.0f + 4.0f +
                         SettingsView::kHeaderHeightDp + 6.0f + SettingsView::kRowHeightDp * 0.5f;
    const float dd_x = panel.Right() - 22.0f - 10.0f - 8.0f - 100.0f;
    (void)sv.OnPointerDown(dd_x, row_cy, 1280.0f, 800.0f, tokens, cfg);
    ASSERT_TRUE(sv.IsDropdownOpen());
    SpyBatcher dd_spy;
    sv.Emit(dd_spy, tokens, 1280.0f, 800.0f, cfg);
    EXPECT_LE(dd_spy.ActiveGlassCount(), 3u);
    bool found_opaque_popup = false;
    for (const auto& p : dd_spy.prims) {
        if (p.glass_strength <= 0.01f && p.shadow_sigma >= 8.0f && ((p.fill_rgba8 >> 24u) & 0xFFu) >= 0xF5u) {
            found_opaque_popup = true;
        }
    }
    EXPECT_TRUE(found_opaque_popup);
}

TEST(SettingsViewTests, Round2FinalTokensTooltipsSingleBorderAndAudit) {
    qv::core::ConfigStore store;
    auto& cfg = store.Config();
    qv::core::SystemThemeSnapshot sys{};
    sys.system_is_dark = true;
    sys.accent_argb8 = 0xFF0078D7u;

    // 1. BuildUiTokens honors window_border_accent_mode (0=System ColorPrevalence, 1=Accent, 2=Off DWMWA_COLOR_DEFAULT=0).
    qv::core::ThemePalette pal0{}, pal1{}, pal2{};
    cfg.window_border_accent_mode = 0;
    const auto tok0 = BuildUiTokens(cfg, sys, 1.0f, "en-us", 1.0f, nullptr, &pal0);
    cfg.window_border_accent_mode = 1;
    (void)BuildUiTokens(cfg, sys, 1.0f, "en-us", 1.0f, nullptr, &pal1);
    cfg.window_border_accent_mode = 2;
    (void)BuildUiTokens(cfg, sys, 1.0f, "en-us", 1.0f, nullptr, &pal2);
    EXPECT_EQ(pal0.window_border, 0u); // ColorPrevalence=false -> DWMWA_COLOR_DEFAULT
    EXPECT_EQ(pal1.window_border, sys.accent_argb8);
    EXPECT_EQ(pal2.window_border, 0u); // Off -> DWMWA_COLOR_DEFAULT (native neutral border)
    EXPECT_NE(pal1.window_border, pal2.window_border);

    // 2. Full-pill ModalDroplet uses pure semicircle squircle_n == 2.0f, zero drop shadow; rounded card uses 4.0f.
    const auto pill_dp = tok0.BuildSurfacePrimitive(SurfaceVariant::ModalDroplet, Rect{0, 0, 200, 26}, 13.0f, 1.0f);
    EXPECT_FLOAT_EQ(pill_dp.squircle_n, 2.0f);
    EXPECT_FLOAT_EQ(pill_dp.shadow_sigma, 0.0f);
    EXPECT_FLOAT_EQ(pill_dp.shadow_alpha, 0.0f);
    const auto card_dp = tok0.BuildSurfacePrimitive(SurfaceVariant::ModalDroplet, Rect{0, 0, 200, 80}, 10.0f, 1.0f);
    EXPECT_FLOAT_EQ(card_dp.squircle_n, 4.0f);
    EXPECT_FLOAT_EQ(card_dp.shadow_sigma, 0.0f);

    // 3. Curated v6 parity controls exist with conditional visibility; hollow switches are hidden.
    EXPECT_NE(FindByKey("theme.window_border_accent_mode"), nullptr);
    EXPECT_NE(FindByKey("glass.tint_mode"), nullptr);
    EXPECT_NE(FindByKey("glass.custom_tint"), nullptr);
    EXPECT_NE(FindByKey("view.bg_color_rgba8"), nullptr);
    EXPECT_NE(FindByKey("gallery.trigger_area_height"), nullptr);
    EXPECT_NE(FindByKey("gallery.min_size"), nullptr);
    EXPECT_NE(FindByKey("image.hdr_spline_knee"), nullptr);
    EXPECT_NE(FindByKey("image.hdr_desat_threshold"), nullptr);
    EXPECT_NE(FindByKey("image.hdr_max_desat"), nullptr);
    EXPECT_EQ(FindByKey("view.canvas_show_grid"), nullptr);
    EXPECT_EQ(FindByKey("controls.disable_edge_nav_in_compare"), nullptr);
    EXPECT_EQ(FindByKey("image.pair_raw_jpeg"), nullptr);
    EXPECT_EQ(FindByKey("image.auto_rotate"), nullptr);
    EXPECT_EQ(FindByKey("image.force_raw_decode"), nullptr);
    EXPECT_EQ(FindByKey("controls.fsr_sharpness"), nullptr);
    EXPECT_EQ(FindByKey("general.nav_traverse"), nullptr);
    EXPECT_EQ(FindByKey("general.nav_cross_sibling"), nullptr);
    EXPECT_EQ(FindByKey("general.sort_archives_by_name_asc"), nullptr);

    // 4. Hovered CycleDropdown emits a single clean shadow-free flat pill (zero glass bevel glare / zero drop shadow).
    cfg.glass_enabled = true;
    const auto tokens = MakeTokens(cfg, "en-us", 1.0f);
    SettingsView sv;
    sv.Open(SettingsSection::General);
    const Rect panel = sv.ComputePanelRect(1280.0f, 800.0f, 1.0f);
    const float row_cy = panel.y + SettingsView::kTopBarDp + 10.0f + 4.0f +
                         SettingsView::kHeaderHeightDp + 6.0f + SettingsView::kRowHeightDp * 0.5f;
    const float dd_x = panel.Right() - 22.0f - 10.0f - 8.0f - 100.0f;
    SpyBatcher dd_spy;
    sv.Emit(dd_spy, tokens, 1280.0f, 800.0f, cfg);
    (void)sv.OnPointerMove(dd_x, row_cy, 1280.0f, 800.0f, tokens, cfg);
    dd_spy.prims.clear();
    sv.Emit(dd_spy, tokens, 1280.0f, 800.0f, cfg);
    int bordered_dd_glass = 0, bordered_dd_flat = 0;
    for (const auto& p : dd_spy.prims) {
        if (std::fabs(p.rect[1] - (row_cy - 13.0f)) < 1.5f &&
            std::fabs(p.rect[2] - 244.0f) < 1.0f && std::fabs(p.rect[3] - 26.0f) < 1.0f &&
            p.border_width > 0.5f) {
            EXPECT_FLOAT_EQ(p.shadow_sigma, 0.0f);
            if (p.glass_strength > 0.01f) ++bordered_dd_glass;
            else ++bordered_dd_flat;
        }
    }
    EXPECT_EQ(bordered_dd_glass, 0);
    EXPECT_EQ(bordered_dd_flat, 1);

    // 5. (i) info badge & per-row reset hover tooltips emit SolidUtility tooltip primitives.
    cfg.glass_ambient_dimmer = false;
    cfg.rounded_corners = false; // modified from default true -> reset button visible
    sv.Open(SettingsSection::Appearance);
    sv.SearchField().SetText("theme.rounded_corners");
    SpyBatcher tip_spy;
    sv.Emit(tip_spy, tokens, 1280.0f, 800.0f, cfg);
    EXPECT_NE(std::find(tip_spy.icons.begin(), tip_spy.icons.end(), "view.info"), tip_spy.icons.end());
    EXPECT_NE(std::find(tip_spy.icons.begin(), tip_spy.icons.end(), "transform.rotate_left"), tip_spy.icons.end());

    // Hover the per-row reset button center.
    const float tip_row_cy = panel.y + SettingsView::kTopBarDp + 10.0f + 4.0f + SettingsView::kRowHeightDp * 0.5f;
    const float reset_cx = panel.Right() - 22.0f - 10.0f - 8.0f - 42.0f - 6.0f - 11.0f;
    (void)sv.OnPointerMove(reset_cx, tip_row_cy, 1280.0f, 800.0f, tokens, cfg);
    tip_spy.prims.clear(); tip_spy.texts.clear();
    sv.Emit(tip_spy, tokens, 1280.0f, 800.0f, cfg);
    const std::string_view restore_txt = GetString(Language::EnUs, StringId::Settings_Action_Restore);
    EXPECT_NE(std::find(tip_spy.texts.begin(), tip_spy.texts.end(), restore_txt), tip_spy.texts.end());

    // Hover the (i) info badge right after "Rounded Corners" label.
    const float info_cx = panel.x + 12.0f + 212.0f + 22.0f + 8.0f + 100.0f;
    // Sweep across label+info zone until tooltip text appears.
    bool saw_info_tooltip = false;
    const std::string_view expected_tip = GetString(Language::EnUs, StringId::Settings_Tooltip_RoundedCorners);
    for (float sx = panel.x + 12.0f + 212.0f + 30.0f; sx < reset_cx - 10.0f; sx += 8.0f) {
        (void)sv.OnPointerMove(sx, tip_row_cy, 1280.0f, 800.0f, tokens, cfg);
        tip_spy.texts.clear();
        sv.Emit(tip_spy, tokens, 1280.0f, 800.0f, cfg);
        if (std::find(tip_spy.texts.begin(), tip_spy.texts.end(), expected_tip) != tip_spy.texts.end()) {
            saw_info_tooltip = true;
            break;
        }
    }
    EXPECT_TRUE(saw_info_tooltip);
    (void)info_cx;

    // 6. Toggle switch ONLY toggles when clicking inside ctrl_rect (NOT blank row / label / info badge!).
    const bool before_rounded = cfg.rounded_corners;
    const float label_x = panel.x + 12.0f + 212.0f + 40.0f;
    auto miss_click = sv.OnPointerDown(label_x, tip_row_cy, 1280.0f, 800.0f, tokens, cfg);
    EXPECT_FALSE(miss_click.config_changed);
    EXPECT_EQ(cfg.rounded_corners, before_rounded);
    const float toggle_cx = panel.Right() - 22.0f - 10.0f - 8.0f - 21.0f;
    auto hit_click = sv.OnPointerDown(toggle_cx, tip_row_cy, 1280.0f, 800.0f, tokens, cfg);
    EXPECT_TRUE(hit_click.config_changed);
    EXPECT_NE(cfg.rounded_corners, before_rounded);
}

TEST(SettingsViewTests, ExclusiveOverlayAndConfirmDialogStaySynchronized) {
    UiRoot root;
    auto arbiter = qv::core::CreateInputArbiter();
    root.Settings().Open(SettingsSection::System);
    root.SyncModalOverlayState(1000u, arbiter.get());
    EXPECT_TRUE(root.IsExclusiveOverlayOpen());
    EXPECT_TRUE(root.HasVisibleUi(nullptr, 1.0f));

    bool confirmed = false;
    ConfirmDialogView::OpenDesc desc{};
    desc.title_utf8 = "Reset?";
    desc.message_utf8 = "Confirm reset.";
    desc.danger = true;
    desc.user_ctx = &confirmed;
    desc.on_result = [](void* c, bool ok) { *static_cast<bool*>(c) = ok; };
    root.OpenConfirmDialog(desc, 1100u, arbiter.get());
    EXPECT_TRUE(root.ConfirmDialog().IsOpen());
    EXPECT_TRUE(root.IsExclusiveOverlayOpen());

    // Confirm closes dialog, Settings stays open -> exclusive overlay remains true!
    (void)root.HandleKeyDown(kVkReturn, 1200u, 1280.0f, 800.0f, 1.0f, nullptr, arbiter.get());
    EXPECT_TRUE(confirmed);
    EXPECT_FALSE(root.ConfirmDialog().IsOpen());
    EXPECT_TRUE(root.Settings().IsOpen());
    EXPECT_TRUE(root.IsExclusiveOverlayOpen());

    // Closing Settings clears exclusive overlay & arms 350ms click-through guard.
    root.Settings().Close();
    root.SyncModalOverlayState(1300u, arbiter.get());
    EXPECT_FALSE(root.IsExclusiveOverlayOpen());
}

TEST(SettingsViewTests, HotkeyRecorderCaptureEscConflictUnbindAndReset) {
    qv::core::ConfigStore store;
    auto& cfg = store.Config();
    const auto tokens = MakeTokens(cfg, "en-us", 1.0f);
    SettingsView sv;
    sv.Open(SettingsSection::Controls);
    sv.SearchField().SetText("hotkeys.core.view.fullscreen");
    SpyBatcher spy;
    sv.Emit(spy, tokens, 1280.0f, 800.0f, cfg);

    const Rect panel = sv.ComputePanelRect(1280.0f, 800.0f, 1.0f);
    const float row_cy = panel.y + SettingsView::kTopBarDp + 10.0f + 4.0f + SettingsView::kRowHeightDp * 0.5f;
    const float add_cx = panel.Right() - 22.0f - 10.0f - 8.0f - 12.0f; // trailing 24dp '+' pill

    // 1. Click '+' enters capture mode; modifier-only keys keep waiting.
    (void)sv.OnPointerDown(add_cx, row_cy, 1280.0f, 800.0f, tokens, cfg);
    EXPECT_TRUE(sv.IsCapturingHotkey());
    auto r = sv.OnKeyDown(qv::core::kVkShift, qv::core::MOD_SHIFT, tokens, cfg);
    EXPECT_TRUE(r.consumed);
    EXPECT_TRUE(sv.IsCapturingHotkey());

    // 2. Esc cancels capture ONLY without closing Settings!
    r = sv.OnKeyDown(kVkEscape, 0u, tokens, cfg);
    EXPECT_TRUE(r.consumed);
    EXPECT_FALSE(r.closed);
    EXPECT_TRUE(sv.IsOpen());
    EXPECT_FALSE(sv.IsCapturingHotkey());

    // 3. Capture 'R' -> ADDS 2nd combo while keeping F11; strips 'R' from rotate_right & shows conflict hint!
    (void)sv.OnPointerDown(add_cx, row_cy, 1280.0f, 800.0f, tokens, cfg);
    r = sv.OnKeyDown('R', 0u, tokens, cfg);
    EXPECT_TRUE(r.config_changed);
    EXPECT_FALSE(sv.IsCapturingHotkey());
    EXPECT_EQ(qv::core::ResolveHotkeyAction(cfg.hotkey_rules, qv::core::kVkF11, 0u), "core.view.fullscreen");
    EXPECT_EQ(qv::core::ResolveHotkeyAction(cfg.hotkey_rules, 'R', 0u), "core.view.fullscreen");
    EXPECT_EQ(qv::core::FindHotkeyRuleByAction(cfg.hotkey_rules, "core.transform.rotate_right")->vk, 0u);
    spy.texts.clear();
    sv.Emit(spy, tokens, 1280.0f, 800.0f, cfg);
    EXPECT_NE(std::find(spy.texts.begin(), spy.texts.end(),
                        GetString(Language::EnUs, StringId::Settings_Hotkey_Conflict)), spy.texts.end());

    // 4. Clicking the rightmost binding chip ('R') removes ONLY 'R' and preserves F11!
    const float r_chip_cx = panel.Right() - 22.0f - 10.0f - 8.0f - 24.0f - 4.0f - 12.0f;
    r = sv.OnPointerDown(r_chip_cx, row_cy, 1280.0f, 800.0f, tokens, cfg);
    EXPECT_TRUE(r.config_changed);
    EXPECT_EQ(qv::core::ResolveHotkeyAction(cfg.hotkey_rules, 'R', 0u), "");
    EXPECT_EQ(qv::core::ResolveHotkeyAction(cfg.hotkey_rules, qv::core::kVkF11, 0u), "core.view.fullscreen");

    // 5. Backspace during capture unbinds all bindings to vk == 0.
    sv.Emit(spy, tokens, 1280.0f, 800.0f, cfg);
    (void)sv.OnPointerDown(add_cx, row_cy, 1280.0f, 800.0f, tokens, cfg);
    r = sv.OnKeyDown(qv::core::kVkBack, 0u, tokens, cfg);
    EXPECT_TRUE(r.config_changed);
    EXPECT_EQ(qv::core::FindHotkeyRuleByAction(cfg.hotkey_rules, "core.view.fullscreen")->vk, 0u);

    // 6. Per-row reset button restores F11.
    sv.Emit(spy, tokens, 1280.0f, 800.0f, cfg);
    const float content_x = panel.x + 12.0f + 212.0f + 22.0f;
    const float content_w = panel.Right() - 22.0f - 10.0f - content_x;
    const float ctrl_w = std::min(290.0f, std::max(140.0f, content_w * 0.54f));
    const float reset_cx = panel.Right() - 22.0f - 10.0f - 8.0f - ctrl_w - 6.0f - 11.0f;
    r = sv.OnPointerDown(reset_cx, row_cy, 1280.0f, 800.0f, tokens, cfg);
    EXPECT_TRUE(r.config_changed);
    EXPECT_EQ(qv::core::FindHotkeyRuleByAction(cfg.hotkey_rules, "core.view.fullscreen")->vk, qv::core::kVkF11);

    // 7. Multi-row Shortcuts tab: clicking the FIRST hotkey row's binding chip removes THAT row's key
    //    (regression guard against shared single-row chip rect overwrite!).
    sv.SearchField().Clear();
    sv.SetControlsSubTab(2);
    spy.prims.clear(); spy.texts.clear();
    sv.Emit(spy, tokens, 1280.0f, 800.0f, cfg);
    // Row 0 is "Restore Default Hotkeys" ActionButton; Row 1 is first HotkeyBind ("core.sys.help", default F1).
    const float sub_content_y = panel.y + SettingsView::kTopBarDp + 10.0f + 28.0f + 10.0f + 4.0f;
    const float first_hk_cy = sub_content_y + SettingsView::kRowHeightDp * 1.5f;
    const float f1_chip_cx = panel.Right() - 22.0f - 10.0f - 8.0f - 24.0f - 4.0f - 14.0f;
    ASSERT_EQ(qv::core::ResolveHotkeyAction(cfg.hotkey_rules, qv::core::kVkF1, 0u), "core.sys.help");
    r = sv.OnPointerDown(f1_chip_cx, first_hk_cy, 1280.0f, 800.0f, tokens, cfg);
    EXPECT_TRUE(r.config_changed);
    EXPECT_EQ(qv::core::ResolveHotkeyAction(cfg.hotkey_rules, qv::core::kVkF1, 0u), "");

    // 8. Restore Default Hotkeys action button emits SettingsActionId::ResetHotkeys.
    sv.SearchField().SetText("hotkeys.reset");
    sv.Emit(spy, tokens, 1280.0f, 800.0f, cfg);
    const float btn_cx = panel.Right() - 22.0f - 10.0f - 8.0f - 62.0f;
    r = sv.OnPointerDown(btn_cx, row_cy, 1280.0f, 800.0f, tokens, cfg);
    EXPECT_EQ(r.action_id, SettingsActionId::ResetHotkeys);
}

TEST(SettingsViewTests, VisualGestureWheelEditorWedgesHoverDropdownAndRightClear) {
    qv::core::ConfigStore store;
    auto& cfg = store.Config();
    cfg.gesture_wheel_mode = 0; // 4-way
    const auto tokens = MakeTokens(cfg, "en-us", 1.0f);
    SettingsView sv;
    sv.Open(SettingsSection::Controls);
    sv.SearchField().SetText("controls.gesture_wheel_editor");

    SpyBatcher spy;
    sv.Emit(spy, tokens, 1280.0f, 800.0f, cfg);
    // Strictly 1 glass surface (outer AmbientCloud); ZERO extra glass surfaces inside wheel editor!
    EXPECT_EQ(spy.ActiveGlassCount(), 1u);
    int segments = 0;
    for (const auto& p : spy.prims) if (p.smin_k == -2.0f) ++segments;
    EXPECT_EQ(segments, 4);

    // Hover Up sector (center + (0, -64dp)) -> analytic wedge (smin_k == -1.0f) appears!
    const Rect panel = sv.ComputePanelRect(1280.0f, 800.0f, 1.0f);
    const float content_x = panel.x + 12.0f + 212.0f + 22.0f;
    const float content_w = panel.Right() - 22.0f - 10.0f - content_x;
    const float wheel_cx = content_x + content_w * 0.5f;
    const float wheel_cy = panel.y + SettingsView::kTopBarDp + 10.0f + 4.0f + 122.0f;
    (void)sv.OnPointerMove(wheel_cx, wheel_cy - 64.0f, 1280.0f, 800.0f, tokens, cfg);
    EXPECT_EQ(sv.HoveredWheelSector(), 0);
    spy.prims.clear();
    sv.Emit(spy, tokens, 1280.0f, 800.0f, cfg);
    int wedges = 0;
    for (const auto& p : spy.prims) if (p.smin_k == -1.0f) ++wedges;
    EXPECT_EQ(wedges, 1);

    // Left-click Up sector opens opaque dropdown; Return commits selection.
    (void)sv.OnPointerDown(wheel_cx, wheel_cy - 64.0f, 1280.0f, 800.0f, tokens, cfg);
    EXPECT_EQ(sv.OpenWheelSlot(), 0);
    EXPECT_TRUE(sv.IsDropdownOpen());
    auto r = sv.OnKeyDown(0x28u /*VK_DOWN*/, 0u, tokens, cfg);
    EXPECT_TRUE(r.needs_redraw);
    r = sv.OnKeyDown(kVkReturn, 0u, tokens, cfg);
    EXPECT_TRUE(r.config_changed);
    EXPECT_EQ(sv.OpenWheelSlot(), -1);
    EXPECT_NE(cfg.gesture_wheel_actions4[0], "core.view.fullscreen");

    // Right-click Up sector clears it to empty (Unbound).
    r = sv.OnPointerDown(wheel_cx, wheel_cy - 64.0f, 1280.0f, 800.0f, tokens, cfg, false, true);
    EXPECT_TRUE(r.config_changed);
    EXPECT_TRUE(cfg.gesture_wheel_actions4[0].empty());

    // 8-way mode emits 8 radial divider segments.
    cfg.gesture_wheel_mode = 1;
    spy.prims.clear();
    sv.Emit(spy, tokens, 1280.0f, 800.0f, cfg);
    segments = 0;
    for (const auto& p : spy.prims) if (p.smin_k == -2.0f) ++segments;
    EXPECT_EQ(segments, 8);

    // Dropdown wheel scrolling: open 23-option wheel dropdown -> OnWheel scrolls without closing!
    (void)sv.OnPointerDown(wheel_cx, wheel_cy - 64.0f, 1280.0f, 800.0f, tokens, cfg);
    ASSERT_TRUE(sv.IsDropdownOpen());
    const int32_t off0 = sv.DropdownScrollOffset();
    (void)sv.OnWheel(wheel_cx, wheel_cy, -1.0f, 1280.0f, 800.0f, tokens, cfg);
    EXPECT_TRUE(sv.IsDropdownOpen());
    EXPECT_GT(sv.DropdownScrollOffset(), off0);
    // Close dropdown cleanly via Esc; right-clicking outside panel must NEVER close Settings!
    (void)sv.OnKeyDown(kVkEscape, 0u, tokens, cfg);
    EXPECT_FALSE(sv.IsDropdownOpen());
    auto r_out = sv.OnPointerDown(5.0f, 5.0f, 1280.0f, 800.0f, tokens, cfg, false, true);
    EXPECT_FALSE(r_out.closed);
    EXPECT_TRUE(sv.IsOpen());

    // Controls 4-way subtabs partition Mouse Gestures / Radial Wheel / Shortcuts / Behavior cleanly.
    // Also verify zero "None" clutter pills and localized Chinese labels on Mouse Gestures tab!
    sv.SearchField().Clear();
    sv.SetControlsSubTab(0);
    spy.prims.clear(); spy.texts.clear();
    sv.Emit(spy, tokens, 1280.0f, 800.0f, cfg);
    EXPECT_EQ(spy.ActiveGlassCount(), 1u);
    EXPECT_NE(std::find(spy.texts.begin(), spy.texts.end(),
                        GetString(Language::EnUs, StringId::Settings_Gesture_Add)), spy.texts.end());
    EXPECT_EQ(std::find(spy.texts.begin(), spy.texts.end(), "None"), spy.texts.end());
    const auto zh_tok = MakeTokens(cfg, "zh-cn", 1.0f);
    SpyBatcher zh_spy;
    sv.Emit(zh_spy, zh_tok, 1280.0f, 800.0f, cfg);
    EXPECT_NE(std::find(zh_spy.texts.begin(), zh_spy.texts.end(),
                        GetString(Language::ZhCn, StringId::MouseTrig_LeftDrag)), zh_spy.texts.end());
    EXPECT_NE(std::find(zh_spy.texts.begin(), zh_spy.texts.end(),
                        GetString(Language::ZhCn, StringId::MouseAct_WindowDrag)), zh_spy.texts.end());
    EXPECT_EQ(std::find(zh_spy.texts.begin(), zh_spy.texts.end(),
                        GetString(Language::ZhCn, StringId::MouseMod_None)), zh_spy.texts.end());

    // Preset dropdown switches Default -> StandardViewer; Add Gesture appends rule; Reset restores Default.
    const float sub_y = panel.y + SettingsView::kTopBarDp + 10.0f + 28.0f + 10.0f + 4.0f;
    const float bar_cy = sub_y + 19.0f;
    (void)sv.OnPointerDown(content_x + 60.0f, bar_cy, 1280.0f, 800.0f, tokens, cfg);
    EXPECT_TRUE(sv.IsGestureDropdownOpen());
    EXPECT_TRUE(sv.OnKeyDown(0x28u /*VK_DOWN*/, 0u, tokens, cfg).needs_redraw);
    auto pr = sv.OnKeyDown(kVkReturn, 0u, tokens, cfg);
    EXPECT_TRUE(pr.config_changed);
    EXPECT_EQ(qv::core::DetectMouseGesturePreset(cfg.mouse_gestures), 1);

    const size_t before_add = cfg.mouse_gestures.size();
    const float add_btn_cx = panel.Right() - 22.0f - 10.0f - 8.0f - 52.0f;
    EXPECT_TRUE(sv.OnPointerDown(add_btn_cx, bar_cy, 1280.0f, 800.0f, tokens, cfg).config_changed);
    EXPECT_EQ(cfg.mouse_gestures.size(), before_add + 1u);

    const float reset_btn_cx = panel.Right() - 22.0f - 10.0f - 8.0f - 104.0f - 6.0f - 49.0f;
    EXPECT_TRUE(sv.OnPointerDown(reset_btn_cx, bar_cy, 1280.0f, 800.0f, tokens, cfg).config_changed);
    EXPECT_EQ(qv::core::DetectMouseGesturePreset(cfg.mouse_gestures), 0);

    sv.SetControlsSubTab(1);
    spy.prims.clear();
    sv.Emit(spy, tokens, 1280.0f, 800.0f, cfg);
    int wheel_divs_sub1 = 0;
    for (const auto& p : spy.prims) if (p.smin_k == -2.0f) ++wheel_divs_sub1;
    EXPECT_EQ(wheel_divs_sub1, 8);

    sv.SetControlsSubTab(2);
    spy.texts.clear();
    sv.Emit(spy, tokens, 1280.0f, 800.0f, cfg);
    EXPECT_NE(std::find(spy.texts.begin(), spy.texts.end(),
                        GetString(Language::EnUs, StringId::Settings_Hotkey_Restore)), spy.texts.end());

    sv.SetControlsSubTab(3);
    spy.texts.clear();
    sv.Emit(spy, tokens, 1280.0f, 800.0f, cfg);
    EXPECT_NE(std::find(spy.texts.begin(), spy.texts.end(),
                        GetString(Language::EnUs, StringId::Settings_Label_WheelZoomMode)), spy.texts.end());
}

} // namespace
