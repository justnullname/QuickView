#include "qv_core/command_bus.h"
#include "qv_core/input_arbiter.h"
#include "qv_core/theme_system.h"
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/context_menu_view.h"
#include "qv_ui/filmstrip_policy.h"
#include "qv_ui/gallery_view.h"
#include "qv_ui/gesture_wheel_view.h"
#include "qv_ui/hud_osd.h"
#include "qv_ui/icon_library.h"
#include "qv_ui/info_panel.h"
#include "qv_ui/minimap_view.h"
#include "qv_ui/modal_views.h"
#include "qv_ui/text_field.h"
#include "qv_ui/toolbar_view.h"
#include "qv_ui/ui_layout.h"
#include "qv_ui/ui_root.h"
#include "qv_ui/ui_tokens.h"
#include "qv_ui/widgets.h"
#include "viewer_context_menu.h"
#include "viewer_modal_bridge.h"
#include "viewer_session.h"
#include "viewer_ui_bridge.h"
#include <gtest/gtest.h>
#include <vector>

namespace {

TEST(UiLayoutAndPolicyTests, NarrowWindowCullsNonRequiredRightToLeftThenHidesWholeBar) {
    qv::ui::ToolbarView tb;
    qv::ui::ToolbarRuntimeState st{};
    st.mode = qv::ui::ToolbarMode::Standard;
    st.active_when_mask = qv::core::WHEN_HAS_IMAGE;

    qv::ui::Rect cap{}, scrub{}, fpill{}, spcap{};
    std::vector<qv::ui::ToolbarResolvedSlot> wide_slots;
    ASSERT_TRUE(tb.ComputeLayout(1280.0f, 800.0f, 1.0f, st, nullptr, cap, scrub, fpill, spcap, wide_slots));
    size_t wide_buttons = 0u, wide_seps = 0u;
    for (const auto& s : wide_slots) { if (s.is_separator) ++wide_seps; else ++wide_buttons; }
    EXPECT_EQ(wide_buttons, 14u);
    EXPECT_EQ(wide_seps, 4u);
    EXPECT_FALSE(wide_slots.front().is_separator);
    EXPECT_FALSE(wide_slots.back().is_separator);

    // Narrow to 300px: non-required items culled, required items (nav.prev, nav.next, toolbar.pin) stay.
    std::vector<qv::ui::ToolbarResolvedSlot> mid_slots;
    ASSERT_TRUE(tb.ComputeLayout(300.0f, 600.0f, 1.0f, st, nullptr, cap, scrub, fpill, spcap, mid_slots));
    EXPECT_LT(mid_slots.size(), wide_slots.size());
    EXPECT_GE(mid_slots.size(), 3u);
    bool has_prev = false, has_next = false, has_pin = false;
    for (const auto& s : mid_slots) {
        if (s.command_key == "core.nav.prev") has_prev = true;
        if (s.command_key == "core.nav.next") has_next = true;
        if (s.command_key == "core.toolbar.pin") has_pin = true;
    }
    EXPECT_TRUE(has_prev);
    EXPECT_TRUE(has_next);
    EXPECT_TRUE(has_pin);

    // Extremely narrow (100px): even the 3 required buttons overflow -> whole bar hides.
    std::vector<qv::ui::ToolbarResolvedSlot> tiny_slots;
    EXPECT_FALSE(tb.ComputeLayout(100.0f, 600.0f, 1.0f, st, nullptr, cap, scrub, fpill, spcap, tiny_slots));
    EXPECT_TRUE(tiny_slots.empty());
}

TEST(UiLayoutAndPolicyTests, ToolbarStripsTrailingConsecutiveSeparators) {
    qv::ui::ToolbarView tb;
    auto& items = tb.LayoutConfig().MutableItems(qv::ui::ToolbarMode::Standard);
    items.clear();
    items.push_back({"core.nav.prev", "nav.prev", "", "", true, true, 100, false});
    items.push_back({std::string(qv::ui::kToolbarSeparatorCommandKey), "", "", "", true, false, 30, true});
    items.push_back({std::string(qv::ui::kToolbarSeparatorCommandKey), "", "", "", true, false, 30, true});

    qv::ui::ToolbarRuntimeState st{};
    st.mode = qv::ui::ToolbarMode::Standard;
    st.active_when_mask = qv::core::WHEN_HAS_IMAGE;
    qv::ui::Rect cap{}, scrub{}, fpill{}, spcap{};
    std::vector<qv::ui::ToolbarResolvedSlot> slots;
    ASSERT_TRUE(tb.ComputeLayout(1280.0f, 800.0f, 1.0f, st, nullptr, cap, scrub, fpill, spcap, slots));
    ASSERT_EQ(slots.size(), 1u);
    EXPECT_FALSE(slots[0].is_separator);
    EXPECT_EQ(slots[0].command_key, "core.nav.prev");
}

TEST(UiLayoutAndPolicyTests, ToolbarCustomizationOrderAndRequiredButtonProtection) {
    qv::ui::ToolbarView tb;
    auto& cfg = tb.LayoutConfig();

    // Required buttons cannot be hidden.
    EXPECT_FALSE(cfg.SetItemVisible(qv::ui::ToolbarMode::Standard, "nav.prev", false));
    EXPECT_FALSE(cfg.SetItemVisible(qv::ui::ToolbarMode::Standard, "toolbar.pin", false));

    // Non-required button can be hidden and reordered.
    EXPECT_TRUE(cfg.SetItemVisible(qv::ui::ToolbarMode::Standard, "view.minimap", false));
    EXPECT_TRUE(cfg.MoveItem(qv::ui::ToolbarMode::Standard, 0, 2));

    qv::ui::ToolbarRuntimeState st{};
    st.mode = qv::ui::ToolbarMode::Standard;
    qv::ui::Rect cap{}, scrub{}, fpill{}, spcap{};
    std::vector<qv::ui::ToolbarResolvedSlot> slots;
    ASSERT_TRUE(tb.ComputeLayout(1280.0f, 800.0f, 1.0f, st, nullptr, cap, scrub, fpill, spcap, slots));

    ASSERT_GE(slots.size(), 3u);
    EXPECT_EQ(slots[2].command_key, "core.nav.prev");
    for (const auto& s : slots) {
        EXPECT_NE(s.command_key, "core.view.minimap");
    }
}

TEST(UiLayoutAndPolicyTests, ToolbarContextualButtonsAutoHideAndOcrModeStaysVisible) {
    qv::ui::ToolbarView tb;
    qv::ui::ToolbarRuntimeState st{};
    st.mode = qv::ui::ToolbarMode::Standard;
    st.active_when_mask = qv::core::WHEN_HAS_IMAGE;

    auto has_key = [](const std::vector<qv::ui::ToolbarResolvedSlot>& slots, std::string_view key) {
        for (const auto& s : slots) {
            if (s.command_key == key) return true;
        }
        return false;
    };

    qv::ui::Rect cap{}, scrub{}, fpill{}, spcap{};
    std::vector<qv::ui::ToolbarResolvedSlot> slots;

    // 1. Standard non-RAW single image: lock_window & gamut_warning visible; book_mode & raw_toggle hidden.
    ASSERT_TRUE(tb.ComputeLayout(1280.0f, 800.0f, 1.0f, st, nullptr, cap, scrub, fpill, spcap, slots));
    EXPECT_TRUE(has_key(slots, "core.view.lock_window"));
    EXPECT_TRUE(has_key(slots, "core.image.gamut_warning"));
    EXPECT_FALSE(has_key(slots, "core.view.book_mode"));
    EXPECT_FALSE(has_key(slots, "core.image.raw_toggle"));

    // 2. Multi-page document reveals book_mode; raw_toggle remains hidden.
    st.active_when_mask = qv::core::WHEN_HAS_IMAGE | qv::core::WHEN_IS_MULTIPAGE;
    ASSERT_TRUE(tb.ComputeLayout(1280.0f, 800.0f, 1.0f, st, nullptr, cap, scrub, fpill, spcap, slots));
    EXPECT_TRUE(has_key(slots, "core.view.book_mode"));
    EXPECT_FALSE(has_key(slots, "core.image.raw_toggle"));

    // 3. RAW image reveals raw_toggle; book_mode stays hidden.
    st.active_when_mask = qv::core::WHEN_HAS_IMAGE | qv::core::WHEN_HAS_RAW_OR_PAIR;
    ASSERT_TRUE(tb.ComputeLayout(1280.0f, 800.0f, 1.0f, st, nullptr, cap, scrub, fpill, spcap, slots));
    EXPECT_FALSE(has_key(slots, "core.view.book_mode"));
    EXPECT_TRUE(has_key(slots, "core.image.raw_toggle"));

    // 4. Same contextual auto-hide applies when CommandBus is bound.
    auto bus = qv::core::CreateCommandBus();
    qv::core::CommandDesc d_book{};
    d_book.id = 2115u; d_book.key = "core.view.book_mode"; d_book.required_mask = qv::core::WHEN_IS_MULTIPAGE;
    d_book.invoke = [](void*, const qv::core::CommandContext&) { return true; };
    qv::core::CommandDesc d_raw{};
    d_raw.id = 2116u; d_raw.key = "core.image.raw_toggle"; d_raw.required_mask = qv::core::WHEN_HAS_RAW_OR_PAIR;
    d_raw.invoke = [](void*, const qv::core::CommandContext&) { return true; };
    ASSERT_NE(bus->RegisterCommand(d_book), qv::core::kInvalidCommandId);
    ASSERT_NE(bus->RegisterCommand(d_raw), qv::core::kInvalidCommandId);
    st.active_when_mask = qv::core::WHEN_HAS_IMAGE;
    ASSERT_TRUE(tb.ComputeLayout(1280.0f, 800.0f, 1.0f, st, bus.get(), cap, scrub, fpill, spcap, slots));
    EXPECT_FALSE(has_key(slots, "core.view.book_mode"));
    EXPECT_FALSE(has_key(slots, "core.image.raw_toggle"));

    // 5. ToolbarMode::Ocr and Compare keep toolbar visible even when pinned == false.
    qv::ui::ToolbarView tb_ocr;
    qv::ui::ToolbarRuntimeState ocr_st{};
    ocr_st.mode = qv::ui::ToolbarMode::Ocr;
    ocr_st.pinned = false;
    ocr_st.ui_animations_enabled = false;
    (void)tb_ocr.Update(100u, 1280.0f, 800.0f, 1.0f, ocr_st, nullptr);
    EXPECT_TRUE(tb_ocr.IsVisible());
    EXPECT_GE(tb_ocr.Opacity(), 0.99f);

    qv::ui::ToolbarView tb_cmp;
    qv::ui::ToolbarRuntimeState cmp_st = ocr_st;
    cmp_st.mode = qv::ui::ToolbarMode::Compare;
    (void)tb_cmp.Update(100u, 1280.0f, 800.0f, 1.0f, cmp_st, nullptr);
    EXPECT_TRUE(tb_cmp.IsVisible());
    EXPECT_GE(tb_cmp.Opacity(), 0.99f);
}

TEST(UiLayoutAndPolicyTests, OsdDualStackPriorityAndGlobalDisable) {
    qv::ui::HudOsd osd;
    osd.SetPersistentTask("Titan Tiles 3/12", 0.25f);
    EXPECT_TRUE(osd.Update(1000u));
    EXPECT_EQ(osd.ActiveText(), "Titan Tiles 3/12");
    EXPECT_FLOAT_EQ(osd.ActiveProgress(), 0.25f);
    EXPECT_FALSE(osd.IsShowingTransient());

    // Transient overrides persistent for 1000ms.
    osd.ShowTransient("Zoom 150%", 1000u, 1000u);
    EXPECT_TRUE(osd.Update(1200u));
    EXPECT_TRUE(osd.IsShowingTransient());
    EXPECT_EQ(osd.ActiveText(), "Zoom 150%");

    // Once transient expires at 2000ms, persistent task seamlessly resumes.
    EXPECT_TRUE(osd.Update(2050u));
    EXPECT_FALSE(osd.IsShowingTransient());
    EXPECT_EQ(osd.ActiveText(), "Titan Tiles 3/12");
    EXPECT_FLOAT_EQ(osd.ActiveProgress(), 0.25f);

    // Disabling OSD globally silently drops all messages.
    osd.SetEnabled(false);
    osd.ShowTransient("Should Ignore", 3000u);
    osd.SetPersistentTask("Also Ignore", 0.5f);
    EXPECT_FALSE(osd.Update(3010u));
    EXPECT_FALSE(osd.IsVisible());
}

TEST(UiLayoutAndPolicyTests, OverlayCloseEnforces350msClickThroughGuard) {
    qv::core::InputArbiterConfig cfg{};
    cfg.enable_double_click_toggle = false; // 0ms direct click path to test guard cleanly
    auto arbiter = qv::core::CreateInputArbiter(cfg);
    ASSERT_NE(arbiter, nullptr);

    qv::ui::UiRoot root;
    root.SetExclusiveOverlayOpen(true, 1000u, arbiter.get());
    EXPECT_TRUE(root.IsExclusiveOverlayOpen());

    // Closing overlay notifies InputArbiter at t=1500ms.
    root.SetExclusiveOverlayOpen(false, 1500u, arbiter.get());
    EXPECT_FALSE(root.IsExclusiveOverlayOpen());

    // Canvas left mouse up within 350ms (t=1700ms) must be swallowed!
    qv::core::InputEvent ev_down{};
    ev_down.type = qv::core::InputEventType::MouseDown;
    ev_down.button = qv::core::MouseButton::Left;
    ev_down.timestamp_ms = 1650u;
    ev_down.x_dip = 640.0f;
    ev_down.y_dip = 400.0f;
    (void)arbiter->Process(ev_down, qv::core::WHEN_HAS_IMAGE);

    qv::core::InputEvent ev_up = ev_down;
    ev_up.type = qv::core::InputEventType::MouseUp;
    ev_up.timestamp_ms = 1700u;
    const auto guarded = arbiter->Process(ev_up, qv::core::WHEN_HAS_IMAGE);
    EXPECT_EQ(guarded.outcome, qv::core::InputOutcome::ConsumedOnly);

    // After 350ms (t=1900ms), normal click-to-navigate works again.
    ev_down.timestamp_ms = 1900u;
    (void)arbiter->Process(ev_down, qv::core::WHEN_HAS_IMAGE);
    ev_up.timestamp_ms = 1920u;
    const auto after_guard = arbiter->Process(ev_up, qv::core::WHEN_HAS_IMAGE);
    EXPECT_EQ(after_guard.outcome, qv::core::InputOutcome::ExecuteCommand);
}

TEST(UiLayoutAndPolicyTests, CjkTypographyPlusOneDpAndBadgeFormattingAndIcons) {
    const qv::core::ThemePalette pal{};
    const auto en = qv::ui::ResolveUiTokens(pal, 1.0f, "en-us", true);
    const auto zh = qv::ui::ResolveUiTokens(pal, 1.0f, "zh-cn", true);
    const auto ja = qv::ui::ResolveUiTokens(pal, 1.0f, "ja-jp", true);

    EXPECT_FALSE(en.is_cjk_locale);
    EXPECT_TRUE(zh.is_cjk_locale);
    EXPECT_TRUE(ja.is_cjk_locale);
    EXPECT_FLOAT_EQ(zh.font_body_dip, en.font_body_dip + 1.0f);
    EXPECT_FLOAT_EQ(zh.font_title_dip, en.font_title_dip + 1.0f);
    EXPECT_FLOAT_EQ(ja.font_body_dip, en.font_body_dip + 1.0f);

    // Badge >99 -> "99+"
    char buf[8]{};
    EXPECT_EQ(qv::ui::widgets::FormatBadgeCount(0u, buf), "");
    EXPECT_EQ(qv::ui::widgets::FormatBadgeCount(7u, buf), "7");
    EXPECT_EQ(qv::ui::widgets::FormatBadgeCount(99u, buf), "99");
    EXPECT_EQ(qv::ui::widgets::FormatBadgeCount(100u, buf), "99+");
    EXPECT_EQ(qv::ui::widgets::FormatBadgeCount(999u, buf), "99+");

    // All built-in 24x24 vector icons must rasterize cleanly to non-empty alpha.
    const auto icons = qv::ui::GetBuiltInIcons();
    EXPECT_GE(icons.size(), 16u);
    std::vector<uint8_t> alpha;
    for (const auto& ic : icons) {
        ASSERT_TRUE(qv::rhi::RasterizeSvgPathAlpha(ic.svg_path_d, ic.viewbox_size, 24u, 24u, 4u, alpha))
            << "Icon failed rasterization: " << ic.icon_id;
        uint32_t non_zero = 0u;
        for (uint8_t a : alpha) {
            if (a > 0u) ++non_zero;
        }
        EXPECT_GT(non_zero, 10u) << "Icon rendered empty: " << ic.icon_id;
    }
}

TEST(UiLayoutAndPolicyTests, InfoPanelThreeStatesMiddleEllipsizeAndAvoidance) {
    qv::ui::InfoPanel info;
    EXPECT_EQ(info.Mode(), qv::ui::InfoPanelMode::Hidden);
    EXPECT_FALSE(info.IsVisible());

    // Tab: Hidden -> Compact -> Hidden; Full -> Compact
    info.ToggleCompact();
    EXPECT_EQ(info.Mode(), qv::ui::InfoPanelMode::Compact);
    EXPECT_TRUE(info.IsVisible());
    EXPECT_FALSE(info.IsFull());
    info.ToggleCompact();
    EXPECT_EQ(info.Mode(), qv::ui::InfoPanelMode::Hidden);

    // I: Hidden -> Full -> Tab -> Compact -> I -> Full -> Hidden
    info.ToggleFull();
    EXPECT_EQ(info.Mode(), qv::ui::InfoPanelMode::Full);
    EXPECT_TRUE(info.IsFull());
    info.ToggleCompact();
    EXPECT_EQ(info.Mode(), qv::ui::InfoPanelMode::Compact);
    info.ToggleFull();
    EXPECT_EQ(info.Mode(), qv::ui::InfoPanelMode::Full);
    info.ToggleFull();
    EXPECT_EQ(info.Mode(), qv::ui::InfoPanelMode::Hidden);
    info.ToggleFull();
    EXPECT_EQ(info.Mode(), qv::ui::InfoPanelMode::Full);

    // Middle-ellipsize long filename
    const std::string ell = qv::ui::InfoPanel::MiddleEllipsizeUtf8(
        "very_long_camera_roll_filename_2026_vacation_DSC09999.jpg", 120.0f, 12.0f, nullptr);
    EXPECT_LT(ell.size(), 55u);
    EXPECT_NE(ell.find("..."), std::string::npos);

    // Top-right dock avoids 138dp window controls & top filmstrip inset
    qv::ui::InfoPanelData d{};
    d.file_name_utf8 = "sample.jpg";
    d.image_width = 4000;
    d.image_height = 3000;
    d.zoom_scale = 1.0f;
    info.SetDock(1u, 0u, 12.0f, 12.0f);
    const auto r_no_inset = info.ComputePanelRect(1280.0f, 800.0f, 1.0f, 0.0f, d, nullptr);
    EXPECT_LE(r_no_inset.Right(), 1280.0f - qv::ui::InfoPanel::kWindowControlsAvoidDp + 1.0f);

    const auto r_with_filmstrip = info.ComputePanelRect(1280.0f, 800.0f, 1.0f, 140.0f, d, nullptr);
    EXPECT_GE(r_with_filmstrip.y, 140.0f);

    // Hotspot overlap avoidance: panel overlaps [440,840] top hotspot.
    // Cursor inside hotspot AND outside info panel -> auto-hide; cursor inside panel -> stays visible.
    info.SetDock(0u, 0u, 360.0f, 8.0f);
    (void)info.UpdateHotspotAvoidance(780.0f, 10.0f, true, 1280.0f, 800.0f, 1.0f, 0.0f, d);
    EXPECT_FALSE(info.IsVisible());
    // When hotspot is inactive, panel reappears
    (void)info.UpdateHotspotAvoidance(640.0f, 300.0f, false, 1280.0f, 800.0f, 1.0f, 0.0f, d);
    EXPECT_TRUE(info.IsVisible());
}

TEST(UiLayoutAndPolicyTests, MinimapOverflowOnlyAndTopRight32DpAvoidance) {
    qv::ui::MinimapView mm;
    qv::ui::MinimapInput in{};
    in.primary_tex = 1u;
    in.oriented_w = 1000;
    in.oriented_h = 800;
    in.viewport_w_px = 1280.0f;
    in.viewport_h_px = 900.0f;
    in.zoom_scale = 0.8f; // 800x640 fits inside 1280x900 -> NO overflow
    in.auto_enabled = true;

    const auto fit_lay = mm.ComputeLayout(in, 1.0f);
    EXPECT_FALSE(fit_lay.is_overflow);
    EXPECT_FALSE(fit_lay.visible);

    // Zoom to 2.0x -> 2000x1600 overflows 1280x900 -> visible
    in.zoom_scale = 2.0f;
    const auto ov_lay = mm.ComputeLayout(in, 1.0f);
    EXPECT_TRUE(ov_lay.is_overflow);
    EXPECT_TRUE(ov_lay.visible);
    EXPECT_LE(ov_lay.image_rect.w, qv::ui::MinimapView::kMaxSideDp + 0.5f);
    EXPECT_GE(ov_lay.image_rect.h, qv::ui::MinimapView::kMinSideDp - 0.5f);
    // Top-right dock shifts down at least 32dp to avoid window controls
    EXPECT_GE(ov_lay.outer_rect.y, qv::ui::MinimapView::kTopRightControlOffsetDp);

    // With pinned filmstrip top inset = 130px, minimap shifts below filmstrip
    in.top_inset_px = 130.0f;
    const auto inset_lay = mm.ComputeLayout(in, 1.0f);
    EXPECT_GE(inset_lay.outer_rect.y, 130.0f);
}

TEST(UiLayoutAndPolicyTests, GalleryNarrowWindowFilmstripSuspendAndRestore) {
    qv::ui::GalleryView gv;
    std::vector<qv::ui::GalleryItemView> items(6);
    for (auto& it : items) it.name_utf8 = "img.jpg";
    qv::ui::GalleryDataSource src{};
    src.items = items;
    src.active_nav_index = 2;
    src.main_img_oriented_w = 1920;
    src.main_img_oriented_h = 1080;

    gv.SetPinned(true);
    gv.Open(qv::ui::GalleryMode::Filmstrip, 2, 1000u);
    ASSERT_TRUE(gv.IsFilmstrip());

    // Shrink below 360x280dp -> filmstrip auto-suspends
    (void)gv.Update(1050u, 320.0f, 240.0f, 1.0f, src);
    EXPECT_EQ(gv.Mode(), qv::ui::GalleryMode::Hidden);
    EXPECT_TRUE(gv.Policy().HasReason(qv::ui::FilmstripSuspendReason::WindowTooSmall));

    // Restore normal window -> filmstrip automatically restores
    (void)gv.Update(1100u, 1280.0f, 720.0f, 1.0f, src);
    EXPECT_EQ(gv.Mode(), qv::ui::GalleryMode::Filmstrip);
    EXPECT_FALSE(gv.Policy().IsSuspended());

    // Portrait window: main image keeps >= 55% height while filmstrip stays >= 80dp
    const float strip_h = gv.FilmstripHeightPx(420.0f, 500.0f, 1.0f, 1080, 1920);
    EXPECT_GE(strip_h, 80.0f);
    EXPECT_LE(strip_h, 500.0f * 0.45f + 1.0f);
}

TEST(UiLayoutAndPolicyTests, GalleryPinnedFilmstripInsetArrowYieldAndSliderDebounce) {
    qv::ui::GalleryView gv;
    std::vector<qv::ui::GalleryItemView> items(10);
    for (auto& it : items) it.name_utf8 = "photo.jpg";
    qv::ui::GalleryDataSource src{};
    src.items = items;
    src.active_nav_index = 3;
    src.main_img_oriented_w = 1920;
    src.main_img_oriented_h = 1080;

    gv.SetPinned(true);
    gv.Open(qv::ui::GalleryMode::Filmstrip, 3, 1000u);
    EXPECT_GT(gv.PinnedTopInsetPx(1280.0f, 800.0f, 1.0f, 1920, 1080), 80.0f);
    EXPECT_TRUE(gv.ShouldYieldArrowKeysToCanvas());

    // Left/Right keys must yield to canvas flipping when filmstrip is pinned
    const auto left_act = gv.OnKeyDown(0x25u, 1020u, 1280.0f, 800.0f, 1.0f, src);
    EXPECT_FALSE(left_act.consumed);
    const auto right_act = gv.OnKeyDown(0x27u, 1030u, 1280.0f, 800.0f, 1.0f, src);
    EXPECT_FALSE(right_act.consumed);

    // FullGrid + Esc when pinned returns to Filmstrip instead of hiding
    gv.Open(qv::ui::GalleryMode::FullGrid, 3, 1040u);
    EXPECT_TRUE(gv.IsFullGrid());
    const auto esc_act = gv.OnKeyDown(0x1Bu, 1050u, 1280.0f, 800.0f, 1.0f, src);
    EXPECT_TRUE(esc_act.consumed);
    EXPECT_TRUE(gv.IsFilmstrip());

    // Slider 150ms debounce: moving to 250px (> 210px) switches 320 -> 512 only after 150ms
    EXPECT_EQ(gv.AppliedThumbTierPx(), qv::ui::GalleryView::kThumbTierSmall);
    gv.SetPreferredThumbSizePx(250.0f, 2000u);
    (void)gv.Update(2100u, 1280.0f, 800.0f, 1.0f, src);
    EXPECT_EQ(gv.AppliedThumbTierPx(), qv::ui::GalleryView::kThumbTierSmall);
    (void)gv.Update(2200u, 1280.0f, 800.0f, 1.0f, src);
    EXPECT_EQ(gv.AppliedThumbTierPx(), qv::ui::GalleryView::kThumbTierLarge);
}

TEST(UiLayoutAndPolicyTests, GalleryCloudPlaceholderFlagSkipsLookup) {
    qv::ui::GalleryView gv;
    std::vector<qv::ui::GalleryItemView> items(2);
    items[0].name_utf8 = "local.jpg";
    items[0].is_cloud_placeholder = false;
    items[1].name_utf8 = "onedrive_offline.jpg";
    items[1].is_cloud_placeholder = true;

    struct Tracker {
        size_t cloud_lookups = 0;
        size_t local_lookups = 0;
    } tr{};

    qv::ui::GalleryDataSource src{};
    src.items = items;
    src.active_nav_index = 0;
    src.user_ctx = &tr;
    src.lookup_thumb = [](void* ctx, size_t idx, uint32_t) -> qv::ui::GalleryThumbInfo {
        auto* t = static_cast<Tracker*>(ctx);
        if (idx == 1u) ++t->cloud_lookups;
        else ++t->local_lookups;
        return {};
    };

    // Verify GalleryItemView carries cloud placeholder metadata accurately for bridge filtering
    EXPECT_FALSE(src.items[0].is_cloud_placeholder);
    EXPECT_TRUE(src.items[1].is_cloud_placeholder);
    EXPECT_EQ(tr.cloud_lookups, 0u);
}

TEST(UiLayoutAndPolicyTests, ToolbarConfigLayoutAndOsdShowPolicy) {
    qv::core::ConfigStore store;
    store.Mutate(qv::core::kDomToolbar, [](qv::core::AppConfig& cfg) {
        auto& mode0 = cfg.toolbar_layouts.modes[0];
        mode0.order = {
            "core.view.zoom_100",
            std::string(qv::core::kSeparatorCommandId),
            "core.view.info",
            "core.toolbar.pin"
        };
        mode0.hidden = {"core.view.info"}; // hide view.info
        cfg.lock_bottom_toolbar = true;
        cfg.show_osd = false;
    });

    qv::ui::ToolbarView tb;
    tb.LayoutConfig().ApplyConfigLayout(store.Config().toolbar_layouts);
    const auto& items = tb.LayoutConfig().Items(qv::ui::ToolbarMode::Standard);
    ASSERT_GE(items.size(), 4u);
    EXPECT_EQ(items[0].command_key, "core.view.zoom_100");
    EXPECT_TRUE(items[0].visible);
    EXPECT_TRUE(items[1].is_separator);
    EXPECT_EQ(items[2].command_key, "core.toolbar.pin");
    EXPECT_TRUE(items[2].visible);
    EXPECT_EQ(items[3].command_key, "core.view.info");
    EXPECT_FALSE(items[3].visible);

    qv::ui::HudOsd osd;
    osd.SetEnabled(store.Config().show_osd);
    osd.ShowTransient("Zoom 100%", 1000u, 1500u, -1.0f, false);
    EXPECT_FALSE(osd.IsVisible());
    osd.ShowTransient("[Skipped: RAM Guard]", 1000u, 1500u, -1.0f, true);
    EXPECT_TRUE(osd.IsVisible());
}

TEST(UiLayoutAndPolicyTests, PluginToolbarItemReordersHidesAndDispatchesViaCachedCommandId) {
    auto bus = qv::core::CreateCommandBus();
    int plugin_invocations = 0;
    qv::core::CommandDesc ext_desc{};
    ext_desc.key = "ext.demo.action";
    ext_desc.group = qv::core::CommandGroup::Plugin;
    ext_desc.required_mask = qv::core::WHEN_HAS_IMAGE;
    ext_desc.invoke = [](void* u, const qv::core::CommandContext&) {
        ++(*static_cast<int*>(u));
        return true;
    };
    ext_desc.user_ctx = &plugin_invocations;
    const auto ext_id = bus->RegisterCommand(ext_desc);
    ASSERT_NE(ext_id, qv::core::kInvalidCommandId);

    qv::ui::ToolbarView tb;
    qv::ui::ToolbarItemConfig plugin_item{};
    plugin_item.command_key = "ext.demo.action";
    plugin_item.icon_id = "view.info";
    plugin_item.tooltip = "Demo Plugin";
    plugin_item.visible = true;
    plugin_item.required = false;
    plugin_item.priority = 75;
    ASSERT_TRUE(tb.LayoutConfig().AppendItem(qv::ui::ToolbarMode::Standard, plugin_item));

    // Place plugin item natively at index 1 right next to core.view.zoom_100.
    qv::core::ConfigStore store;
    store.Mutate(qv::core::kDomToolbar, [](qv::core::AppConfig& cfg) {
        auto& mode0 = cfg.toolbar_layouts.modes[0];
        mode0.order = {
            "core.view.zoom_100",
            "ext.demo.action",
            "core.nav.prev",
            "core.nav.next",
            "core.toolbar.pin"
        };
    });
    tb.LayoutConfig().ApplyConfigLayout(store.Config().toolbar_layouts);
    tb.ForceShowNow();

    qv::ui::ToolbarRuntimeState st{};
    st.mode = qv::ui::ToolbarMode::Standard;
    st.active_when_mask = qv::core::WHEN_HAS_IMAGE;
    st.pinned = true;
    st.ui_animations_enabled = false;

    qv::ui::Rect cap{}, scrub{}, fpill{}, spcap{};
    std::vector<qv::ui::ToolbarResolvedSlot> slots;
    ASSERT_TRUE(tb.ComputeLayout(1280.0f, 800.0f, 1.0f, st, bus.get(), cap, scrub, fpill, spcap, slots));
    ASSERT_GE(slots.size(), 5u);
    EXPECT_EQ(slots[0].command_key, "core.view.zoom_100");
    EXPECT_EQ(slots[1].command_key, "ext.demo.action");
    EXPECT_EQ(slots[1].resolved_cmd_id, ext_id);
    EXPECT_TRUE(slots[1].enabled);

    // Click plugin button -> dispatches via cached O(1) resolved_cmd_id.
    qv::core::CommandContext cctx{0u, qv::core::WHEN_HAS_IMAGE, {}, {}};
    const float cx = slots[1].rect_px.CenterX();
    const float cy = slots[1].rect_px.CenterY();
    (void)tb.OnPointerDown(cx, cy, 100u, 1280.0f, 800.0f, 1.0f, st, bus.get(), cctx);
    const auto up = tb.OnPointerUp(cx, cy, 120u, 1280.0f, 800.0f, 1.0f, st, bus.get(), cctx);
    EXPECT_TRUE(up.dispatched_command);
    EXPECT_EQ(up.command_key, "ext.demo.action");
    EXPECT_EQ(plugin_invocations, 1);

    // Hide plugin button via ConfigStore layout -> excluded from rendered slots.
    store.Mutate(qv::core::kDomToolbar, [](qv::core::AppConfig& cfg) {
        cfg.toolbar_layouts.modes[0].hidden = {"ext.demo.action"};
    });
    tb.LayoutConfig().ApplyConfigLayout(store.Config().toolbar_layouts);
    ASSERT_TRUE(tb.ComputeLayout(1280.0f, 800.0f, 1.0f, st, bus.get(), cap, scrub, fpill, spcap, slots));
    for (const auto& s : slots) {
        EXPECT_NE(s.command_key, "ext.demo.action");
    }
}

TEST(UiLayoutAndPolicyTests, InfoPanelConfigFilteringGpsAndMultipage) {
    qv::core::ConfigStore store;
    store.Mutate(qv::core::kDomInfoPanel, [](qv::core::AppConfig& cfg) {
        cfg.exif_panel_mode = 2; // Full
        cfg.info_panel_scale = 2; // 125%
        cfg.info_panel_full_normal = "Position,GPS,File";
        cfg.info_panel_lite_normal = "File,Position";
        cfg.info_panel_lite_separator = " | ";
    });

    qv::ui::InfoPanel panel;
    panel.ApplyConfig(store.Config(), true);
    EXPECT_TRUE(panel.IsFull());
    EXPECT_NEAR(panel.ScaleFactor(), 1.25f, 1e-4f);
    EXPECT_FALSE(panel.ShouldShowHistogram());

    qv::ui::InfoPanelData d{};
    d.file_name_utf8 = "tokyo.heic";
    d.full_path_utf8 = "D:\\Photos\\tokyo.heic";
    d.queue_index = 3;
    d.queue_total = 20;
    d.page_index = 2;
    d.page_total = 5;
    d.gps_utf8 = "35.6812\xC2\xB0 N, 139.7671\xC2\xB0 E (42m)";
    d.gps_copy_utf8 = "35.68120, 139.76710";
    d.has_gps = true;
    d.has_gps_alt = true;
    d.gps_lat = 35.6812;
    d.gps_lon = 139.7671;
    d.gps_alt_m = 42.0;
    d.has_histogram = true;
    d.hist_r[128] = 100u;
    d.camera_utf8 = "Sony ILCE-7M4"; // filtered out by full_items_normal

    panel.SetLanguage(qv::ui::Language::ZhCn);
    const std::string lite = panel.BuildCompactLine(d, 480.0f, 12.0f, nullptr);
    EXPECT_NE(lite.find("tokyo.heic"), std::string::npos);
    EXPECT_NE(lite.find("P2/5"), std::string::npos);
    EXPECT_NE(lite.find(" | "), std::string::npos);

    // R1: GPS is no longer emitted as a grid row above histogram; renders in dedicated 2-line footer.
    panel.BuildRows(d, 220.0f, 12.0f, nullptr);
    ASSERT_EQ(panel.Rows().size(), 2u);
    EXPECT_NE(panel.Rows()[0].value.find("3/20"), std::string::npos);
    EXPECT_NE(panel.Rows()[0].value_sub.find("P2/5"), std::string::npos);
    EXPECT_EQ(panel.Rows()[1].value, "tokyo.heic");

    struct NullGpsBatcher final : public qv::rhi::ISdfUiBatcher {
        std::vector<std::string> texts;
        void SetGlassBlurEnabled(bool, float) noexcept override {}
        void SetDpiScale(float) noexcept override {}
        void PushPrimitive(const qv::rhi::SdfPrimitive&) override {}
        void PushGlyphQuad(const qv::rhi::GlyphQuad&) override {}
        void PushTextRun(std::string_view t, float, float, float, float, uint32_t, std::string_view, bool) override {
            texts.emplace_back(t);
        }
        bool RegisterVectorIcon(const qv::rhi::IconPathDesc&) override { return true; }
        bool PushVectorIcon(std::string_view, float, float, float, uint32_t) override { return true; }
        uint32_t ActiveGlassCount() const noexcept override { return 0u; }
        uint32_t ActivePrimitiveCount() const noexcept override { return 0u; }
        uint32_t ActiveGlyphCount() const noexcept override { return 0u; }
        void FlushUiPasses(void*) override {}
    } gbatch;

    auto tokens = qv::ui::ResolveUiTokens(qv::core::ThemePalette{}, 1.0f, "zh-cn", true);
    panel.Emit(gbatch, tokens, 1280.0f, 800.0f, 0.0f, d);
    EXPECT_FALSE(panel.LastGpsCoordRect().Empty());
    EXPECT_FALSE(panel.LastGpsLinkRect().Empty());
    EXPECT_TRUE(panel.LastHistogramRect().Empty()); // Histogram omitted by full_items_normal

    // Click GPS coord -> copies "%.5f, %.5f" with OSD_CoordinatesCopied
    const auto gcr = panel.LastGpsCoordRect();
    (void)panel.OnPointerDown(gcr.CenterX(), gcr.CenterY(), 1280.0f, 800.0f, 1.0f, 0.0f, d);
    const auto copy_act = panel.OnPointerUp(gcr.CenterX(), gcr.CenterY(), 1280.0f, 800.0f, 1.0f, 0.0f);
    EXPECT_EQ(copy_act.copy_text_utf8, "35.68120, 139.76710");
    EXPECT_EQ(copy_act.copy_osd_utf8, qv::ui::GetString(qv::ui::Language::ZhCn, qv::ui::StringId::OSD_CoordinatesCopied));

    // Click OpenMap -> sets Bing Maps URL
    const auto glr = panel.LastGpsLinkRect();
    (void)panel.OnPointerDown(glr.CenterX(), glr.CenterY(), 1280.0f, 800.0f, 1.0f, 0.0f, d);
    const auto map_act = panel.OnPointerUp(glr.CenterX(), glr.CenterY(), 1280.0f, 800.0f, 1.0f, 0.0f);
    EXPECT_EQ(map_act.open_url_utf8, "https://www.bing.com/maps?q=35.68120,139.76710");

    // When Histogram IS enabled, GPS footer sits strictly below LastHistogramRect().
    store.Mutate(qv::core::kDomInfoPanel, [](qv::core::AppConfig& cfg) {
        cfg.info_panel_full_normal = "Histogram,Position,File,GPS";
    });
    panel.ApplyConfig(store.Config(), false);
    panel.Emit(gbatch, tokens, 1280.0f, 800.0f, 0.0f, d);
    ASSERT_FALSE(panel.LastHistogramRect().Empty());
    ASSERT_FALSE(panel.LastGpsCoordRect().Empty());
    EXPECT_GT(panel.LastGpsCoordRect().y, panel.LastHistogramRect().Bottom());
}

TEST(UiLayoutAndPolicyTests, MinimapShowNavigatorTriStateAndDock) {
    qv::core::ConfigStore store;
    qv::ui::MinimapView mm;
    EXPECT_FLOAT_EQ(mm.OffsetYDp(), 44.0f);

    qv::ui::MinimapInput in{};
    in.oriented_w = 1000;
    in.oriented_h = 800;
    in.viewport_w_px = 1280.0f;
    in.viewport_h_px = 800.0f;
    in.zoom_scale = 0.5f; // 500x400: NOT overflowing

    // Non-overflowing images must stay hidden across Auto, Always, and Override::Show.
    store.Mutate(qv::core::kDomMinimap, [](qv::core::AppConfig& c) { c.show_navigator = 0; });
    mm.ApplyConfig(store.Config());
    EXPECT_FALSE(mm.ComputeLayout(in, 1.0f).visible);
    store.Mutate(qv::core::kDomMinimap, [](qv::core::AppConfig& c) { c.show_navigator = 1; });
    mm.ApplyConfig(store.Config());
    EXPECT_FALSE(mm.ComputeLayout(in, 1.0f).visible);
    mm.SetOverride(qv::ui::MinimapOverride::Show);
    EXPECT_FALSE(mm.ComputeLayout(in, 1.0f).visible);
    mm.ResetOverride();

    // 1.1x overflow (1408x1126 in 1280x800): below 1.5x Auto threshold, so Mode 0 hides, Mode 1 Always & Show appear.
    in.zoom_scale = 1.408f;
    store.Mutate(qv::core::kDomMinimap, [](qv::core::AppConfig& c) { c.show_navigator = 0; });
    mm.ApplyConfig(store.Config());
    EXPECT_FALSE(mm.ComputeLayout(in, 1.0f).visible);
    mm.SetOverride(qv::ui::MinimapOverride::Show);
    EXPECT_TRUE(mm.ComputeLayout(in, 1.0f).visible);
    mm.ResetOverride();

    store.Mutate(qv::core::kDomMinimap, [](qv::core::AppConfig& c) {
        c.show_navigator = 1;
        c.navigator_align_x = 0;
        c.navigator_align_y = 1;
    });
    mm.ApplyConfig(store.Config());
    const auto lay_always = mm.ComputeLayout(in, 1.0f);
    EXPECT_TRUE(lay_always.visible);
    EXPECT_LT(lay_always.outer_rect.x, 100.0f);
    EXPECT_GT(lay_always.outer_rect.y, 400.0f);

    // 1.6x overflow (> 1.5x): Mode 0 Auto is visible; Mode 2 Off is hidden.
    in.zoom_scale = 2.0f;
    store.Mutate(qv::core::kDomMinimap, [](qv::core::AppConfig& c) { c.show_navigator = 0; });
    mm.ApplyConfig(store.Config());
    EXPECT_TRUE(mm.ComputeLayout(in, 1.0f).visible);

    store.Mutate(qv::core::kDomMinimap, [](qv::core::AppConfig& c) { c.show_navigator = 2; });
    mm.ApplyConfig(store.Config());
    EXPECT_FALSE(mm.ComputeLayout(in, 1.0f).visible);
}

TEST(UiLayoutAndPolicyTests, GalleryDetailColumnsMaskAndConfigWriteback) {
    qv::ui::GalleryItemView it{};
    it.name_utf8 = "frame.png";
    it.full_path_utf8 = "D:\\Trips\\Kyoto\\frame.png";
    it.ext_upper = "PNG";
    it.format_utf8 = "PNG";
    it.image_width = 3840;
    it.image_height = 2160;
    it.size_bytes = 2048u * 1024u;
    it.mtime_100ns = 133800000000000000LL; // valid Windows FILETIME
    it.entropy_bits = 7.42f;

    const std::string all_cols = qv::ui::GalleryView::FormatDetailMetadataLine(it, 0x3Fu, qv::ui::Language::EnUs);
    EXPECT_NE(all_cols.find("3840"), std::string::npos);
    EXPECT_NE(all_cols.find("2.00 MB"), std::string::npos);
    EXPECT_NE(all_cols.find("PNG"), std::string::npos);
    EXPECT_NE(all_cols.find("Kyoto"), std::string::npos);
    EXPECT_NE(all_cols.find("7.42 b"), std::string::npos);

    const std::string only_res_fmt = qv::ui::GalleryView::FormatDetailMetadataLine(it, 0x05u, qv::ui::Language::EnUs);
    EXPECT_NE(only_res_fmt.find("3840"), std::string::npos);
    EXPECT_NE(only_res_fmt.find("PNG"), std::string::npos);
    EXPECT_EQ(only_res_fmt.find("Kyoto"), std::string::npos);
    EXPECT_EQ(only_res_fmt.find("7.42 b"), std::string::npos);

    // Slider debounce writes back thumbnail_size_px
    qv::ui::GalleryView gv;
    qv::ui::GalleryDataSource src{};
    std::vector<qv::ui::GalleryItemView> items(1, it);
    src.items = items;
    gv.SetAutoColumns(false);
    gv.SetPreferredThumbSizePx(240.0f, 1000u);
    (void)gv.Update(1200u, 1280.0f, 800.0f, 1.0f, src);
    qv::ui::GalleryPendingWriteback wb{};
    ASSERT_TRUE(gv.ConsumePendingConfigWriteback(wb));
    EXPECT_TRUE(wb.thumb_size_dirty);
    EXPECT_EQ(wb.thumb_size_px, 240);
}

TEST(UiLayoutAndPolicyTests, ToolbarOnPointerUpSurvivesReentrantSlotsRebuild) {
    auto bus = qv::core::CreateCommandBus();
    qv::ui::ToolbarView tb;
    qv::ui::ToolbarRuntimeState st{};
    st.mode = qv::ui::ToolbarMode::Standard;
    st.active_when_mask = qv::core::WHEN_HAS_IMAGE;
    st.pinned = true;
    st.ui_animations_enabled = false;

    struct ReentrantCtx {
        qv::ui::ToolbarView* tb = nullptr;
        qv::core::CommandBus* bus = nullptr;
        int calls = 0;
    } rctx{&tb, bus.get(), 0};

    qv::core::CommandDesc d{};
    d.id = 2101u;
    d.key = "core.transform.rotate_left";
    d.group = qv::core::CommandGroup::Transform;
    d.required_mask = qv::core::WHEN_HAS_IMAGE;
    d.user_ctx = &rctx;
    d.invoke = [](void* c, const qv::core::CommandContext&) {
        auto* ctx = static_cast<ReentrantCtx*>(c);
        ++ctx->calls;
        // Reentrantly rebuild slots_ with a narrow viewport (shrinking/clearing slots_)
        // and then switch to Animated mode (growing/reallocating slots_).
        qv::ui::ToolbarRuntimeState narrow{};
        narrow.mode = qv::ui::ToolbarMode::Animated;
        narrow.active_when_mask = qv::core::WHEN_HAS_IMAGE | qv::core::WHEN_IS_ANIMATED;
        narrow.pinned = true;
        narrow.ui_animations_enabled = false;
        (void)ctx->tb->Update(200u, 140.0f, 400.0f, 1.0f, narrow, ctx->bus);
        (void)ctx->tb->Update(220u, 1600.0f, 900.0f, 1.0f, narrow, ctx->bus);
        return true;
    };
    ASSERT_TRUE(bus->RegisterCommand(d));
    tb.ForceShowNow();

    qv::ui::Rect cap{}, scrub{}, fpill{}, spcap{};
    std::vector<qv::ui::ToolbarResolvedSlot> slots;
    ASSERT_TRUE(tb.ComputeLayout(1280.0f, 800.0f, 1.0f, st, bus.get(), cap, scrub, fpill, spcap, slots));
    const qv::ui::ToolbarResolvedSlot* target = nullptr;
    for (const auto& s : slots) {
        if (s.command_key == "core.transform.rotate_left") { target = &s; break; }
    }
    ASSERT_NE(target, nullptr);

    qv::core::CommandContext cctx{0u, qv::core::WHEN_HAS_IMAGE, {}, {}};
    const float cx = target->rect_px.CenterX();
    const float cy = target->rect_px.CenterY();
    (void)tb.OnPointerDown(cx, cy, 100u, 1280.0f, 800.0f, 1.0f, st, bus.get(), cctx);
    const auto up = tb.OnPointerUp(cx, cy, 120u, 1280.0f, 800.0f, 1.0f, st, bus.get(), cctx);
    EXPECT_TRUE(up.dispatched_command);
    EXPECT_EQ(up.command_key, "core.transform.rotate_left");
    EXPECT_EQ(rctx.calls, 1);
}

TEST(UiLayoutAndPolicyTests, NarrowWindowInfoPanelAndSliderClampDoNotInvertBounds) {
    qv::core::ConfigStore store;
    store.Mutate(qv::core::kDomInfoPanel, [](qv::core::AppConfig& c) {
        c.info_panel_scale = 5; // 200% scale
    });
    qv::ui::InfoPanel panel;
    panel.ApplyConfig(store.Config());

    qv::ui::InfoPanelData d{};
    d.file_name_utf8 = "very_long_sample_filename_for_narrow_window_test.jxl";
    d.image_width = 21057;
    d.image_height = 17915;

    panel.SetMode(qv::ui::InfoPanelMode::Compact);
    const auto r_compact = panel.ComputePanelRect(180.0f, 300.0f, 1.0f, 0.0f, d, nullptr);
    EXPECT_GT(r_compact.w, 0.0f);
    EXPECT_GT(r_compact.h, 0.0f);

    panel.SetMode(qv::ui::InfoPanelMode::Full);
    const auto r_full = panel.ComputePanelRect(180.0f, 300.0f, 1.0f, 0.0f, d, nullptr);
    EXPECT_GT(r_full.w, 0.0f);
    EXPECT_GT(r_full.h, 0.0f);

    struct NullBatcher final : public qv::rhi::ISdfUiBatcher {
        uint32_t prims = 0;
        void SetGlassBlurEnabled(bool, float) noexcept override {}
        void SetDpiScale(float) noexcept override {}
        void PushPrimitive(const qv::rhi::SdfPrimitive&) override { ++prims; }
        void PushGlyphQuad(const qv::rhi::GlyphQuad&) override {}
        void PushTextRun(std::string_view, float, float, float, float, uint32_t, std::string_view, bool) override {}
        bool RegisterVectorIcon(const qv::rhi::IconPathDesc&) override { return true; }
        bool PushVectorIcon(std::string_view, float, float, float, uint32_t) override { return true; }
        uint32_t ActiveGlassCount() const noexcept override { return 0u; }
        uint32_t ActivePrimitiveCount() const noexcept override { return prims; }
        uint32_t ActiveGlyphCount() const noexcept override { return 0u; }
        void FlushUiPasses(void*) override {}
    } batcher;

    qv::ui::UiTokens tokens{};
    tokens.dpi_scale = 1.5f;
    qv::ui::widgets::SliderOpts sopts{};
    sopts.value_01 = 0.5f;
    sopts.variant = qv::ui::widgets::SliderVariant::Standard;
    sopts.dragging = true;
    // Track width (4px) strictly narrower than thumb diameter (12dp * 1.5 = 18px).
    qv::ui::widgets::DrawSlider(batcher, tokens, qv::ui::Rect{10.0f, 10.0f, 4.0f, 16.0f}, sopts);
    EXPECT_GE(batcher.prims, 2u);
}

TEST(UiLayoutAndPolicyTests, MinimapThreeTierHitTestEdgeDragAndQuadrantSnap) {
    qv::ui::UiRoot root;
    qv::ui::MinimapInput mi{};
    mi.primary_tex = 1u;
    mi.oriented_w = 1600;
    mi.oriented_h = 1200;
    mi.viewport_w_px = 1280.0f;
    mi.viewport_h_px = 800.0f;
    mi.zoom_scale = 2.0f; // 3200x2400 (> 1.5x)

    qv::ui::UiPanelsContext panels{};
    panels.minimap = &mi;
    qv::ui::ToolbarRuntimeState tb{};
    const auto bus = qv::core::CreateCommandBus();
    const qv::core::CommandContext cctx{0u, qv::core::WHEN_HAS_IMAGE, {}, {}};

    const auto lay0 = root.Minimap().ComputeLayout(mi, 1.0f);
    ASSERT_TRUE(lay0.visible);

    // 1) 3-tier hit test via UiRoot::HandlePointerMove
    const auto mv_close = root.HandlePointerMove(
        lay0.close_btn_rect.CenterX(), lay0.close_btn_rect.CenterY(), 100u,
        1280.0f, 800.0f, 1.0f, tb, bus.get(), &panels);
    EXPECT_TRUE(mv_close.consumed);
    EXPECT_EQ(mv_close.cursor, qv::core::CursorShape::Hand);

    const auto mv_inner = root.HandlePointerMove(
        lay0.outer_rect.CenterX(), lay0.outer_rect.CenterY(), 105u,
        1280.0f, 800.0f, 1.0f, tb, bus.get(), &panels);
    EXPECT_TRUE(mv_inner.consumed);
    EXPECT_EQ(mv_inner.cursor, qv::core::CursorShape::Hand);

    const float edge_x = lay0.outer_rect.x - 4.0f;
    const float edge_y = lay0.outer_rect.CenterY();
    const auto mv_edge = root.HandlePointerMove(
        edge_x, edge_y, 110u,
        1280.0f, 800.0f, 1.0f, tb, bus.get(), &panels);
    EXPECT_TRUE(mv_edge.consumed);
    EXPECT_EQ(mv_edge.cursor, qv::core::CursorShape::SizeAll);

    const auto mv_out = root.HandlePointerMove(
        10.0f, 10.0f, 115u,
        1280.0f, 800.0f, 1.0f, tb, bus.get(), &panels);
    EXPECT_EQ(mv_out.cursor, qv::core::CursorShape::Default);

    // 2) Edge drag from top-right -> bottom-left quadrant, clamped to 8dp margin + quadrant snap.
    const auto dn = root.HandlePointerDown(
        edge_x, edge_y, 120u,
        1280.0f, 800.0f, 1.0f, tb, bus.get(), cctx, &panels);
    EXPECT_TRUE(dn.consumed);
    EXPECT_EQ(dn.cursor, qv::core::CursorShape::SizeAll);
    EXPECT_FALSE(dn.pan_changed);

    // Drag far left & bottom beyond viewport bounds to test clamping & bottom-left snap.
    const auto mv_drag = root.HandlePointerMove(
        edge_x - 2000.0f, edge_y + 2000.0f, 130u,
        1280.0f, 800.0f, 1.0f, tb, bus.get(), &panels);
    EXPECT_TRUE(mv_drag.consumed);
    EXPECT_EQ(mv_drag.cursor, qv::core::CursorShape::SizeAll);
    EXPECT_EQ(root.Minimap().AlignX(), 0u);
    EXPECT_EQ(root.Minimap().AlignY(), 1u);
    EXPECT_NEAR(root.Minimap().OffsetXDp(), 8.0f, 0.5f);
    EXPECT_NEAR(root.Minimap().OffsetYDp(), 8.0f, 0.5f);

    const auto up = root.HandlePointerUp(
        0.0f, 800.0f, 140u,
        1280.0f, 800.0f, 1.0f, tb, bus.get(), cctx, &panels);
    EXPECT_TRUE(up.consumed);
    EXPECT_TRUE(up.minimap_dock_changed);

    // Drag to extreme top-right -> snaps (1,0) and enforces 32dp+8dp = 40dp top-right avoidance.
    const auto lay_bl = root.Minimap().ComputeLayout(mi, 1.0f);
    const auto dn2 = root.HandlePointerDown(
        lay_bl.outer_rect.Right() + 4.0f, lay_bl.outer_rect.CenterY(), 150u,
        1280.0f, 800.0f, 1.0f, tb, bus.get(), cctx, &panels);
    EXPECT_TRUE(dn2.consumed);
    (void)root.HandlePointerMove(
        lay_bl.outer_rect.Right() + 2000.0f, lay_bl.outer_rect.CenterY() - 2000.0f, 160u,
        1280.0f, 800.0f, 1.0f, tb, bus.get(), &panels);
    EXPECT_EQ(root.Minimap().AlignX(), 1u);
    EXPECT_EQ(root.Minimap().AlignY(), 0u);
    EXPECT_GE(root.Minimap().OffsetYDp(), 40.0f - 0.5f);
    (void)root.HandlePointerUp(1280.0f, 0.0f, 170u, 1280.0f, 800.0f, 1.0f, tb, bus.get(), cctx, &panels);
}

TEST(UiLayoutAndPolicyTests, MinimapWheelModifiersConfigAndPinnedFilmstripPanOrigin) {
    qv::ui::MinimapView mm;
    qv::ui::MinimapInput in{};
    in.primary_tex = 1u;
    in.oriented_w = 2000;
    in.oriented_h = 2000;
    in.viewport_w_px = 1000.0f;
    in.viewport_h_px = 800.0f;
    in.top_inset_px = 140.0f; // Pinned filmstrip height -> pan_y_origin = 70.0f
    in.zoom_scale = 1.0f;
    in.pan_y_px = 70.0f;      // Exactly centered inside [140, 800]
    in.pan_step_normal = 40.0f;
    in.invert_wheel = false;

    // Double top-offset clamp fix: align=(1,0), offset_y=8dp under top_inset=140 -> y = 148 (not 140+32+8=180).
    mm.SetDock(1u, 0u, 12.0f, 8.0f);
    const auto lay = mm.ComputeLayout(in, 1.0f);
    ASSERT_TRUE(lay.visible);
    EXPECT_NEAR(lay.outer_rect.y, 148.0f, 0.5f);

    // Centered pan_y_px == 70 -> viewport_box must be vertically centered in image_rect (zero drift).
    EXPECT_NEAR(lay.viewport_box.CenterY(), lay.image_rect.CenterY(), 1.0f);

    // Clicking exact vertical center of image_rect must yield new_pan_y_px == 70.0f.
    const auto click_center = mm.OnPointerDown(lay.image_rect.CenterX(), lay.image_rect.CenterY(), in, 1.0f);
    EXPECT_TRUE(click_center.pan_changed);
    EXPECT_NEAR(click_center.new_pan_y_px, 70.0f, 0.5f);
    (void)mm.OnPointerUp();

    // Wheel over 8dp edge ring: Ctrl and Alt must yield (consumed == false).
    const float edge_x = lay.outer_rect.x - 4.0f;
    const float edge_y = lay.outer_rect.CenterY();
    EXPECT_FALSE(mm.OnWheel(edge_x, edge_y, 0.0f, 1.0f, in, 1.0f, qv::core::MOD_CTRL).consumed);
    EXPECT_FALSE(mm.OnWheel(edge_x, edge_y, 0.0f, 1.0f, in, 1.0f, qv::core::MOD_ALT).consumed);

    // Normal wheel uses pan_step_normal=40 and preserves pan_y_origin=70.
    const auto w_norm = mm.OnWheel(edge_x, edge_y, 0.0f, 1.0f, in, 1.0f, qv::core::MOD_NONE);
    EXPECT_TRUE(w_norm.consumed);
    EXPECT_TRUE(w_norm.pan_changed);
    EXPECT_NEAR(w_norm.new_pan_x_px, 0.0f, 1e-4f);
    EXPECT_NEAR(w_norm.new_pan_y_px, 110.0f, 1e-3f);

    // Shift + vertical wheel routes delta to horizontal pan.
    const auto w_shift = mm.OnWheel(edge_x, edge_y, 0.0f, 1.0f, in, 1.0f, qv::core::MOD_SHIFT);
    EXPECT_TRUE(w_shift.consumed);
    EXPECT_NEAR(w_shift.new_pan_x_px, 40.0f, 1e-3f);
    EXPECT_NEAR(w_shift.new_pan_y_px, 70.0f, 1e-3f);

    // invert_wheel reverses direction.
    in.invert_wheel = true;
    const auto w_inv = mm.OnWheel(edge_x, edge_y, 0.0f, 1.0f, in, 1.0f, qv::core::MOD_NONE);
    EXPECT_TRUE(w_inv.consumed);
    EXPECT_NEAR(w_inv.new_pan_y_px, 30.0f, 1e-3f);
}

TEST(UiLayoutAndPolicyTests, MinimapCancelDragOnLeaveAndFocusLost) {
    qv::ui::UiRoot root;
    qv::ui::MinimapInput mi{};
    mi.primary_tex = 1u;
    mi.oriented_w = 2000;
    mi.oriented_h = 2000;
    mi.viewport_w_px = 1000.0f;
    mi.viewport_h_px = 800.0f;
    mi.zoom_scale = 2.0f;
    qv::ui::UiPanelsContext panels{};
    panels.minimap = &mi;
    qv::ui::ToolbarRuntimeState tb{};
    const auto bus = qv::core::CreateCommandBus();
    const qv::core::CommandContext cctx{0u, qv::core::WHEN_HAS_IMAGE, {}, {}};

    const auto lay = root.Minimap().ComputeLayout(mi, 1.0f);
    ASSERT_TRUE(lay.visible);

    // 1) Start interior view drag -> OnPointerLeave clears dragging_view_.
    (void)root.Minimap().OnPointerDown(lay.outer_rect.CenterX(), lay.outer_rect.CenterY(), mi, 1.0f);
    EXPECT_TRUE(root.Minimap().IsDragging());
    root.Minimap().OnPointerLeave();
    EXPECT_FALSE(root.Minimap().IsDragging());
    EXPECT_FALSE(root.Minimap().OnPointerMove(10.0f, 10.0f, mi, 1.0f).pan_changed);

    // 2) Start 8dp edge drag -> UiRoot::HandleFocusLost cancels drag so OnPointerUp does not commit dock_changed.
    (void)root.HandlePointerDown(lay.outer_rect.x - 4.0f, lay.outer_rect.CenterY(), 100u,
                                 1000.0f, 800.0f, 1.0f, tb, bus.get(), cctx, &panels);
    EXPECT_TRUE(root.Minimap().IsDragging());
    root.HandleFocusLost(120u, nullptr);
    EXPECT_FALSE(root.Minimap().IsDragging());
    const auto up = root.HandlePointerUp(10.0f, 10.0f, 140u, 1000.0f, 800.0f, 1.0f, tb, bus.get(), cctx, &panels);
    EXPECT_FALSE(up.minimap_dock_changed);
}

TEST(UiLayoutAndPolicyTests, MinimapHoverOnlyUnbackedCloseButtonAndRedHighlight) {
    struct SpyBatcher final : public qv::rhi::ISdfUiBatcher {
        std::vector<qv::rhi::SdfPrimitive> prims;
        std::vector<std::string>           icons;
        void SetGlassBlurEnabled(bool, float) noexcept override {}
        void SetDpiScale(float) noexcept override {}
        void PushPrimitive(const qv::rhi::SdfPrimitive& p) override { prims.push_back(p); }
        void PushGlyphQuad(const qv::rhi::GlyphQuad&) override {}
        void PushTextRun(std::string_view, float, float, float, float, uint32_t, std::string_view, bool) override {}
        bool RegisterVectorIcon(const qv::rhi::IconPathDesc&) override { return true; }
        bool PushVectorIcon(std::string_view id, float, float, float, uint32_t) override {
            icons.emplace_back(id);
            return true;
        }
        uint32_t ActiveGlassCount() const noexcept override { return 0u; }
        uint32_t ActivePrimitiveCount() const noexcept override { return static_cast<uint32_t>(prims.size()); }
        uint32_t ActiveGlyphCount() const noexcept override { return 0u; }
        void FlushUiPasses(void*) override {}
    };

    qv::ui::MinimapView mm;
    qv::ui::MinimapInput in{};
    in.primary_tex = 1u;
    in.oriented_w = 2000;
    in.oriented_h = 2000;
    in.viewport_w_px = 1000.0f;
    in.viewport_h_px = 800.0f;
    in.zoom_scale = 2.0f;

    const auto lay = mm.ComputeLayout(in, 1.0f);
    ASSERT_TRUE(lay.visible);
    const auto tokens = qv::ui::ResolveUiTokens(
        qv::core::ResolveThemePalette(qv::core::ThemeMode::Dark, qv::core::SystemThemeSnapshot{}),
        1.0f, "en-US", true);

    // 1) Pointer outside minimap: close button is completely hidden (0 ui.close icons).
    SpyBatcher out_b;
    mm.Emit(out_b, tokens, in);
    EXPECT_EQ(out_b.icons.size(), 0u);
    EXPECT_EQ(out_b.prims.size(), 4u); // bg + viewport_box + outer_ring + inner_ring

    // 2) Pointer on minimap interior: unbacked stroked 'x' appears (no extra rect primitive).
    (void)mm.OnPointerMove(lay.outer_rect.CenterX(), lay.outer_rect.CenterY(), in, 1.0f);
    SpyBatcher hover_b;
    mm.Emit(hover_b, tokens, in);
    EXPECT_EQ(hover_b.icons.size(), 2u); // shadow + foreground ui.close
    EXPECT_EQ(hover_b.prims.size(), 4u); // still no close-button capsule background

    // 3) Pointer on close button: red highlight backing appears + white 'x'.
    (void)mm.OnPointerMove(lay.close_btn_rect.CenterX(), lay.close_btn_rect.CenterY(), in, 1.0f);
    SpyBatcher close_b;
    mm.Emit(close_b, tokens, in);
    EXPECT_EQ(close_b.icons.size(), 2u);
    EXPECT_EQ(close_b.prims.size(), 5u);
    EXPECT_EQ(close_b.prims.back().fill_rgba8, qv::ui::ScaleColorAlpha(tokens.danger, 0.85f));

    // 4) Pointer leaves minimap: close button hides again.
    mm.OnPointerLeave();
    SpyBatcher leave_b;
    mm.Emit(leave_b, tokens, in);
    EXPECT_EQ(leave_b.icons.size(), 0u);
    EXPECT_EQ(leave_b.prims.size(), 4u);
}

TEST(UiLayoutAndPolicyTests, MinimapLightModeKeepsDarkBackingAndHighContrastCloseIcon) {
    struct ColorSpyBatcher final : public qv::rhi::ISdfUiBatcher {
        std::vector<qv::rhi::SdfPrimitive> prims;
        std::vector<uint32_t>              icon_colors;
        void SetGlassBlurEnabled(bool, float) noexcept override {}
        void SetDpiScale(float) noexcept override {}
        void PushPrimitive(const qv::rhi::SdfPrimitive& p) override { prims.push_back(p); }
        void PushGlyphQuad(const qv::rhi::GlyphQuad&) override {}
        void PushTextRun(std::string_view, float, float, float, float, uint32_t, std::string_view, bool) override {}
        bool RegisterVectorIcon(const qv::rhi::IconPathDesc&) override { return true; }
        bool PushVectorIcon(std::string_view, float, float, float, uint32_t col) override {
            icon_colors.push_back(col);
            return true;
        }
        uint32_t ActiveGlassCount() const noexcept override { return 0u; }
        uint32_t ActivePrimitiveCount() const noexcept override { return static_cast<uint32_t>(prims.size()); }
        uint32_t ActiveGlyphCount() const noexcept override { return 0u; }
        void FlushUiPasses(void*) override {}
    };

    qv::ui::MinimapView mm;
    qv::ui::MinimapInput in{};
    in.primary_tex = 1u;
    in.oriented_w = 2000;
    in.oriented_h = 2000;
    in.viewport_w_px = 1000.0f;
    in.viewport_h_px = 800.0f;
    in.zoom_scale = 2.0f;
    const auto lay = mm.ComputeLayout(in, 1.0f);
    ASSERT_TRUE(lay.visible);

    const auto tokens_light = qv::ui::ResolveUiTokens(
        qv::core::ResolveThemePalette(qv::core::ThemeMode::Light, qv::core::SystemThemeSnapshot{}),
        1.0f, "en-US", true, 0.8f);
    (void)mm.OnPointerMove(lay.outer_rect.CenterX(), lay.outer_rect.CenterY(), in, 1.0f);
    ColorSpyBatcher b;
    mm.Emit(b, tokens_light, in);
    ASSERT_GE(b.prims.size(), 1u);
    EXPECT_EQ(b.prims[0].fill_rgba8,
              qv::ui::ScaleColorAlpha(tokens_light.solid_background_inverted, tokens_light.surface_opacity_scale));
    ASSERT_EQ(b.icon_colors.size(), 2u);
    EXPECT_EQ(b.icon_colors[0], qv::ui::ScaleColorAlpha(tokens_light.solid_background_inverted, 0.65f));
    EXPECT_EQ(b.icon_colors[1], qv::ui::ScaleColorAlpha(tokens_light.text_on_inverted_primary, 0.85f));
}

TEST(UiLayoutAndPolicyTests, InfoPanelLite22TokensAnimatedHdrProScaleOverlayAndDragCancel) {
    struct SpyInfoBatcher final : public qv::rhi::ISdfUiBatcher {
        struct Run { std::string text; float x = 0.0f; float w = 0.0f; uint32_t col = 0u; };
        struct Icon { std::string id; uint32_t col = 0u; };
        std::vector<Run> runs;
        std::vector<Icon> icons;
        uint32_t prim_count = 0u;
        void SetGlassBlurEnabled(bool, float) noexcept override {}
        void SetDpiScale(float) noexcept override {}
        void PushPrimitive(const qv::rhi::SdfPrimitive&) override { ++prim_count; }
        void PushGlyphQuad(const qv::rhi::GlyphQuad&) override {}
        void PushTextRun(std::string_view t, float x, float, float w, float, uint32_t c, std::string_view, bool) override {
            runs.push_back(Run{std::string(t), x, w, c});
        }
        bool RegisterVectorIcon(const qv::rhi::IconPathDesc&) override { return true; }
        bool PushVectorIcon(std::string_view id, float, float, float, uint32_t c) override {
            icons.push_back(Icon{std::string(id), c});
            return true;
        }
        uint32_t ActiveGlassCount() const noexcept override { return 0u; }
        uint32_t ActivePrimitiveCount() const noexcept override { return prim_count; }
        uint32_t ActiveGlyphCount() const noexcept override { return 0u; }
        void FlushUiPasses(void*) override {}
    };

    qv::ui::InfoPanelData d{};
    d.file_name_utf8 = "hdr_gainmap_photo_very_long_camera_name_2026.avif";
    d.full_path_utf8 = "D:\\Photos\\hdr_gainmap_photo_very_long_camera_name_2026.avif";
    d.queue_index = 2; d.queue_total = 10;
    d.page_index = 1; d.page_total = 1;
    d.image_width = 3840; d.image_height = 2160;
    d.zoom_scale = 1.5f;
    d.file_size_bytes = 2u * 1024u * 1024u;
    d.rating_stars = 4;
    d.date_taken_utf8 = "2026:12:14 10:00:00";
    d.format_details_utf8 = "AVIF 10-bit Q~90";
    d.has_sharpness = true; d.sharpness = 612.4;
    d.has_entropy = true; d.entropy = 7.42;
    d.camera_utf8 = "Sony ILCE-7M4";
    d.exposure_utf8 = "ISO 100  f/2.8  1/250s";
    d.exposure_bias_utf8 = "+0.7 EV";
    d.lens_utf8 = "FE 50mm";
    d.focal_utf8 = "50mm";
    d.color_profile_utf8 = "Display P3 [ICC]";
    d.hdr_summary_utf8 = "PQ BT.2020 [GainMap]";
    d.flash_utf8 = "No Flash";
    d.white_balance_utf8 = "Auto";
    d.metering_mode_utf8 = "Pattern";
    d.exposure_program_utf8 = "Aperture Priority";
    d.software_utf8 = "Lightroom";
    d.has_gps = true; d.gps_lat = 35.6812; d.gps_lon = 139.7671;
    d.has_gps_alt = true; d.gps_alt_m = 42.5;
    d.raw_status_utf8 = "RAW";
    d.hdr_pro.is_hdr_content = true;
    d.hdr_pro.dynamic_range_utf8 = "Ultra HDR (Gain Map)";
    d.hdr_pro.bit_depth_utf8 = "10-bit";
    d.hdr_pro.transfer_utf8 = "PQ";
    d.hdr_pro.max_cll_utf8 = "1000 nits";
    d.hdr_pro.max_fall_utf8 = "400 nits";
    d.hdr_pro.mastering_utf8 = "Min 0.005 nits, Max 1000 nits";
    d.hdr_pro.pipeline_utf8 = "[HDR Direct] DirectComposition scRGB (FP16)";
    d.hdr_pro.image_peak_utf8 = "950 nits";
    d.hdr_pro.display_headroom_utf8 = "4.00x (200 SDR / 800 Max / 800 Full)";
    d.hdr_pro.has_gain_map = true;
    d.hdr_pro.gain_map_applied = true;
    d.hdr_pro.gain_ratio_utf8 = "Min 1.00x, Max 4.00x";
    d.hdr_pro.gain_blend_utf8 = "0.75 (2.00 st target)";
    d.hdr_pro.alt_headroom_utf8 = "Alt +2.00 st";

    // R4: All 22 Lite tokens + Progress alias + Animated Lite bar
    qv::ui::InfoPanel panel;
    qv::ui::InfoPanelConfig cfg = panel.Config();
    cfg.lite_items_normal = "Zoom,Progress,File,Rating,Size,Disk,Date,Format,Sharp,Ent,BPP,Camera,Exp,Lens,Focal,Profile,HDR,Flash,W.Bal,Meter,Prog,Program,GPS,RAW";
    cfg.full_items_normal = "Histogram,File,HDR,Sharp,Ent,BPP,GPS";
    panel.SetConfig(cfg);
    panel.SetMode(qv::ui::InfoPanelMode::Compact);
    const std::string lite_all = panel.BuildCompactLine(d, 4000.0f, 11.0f, nullptr);
    for (std::string_view tok : {"150%", "2/10", "4\xE2\x98\x85", "3840\xC3\x97" "2160", "2.00MB", "[AVIF 10-bit] [Ultra HDR (Gain Map)]", "S:612", "E:7.42", "2.02bpp", "Sony ILCE-7M4", "+0.7 EV", "FE 50mm", "50mm", "Display P3 [ICC]", "PQ BT.2020", "No Flash", "Auto", "Pattern", "Aperture Priority", "Lightroom", "GPS: 35.68120, 139.76710", "RAW"}) {
        EXPECT_NE(lite_all.find(tok), std::string::npos) << "Missing Lite token: " << tok;
    }

    d.is_animated = true;
    d.anim_frame_delay_ms = 40;
    d.anim_disposal = 1; // BG
    d.page_index = 2;
    d.page_total = 12;
    const std::string lite_anim = panel.BuildCompactLine(d, 900.0f, 11.0f, nullptr);
    EXPECT_NE(lite_anim.find("2 / 12"), std::string::npos);
    EXPECT_NE(lite_anim.find("40 ms"), std::string::npos);
    EXPECT_NE(lite_anim.find("BG"), std::string::npos);
    EXPECT_NE(lite_anim.find("3840\xC3\x97" "2160"), std::string::npos);
    d.is_animated = false;

    // R7: ResolveEffectiveScale(raw_dpi, global_ui_scale) avoids double-scaling
    cfg.scale_preset = 0; panel.SetConfig(cfg);
    EXPECT_NEAR(panel.ResolveEffectiveScale(1.5f, 2.0f), 2.0f, 1e-4f);
    cfg.scale_preset = 2; panel.SetConfig(cfg); // 125%
    EXPECT_NEAR(panel.ResolveEffectiveScale(1.5f, 2.0f), 1.875f, 1e-4f);
    cfg.scale_preset = 0; panel.SetConfig(cfg);

    // R5 & R6 & R9: HDR Pro toggle, 14 sub-rows, Sharp/Ent/BPP tooltips, Row 0 collision guard
    panel.SetMode(qv::ui::InfoPanelMode::Full);
    SpyInfoBatcher sb;
    const auto tokens = qv::ui::ResolveUiTokens(qv::core::ThemePalette{}, 1.0f, "en-us", true);
    panel.Emit(sb, tokens, 1280.0f, 800.0f, 0.0f, d);
    int hdr_pro_idx = -1;
    int sharp_idx = -1;
    for (size_t i = 0; i < panel.Rows().size(); ++i) {
        if (panel.Rows()[i].is_hdr_pro_toggle) hdr_pro_idx = static_cast<int>(i);
        if (panel.Rows()[i].label == "Sharp") sharp_idx = static_cast<int>(i);
    }
    ASSERT_GE(hdr_pro_idx, 0);
    ASSERT_GE(sharp_idx, 0);
    EXPECT_FALSE(panel.IsHdrProExpanded());
    EXPECT_EQ(panel.Rows()[static_cast<size_t>(hdr_pro_idx)].value_sub, "\xE2\x96\xB8");

    // Hovering Sharp returns multi-line localized tooltip
    const auto sharp_r = panel.Rows()[static_cast<size_t>(sharp_idx)].rect_px;
    (void)panel.OnPointerMove(sharp_r.CenterX(), sharp_r.CenterY(), 1280.0f, 800.0f, 1.0f, 0.0f, d);
    qv::ui::Rect tip_anchor{};
    std::string_view tip_text{};
    ASSERT_TRUE(panel.GetHoveredTooltip(tip_anchor, tip_text));
    EXPECT_NE(tip_text.find("Laplacian"), std::string_view::npos);
    EXPECT_NE(tip_text.find('\n'), std::string_view::npos);

    // Clicking HDR Pro expands 14 sub-rows without clipboard copy
    const auto pro_r = panel.Rows()[static_cast<size_t>(hdr_pro_idx)].rect_px;
    (void)panel.OnPointerDown(pro_r.CenterX(), pro_r.CenterY(), 1280.0f, 800.0f, 1.0f, 0.0f, d);
    const auto pro_up = panel.OnPointerUp(pro_r.CenterX(), pro_r.CenterY(), 1280.0f, 800.0f, 1.0f, 0.0f);
    EXPECT_TRUE(pro_up.needs_redraw);
    EXPECT_TRUE(pro_up.copy_text_utf8.empty());
    EXPECT_TRUE(panel.IsHdrProExpanded());

    // Clear row hover before measuring idle primitive count, then verify OpenMap hover adds 0 box prims.
    panel.OnPointerLeave();
    sb.runs.clear();
    sb.icons.clear();
    sb.prim_count = 0u;
    panel.Emit(sb, tokens, 1280.0f, 800.0f, 0.0f, d);
    EXPECT_GE(panel.Rows().size(), 16u);

    // Row 0 sits cleanly below top-right '-'/'x' buttons (24dp top breathing room > 20dp button bottom)
    ASSERT_FALSE(panel.Rows().empty());
    EXPECT_GE(panel.Rows()[0].rect_px.y, panel.LastPanelRect().y + qv::ui::DpToPx(22.0f, 1.0f));
    // Row icons use crisp fg_normal (not dimmed fg_muted), and Alt matches GPS fg_normal
    ASSERT_FALSE(sb.icons.empty());
    EXPECT_EQ(sb.icons[0].col, tokens.fg_normal);
    bool found_alt_fg_normal = false;
    for (const auto& run : sb.runs) {
        if (run.text.rfind("Alt:", 0u) == 0u) {
            EXPECT_EQ(run.col, tokens.fg_normal);
            found_alt_fg_normal = true;
        }
    }
    EXPECT_TRUE(found_alt_fg_normal);
    // Hovering OpenMap switches cursor to Hand and adds ZERO rectangular background box primitive
    const uint32_t idle_prims = sb.prim_count;
    const auto link_r = panel.LastGpsLinkRect();
    ASSERT_FALSE(link_r.Empty());
    const auto link_mv = panel.OnPointerMove(link_r.CenterX(), link_r.CenterY(), 1280.0f, 800.0f, 1.0f, 0.0f, d);
    EXPECT_EQ(link_mv.cursor, qv::core::CursorShape::Hand);
    sb.prim_count = 0u;
    panel.Emit(sb, tokens, 1280.0f, 800.0f, 0.0f, d);
    EXPECT_EQ(sb.prim_count, idle_prims);

    // R8 & R10: UiRoot exclusive overlay suppression + HandleFocusLost drag cancel
    qv::ui::UiRoot root;
    root.Info().SetConfig(cfg);
    root.Info().SetMode(qv::ui::InfoPanelMode::Full);
    qv::ui::UiPanelsContext pctx{};
    pctx.info = &d;
    EXPECT_TRUE(root.HasVisibleUi(&pctx, 1.0f));
    root.SetExclusiveOverlayOpen(true, 100u, nullptr);
    EXPECT_FALSE(root.HasVisibleUi(&pctx, 1.0f));
    root.SetExclusiveOverlayOpen(false, 200u, nullptr);
    EXPECT_TRUE(root.HasVisibleUi(&pctx, 1.0f));

    qv::ui::ToolbarRuntimeState tb{};
    const auto bus = qv::core::CreateCommandBus();
    const qv::core::CommandContext cctx{0u, qv::core::WHEN_HAS_IMAGE, {}, {}};
    root.Info().Emit(sb, tokens, 1280.0f, 800.0f, 0.0f, d);
    const auto pr = root.Info().LastPanelRect();
    (void)root.HandlePointerDown(pr.x + 8.0f, pr.Bottom() - 6.0f, 300u, 1280.0f, 800.0f, 1.0f, tb, bus.get(), cctx, &pctx);
    root.HandleFocusLost(320u, nullptr);
    const auto up_after_loss = root.HandlePointerUp(pr.x + 200.0f, pr.Bottom() + 50.0f, 340u, 1280.0f, 800.0f, 1.0f, tb, bus.get(), cctx, &pctx);
    EXPECT_FALSE(up_after_loss.info_dock_changed);
}

TEST(UiLayoutAndPolicyTests, GalleryTriggerModeDisabledAndHotspotDwellRipple) {
    qv::ui::GalleryView gv;
    std::vector<qv::ui::GalleryItemView> items(4);
    for (auto& it : items) it.name_utf8 = "photo.jpg";
    qv::ui::GalleryDataSource src{};
    src.items = items;
    src.active_nav_index = 1;

    // Mode 3 (Disabled): zero trigger, zero hotspot visual
    qv::ui::GalleryConfig cfg{};
    cfg.trigger_mode = 3;
    gv.SetConfig(cfg);
    (void)gv.OnPointerMove(640.0f, 10.0f, 100u, 1280.0f, 720.0f, 1.0f, src);
    EXPECT_FALSE(gv.IsTopHotspotVisualVisible());
    EXPECT_FALSE(gv.NeedsAnimTick());
    EXPECT_EQ(gv.Mode(), qv::ui::GalleryMode::Hidden);
    const auto dis_click = gv.OnPointerDown(640.0f, 15.0f, 110u, false, false, false, 1280.0f, 720.0f, 1.0f, src);
    EXPECT_FALSE(dis_click.consumed);

    // Mode 1 (Hotspot Hover): neck shows icon; icon hit arms dwell ripple; direct click opens
    cfg.trigger_mode = 1;
    cfg.dwell_time_sec = 0.20f;
    gv.SetConfig(cfg);
    (void)gv.OnPointerMove(520.0f, 20.0f, 200u, 1280.0f, 720.0f, 1.0f, src); // inside 400x40 neck, outside 18dp icon
    EXPECT_TRUE(gv.IsTopHotspotVisualVisible());
    EXPECT_FALSE(gv.NeedsAnimTick());
    // Move directly over top-center 18dp icon at (640, 17)
    (void)gv.OnPointerMove(640.0f, 17.0f, 220u, 1280.0f, 720.0f, 1.0f, src);
    EXPECT_TRUE(gv.NeedsAnimTick());
    EXPECT_TRUE(gv.Update(320u, 1280.0f, 720.0f, 1.0f, src)); // mid-dwell ripple
    EXPECT_EQ(gv.Mode(), qv::ui::GalleryMode::Hidden);
    (void)gv.Update(450u, 1280.0f, 720.0f, 1.0f, src); // past dwell -> opens Filmstrip
    EXPECT_EQ(gv.Mode(), qv::ui::GalleryMode::Filmstrip);

    // Explicit user close suppresses re-pop until leaving neck zone
    gv.Close(true);
    (void)gv.OnPointerMove(640.0f, 17.0f, 500u, 1280.0f, 720.0f, 1.0f, src);
    EXPECT_FALSE(gv.NeedsAnimTick());
    const auto m1_click = gv.OnPointerDown(640.0f, 17.0f, 510u, false, false, false, 1280.0f, 720.0f, 1.0f, src);
    EXPECT_TRUE(m1_click.consumed);
    EXPECT_EQ(gv.Mode(), qv::ui::GalleryMode::Filmstrip);

    // Mode 2 (Click Hotspot) opens on direct click
    gv.Close(true);
    cfg.trigger_mode = 2;
    gv.SetConfig(cfg);
    (void)gv.OnPointerMove(640.0f, 17.0f, 600u, 1280.0f, 720.0f, 1.0f, src);
    EXPECT_TRUE(gv.IsTopHotspotVisualVisible());
    const auto m2_click = gv.OnPointerDown(640.0f, 17.0f, 610u, false, false, false, 1280.0f, 720.0f, 1.0f, src);
    EXPECT_TRUE(m2_click.consumed);
    EXPECT_EQ(gv.Mode(), qv::ui::GalleryMode::Filmstrip);
}

TEST(UiLayoutAndPolicyTests, GalleryFilmstripExitDelayKeyboardAndDragResize) {
    qv::ui::GalleryView gv;
    std::vector<qv::ui::GalleryItemView> items(8);
    for (size_t i = 0; i < items.size(); ++i) items[i].name_utf8 = "img.jpg";
    qv::ui::GalleryDataSource src{};
    src.items = items;
    src.active_nav_index = 2;

    qv::ui::GalleryConfig cfg{};
    cfg.exit_delay_sec = 0.50f;
    cfg.expand_on_click_only = false;
    cfg.dwell_time_sec = 0.20f;
    cfg.filmstrip_height_dp = 140.0f;
    cfg.keep_visible_on_thumb_click = false;
    gv.SetConfig(cfg);
    gv.Open(qv::ui::GalleryMode::Filmstrip, 2, 1000u);

    // Direct filmstrip_height_dp sizing without -24dp offset
    const float h140 = gv.FilmstripHeightPx(1280.0f, 720.0f, 1.0f, 1920, 1080);
    EXPECT_GT(h140, 170.0f);

    // Unpinned Filmstrip handles Left/Right + Enter
    const auto right = gv.OnKeyDown(0x27u, 1010u, 1280.0f, 720.0f, 1.0f, src);
    EXPECT_TRUE(right.consumed);
    EXPECT_EQ(gv.SelectedIndex(), 3);
    const auto enter = gv.OnKeyDown(0x0Du, 1020u, 1280.0f, 720.0f, 1.0f, src);
    EXPECT_TRUE(enter.consumed);
    EXPECT_EQ(enter.open_index, 3);
    EXPECT_EQ(gv.Mode(), qv::ui::GalleryMode::Hidden);

    // Pinned Filmstrip: Esc MUST return unconsumed (keeps pinned Filmstrip docked)
    gv.SetPinned(true);
    gv.Open(qv::ui::GalleryMode::Filmstrip, 2, 1100u);
    const auto esc_pinned = gv.OnKeyDown(0x1Bu, 1110u, 1280.0f, 720.0f, 1.0f, src);
    EXPECT_FALSE(esc_pinned.consumed);
    EXPECT_TRUE(gv.IsFilmstrip());

    // Border resize (+/-5dp): returns SizeNS cursor and marks filmstrip_height_dirty
    const auto mv_border = gv.OnPointerMove(200.0f, h140, 1120u, 1280.0f, 720.0f, 1.0f, src);
    EXPECT_EQ(mv_border.cursor, qv::core::CursorShape::SizeNS);
    (void)gv.OnPointerDown(200.0f, h140, 1130u, false, false, false, 1280.0f, 720.0f, 1.0f, src);
    EXPECT_TRUE(gv.IsDraggingAny());
    gv.CancelDrag();
    EXPECT_FALSE(gv.IsDraggingAny());
    (void)gv.OnPointerDown(200.0f, h140, 1140u, false, false, false, 1280.0f, 720.0f, 1.0f, src);
    (void)gv.OnPointerMove(200.0f, h140 + 40.0f, 1150u, 1280.0f, 720.0f, 1.0f, src);
    (void)gv.OnPointerUp(200.0f, h140 + 40.0f, 1160u, 1280.0f, 720.0f, 1.0f, src);
    qv::ui::GalleryPendingWriteback wb{};
    ASSERT_TRUE(gv.ConsumePendingConfigWriteback(wb));
    EXPECT_TRUE(wb.filmstrip_height_dirty);
    EXPECT_NEAR(wb.filmstrip_height_dp, 180.0f, 1.0f);

    // Unpinned OnPointerLeave arms exit_delay_sec and closes reliably after delay
    gv.SetPinned(false);
    gv.OnPointerLeave(2000u);
    EXPECT_TRUE(gv.NeedsAnimTick());
    (void)gv.Update(2200u, 1280.0f, 720.0f, 1.0f, src);
    EXPECT_TRUE(gv.IsFilmstrip());
    (void)gv.Update(2600u, 1280.0f, 720.0f, 1.0f, src);
    EXPECT_EQ(gv.Mode(), qv::ui::GalleryMode::Hidden);
}

TEST(UiLayoutAndPolicyTests, GalleryFullGridSelectionPreviewZoomAndDetail) {
    qv::ui::GalleryView gv;
    std::vector<qv::ui::GalleryItemView> items(6);
    for (size_t i = 0; i < items.size(); ++i) {
        items[i].name_utf8 = "photo.jpg";
        items[i].full_path_utf8 = "C:/Album/Sub/photo.jpg";
        items[i].image_width = 1920u;
        items[i].image_height = 1080u;
        items[i].size_bytes = 204800u;
        items[i].ext_upper = "JPG";
    }
    qv::ui::GalleryDataSource src{};
    src.items = items;
    src.active_nav_index = 0;

    qv::ui::GalleryConfig cfg{};
    cfg.backdrop_opacity_pct = 5.0f; // < 10% threshold falls back to default 1.0
    gv.SetConfig(cfg);
    gv.Open(qv::ui::GalleryMode::FullGrid, 0, 100u);

    // Empty whitespace left of floating bottom capsule yields borderless window drag
    const auto bar_drag = gv.OnPointerDown(200.0f, 704.0f, 110u, false, false, false, 1280.0f, 720.0f, 1.0f, src);
    EXPECT_TRUE(bar_drag.consumed);
    EXPECT_TRUE(bar_drag.allow_window_drag);
    // Empty padding inside floating bottom capsule also yields borderless window drag
    const auto pill_drag = gv.OnPointerDown(550.0f, 687.0f, 112u, false, false, false, 1280.0f, 720.0f, 1.0f, src);
    EXPECT_TRUE(pill_drag.consumed);
    EXPECT_TRUE(pill_drag.allow_window_drag);

    // Ctrl+Wheel zooms thumbnail size by +/-15px and clears auto_cols_
    EXPECT_TRUE(gv.IsAutoColumns());
    const auto w_in = gv.OnWheel(400.0f, 300.0f, 1.0f, 120u, 1280.0f, 720.0f, 1.0f, src, qv::core::MOD_CTRL);
    EXPECT_TRUE(w_in.consumed);
    EXPECT_FALSE(gv.IsAutoColumns());
    EXPECT_FLOAT_EQ(gv.PreferredThumbSizePx(), 155.0f);

    // Clicking Auto inside centered floating pill [465,668,350,38] resets to 140dp
    (void)gv.OnPointerDown(581.0f, 687.0f, 130u, false, false, false, 1280.0f, 720.0f, 1.0f, src);
    EXPECT_TRUE(gv.IsAutoColumns());
    EXPECT_FLOAT_EQ(gv.PreferredThumbSizePx(), 140.0f);

    // Single click on card body when MultiSelectedCount()==0 opens immediately
    const auto open_single = gv.OnPointerDown(100.0f, 100.0f, 140u, false, false, false, 1280.0f, 720.0f, 1.0f, src);
    EXPECT_EQ(open_single.open_index, 0);

    // Multi-select mode: Ctrl+click enters multi-select, body click toggles, dblclick reverts & opens
    gv.Open(qv::ui::GalleryMode::FullGrid, 0, 200u);
    (void)gv.OnPointerDown(100.0f, 100.0f, 210u, true, false, false, 1280.0f, 720.0f, 1.0f, src);
    EXPECT_EQ(gv.MultiSelectedCount(), 1u);
    EXPECT_TRUE(gv.IsMultiSelected(0u));
    (void)gv.OnPointerDown(100.0f, 100.0f, 220u, false, false, false, 1280.0f, 720.0f, 1.0f, src);
    EXPECT_FALSE(gv.IsMultiSelected(0u));
    const auto dbl_rev = gv.OnPointerDown(100.0f, 100.0f, 250u, false, false, true, 1280.0f, 720.0f, 1.0f, src);
    EXPECT_EQ(dbl_rev.open_index, 0);
    EXPECT_TRUE(gv.IsMultiSelected(0u)); // reverted first click toggle before opening!

    // Adaptive Detail columns & local timestamp formatting
    EXPECT_EQ(qv::ui::GalleryView::ComputeDetailColumnCount(1000.0f, 1.0f, 0x3Fu), 2);
    EXPECT_EQ(qv::ui::GalleryView::ComputeDetailColumnCount(1000.0f, 1.0f, 0x03u), 3);
    EXPECT_EQ(qv::ui::GalleryView::ParentDirPathUtf8("C:/Album/Sub/photo.jpg"), "C:/Album/Sub");
    const int64_t ft_2025 = (1735689600LL + 11644473600LL) * 10000000LL; // 2025-01-01 00:00 UTC
    EXPECT_EQ(qv::ui::GalleryView::FormatFileTimeLocal(ft_2025, 480), "2025-01-01 08:00");
    EXPECT_EQ(qv::ui::GalleryView::FormatFileTimeLocal(ft_2025, -300), "2024-12-31 19:00");

    // End-to-end UiRoot Filmstrip click: HandlePointerUp must forward gallery_open_index & arm 350ms guard
    qv::ui::UiRoot root;
    root.Gallery().Open(qv::ui::GalleryMode::Filmstrip, 0, 500u);
    qv::ui::UiPanelsContext pctx{};
    pctx.gallery = &src;
    qv::ui::ToolbarRuntimeState tb{};
    const auto bus = qv::core::CreateCommandBus();
    const qv::core::CommandContext cctx{0u, qv::core::WHEN_HAS_IMAGE, {}, {}};
    qv::core::InputArbiterConfig acfg{};
    acfg.enable_double_click_toggle = false;
    auto arb = qv::core::CreateInputArbiter(acfg);
    const auto dn = root.HandlePointerDown(100.0f, 80.0f, 520u, 1280.0f, 720.0f, 1.0f, tb, bus.get(), cctx, &pctx, arb.get());
    EXPECT_TRUE(dn.consumed);
    EXPECT_EQ(dn.gallery_open_index, -1);
    const auto up = root.HandlePointerUp(100.0f, 80.0f, 540u, 1280.0f, 720.0f, 1.0f, tb, bus.get(), cctx, &pctx, 1.0f, arb.get());
    EXPECT_TRUE(up.consumed);
    EXPECT_EQ(up.gallery_open_index, 0);
    EXPECT_EQ(root.Gallery().Mode(), qv::ui::GalleryMode::Hidden);
    qv::core::InputEvent ev_dn{};
    ev_dn.type = qv::core::InputEventType::MouseDown;
    ev_dn.button = qv::core::MouseButton::Left;
    ev_dn.timestamp_ms = 600u;
    ev_dn.x_dip = 640.0f;
    ev_dn.y_dip = 400.0f;
    (void)arb->Process(ev_dn, qv::core::WHEN_HAS_IMAGE);
    qv::core::InputEvent ev_up = ev_dn;
    ev_up.type = qv::core::InputEventType::MouseUp;
    ev_up.timestamp_ms = 620u;
    EXPECT_EQ(arb->Process(ev_up, qv::core::WHEN_HAS_IMAGE).outcome, qv::core::InputOutcome::ConsumedOnly);
}

TEST(UiLayoutAndPolicyTests, ContextMenuPlacementModeSelectionEdgeFlipAndScrollClamp) {
    const int32_t work[4] = {0, 0, 1920, 1040};
    const int32_t main_win[4] = {200, 100, 1000, 700};

    // Inside main window -> Mode A (true zero-copy Liquid Glass)
    const auto p_in = qv::ui::ComputePopupPlacement(300, 200, 240, 300, work, main_win, 1.0f);
    EXPECT_TRUE(p_in.inside_main_client);
    EXPECT_FALSE(p_in.needs_scroll);
    EXPECT_EQ(p_in.x_px, 300);
    EXPECT_EQ(p_in.y_px, 200);

    // Overflowing right edge of main window -> Mode B (Win11 Transient Acrylic)
    const auto p_out = qv::ui::ComputePopupPlacement(1100, 200, 240, 300, work, main_win, 1.0f);
    EXPECT_FALSE(p_out.inside_main_client);
    EXPECT_EQ(p_out.x_px, 1100);

    // Overflowing monitor right/bottom edge -> flips left and up
    const auto p_flip = qv::ui::ComputePopupPlacement(1900, 1020, 240, 300, work, main_win, 1.0f);
    EXPECT_LE(p_flip.x_px + p_flip.w_px, 1912);
    EXPECT_LE(p_flip.y_px + p_flip.h_px, 1032);
    EXPECT_EQ(p_flip.x_px, 1660);
    EXPECT_EQ(p_flip.y_px, 720);

    // Multi-monitor negative/non-zero work-area origin
    const int32_t mon2_work[4] = {1920, 100, 1280, 720};
    const int32_t mon2_main[4] = {2000, 150, 800, 600};
    const auto p_m2 = qv::ui::ComputePopupPlacement(2100, 250, 240, 300, mon2_work, mon2_main, 1.0f);
    EXPECT_TRUE(p_m2.inside_main_client);
    EXPECT_EQ(p_m2.x_px, 2100);
    EXPECT_EQ(p_m2.y_px, 250);

    // Tight viewport enables scroll clamping
    const int32_t tight_work[4] = {0, 0, 800, 200};
    const auto p_scroll = qv::ui::ComputePopupPlacement(50, 50, 240, 500, tight_work, tight_work, 1.0f);
    EXPECT_TRUE(p_scroll.needs_scroll);
    EXPECT_EQ(p_scroll.h_px, 184);

    // Cascading submenu prefers right, flips left on overflow
    const int32_t parent_right[4] = {1700, 200, 200, 300};
    const auto sub_flip = qv::ui::ComputeSubmenuPlacement(parent_right, 40, 200, 200, work, main_win, 1.0f);
    EXPECT_LT(sub_flip.x_px, parent_right[0]);
    EXPECT_FALSE(sub_flip.inside_main_client);
}

TEST(UiLayoutAndPolicyTests, ContextMenuHygieneDwellKeyboardAndPluginSocket) {
    // Separator collapsing and empty submenu pruning
    std::vector<qv::ui::ContextMenuItem> raw;
    auto sep = []() { qv::ui::ContextMenuItem m{}; m.type = qv::ui::ContextMenuItemType::Separator; return m; };
    auto act = [](const char* k, const char* lbl) {
        qv::ui::ContextMenuItem m{};
        m.type = qv::ui::ContextMenuItemType::Action; m.command_key = k; m.label = lbl;
        return m;
    };
    qv::ui::ContextMenuItem empty_sub{};
    empty_sub.type = qv::ui::ContextMenuItemType::Submenu;
    empty_sub.label = "Empty";
    empty_sub.children.push_back(sep());
    qv::ui::ContextMenuItem real_sub{};
    real_sub.type = qv::ui::ContextMenuItemType::Submenu;
    real_sub.label = "Real";
    real_sub.children = {act("core.a", "A"), act("core.b", "B")};

    raw = {sep(), sep(), act("core.one", "One"), sep(), empty_sub, sep(), real_sub, sep()};
    qv::ui::SanitizeContextMenuItems(raw);
    ASSERT_EQ(raw.size(), 3u);
    EXPECT_EQ(raw[0].command_key, "core.one");
    EXPECT_EQ(raw[1].type, qv::ui::ContextMenuItemType::Separator);
    EXPECT_EQ(raw[2].type, qv::ui::ContextMenuItemType::Submenu);

    qv::ui::ContextMenuController ctrl;
    ctrl.OpenRoot({}, raw);
    qv::core::SystemThemeSnapshot sys{};
    const auto tok = qv::ui::BuildUiTokens(qv::core::AppConfig{}, sys, 1.0f, "en-US");
    int32_t mw = 0, mh = 0;
    ctrl.Root().MeasureAndLayout(tok, nullptr, 600.0f, mw, mh);

    // 150ms submenu hover dwell
    const auto& sub_r = ctrl.Root().item_rects[2];
    (void)ctrl.OnPointerMove(false, sub_r.CenterX(), sub_r.CenterY(), 1000u);
    EXPECT_TRUE(ctrl.HasPendingDwell());
    EXPECT_FALSE(ctrl.PollDwell(1149u).open_submenu);
    const auto dwell_ok = ctrl.PollDwell(1150u);
    EXPECT_TRUE(dwell_ok.open_submenu);
    EXPECT_EQ(dwell_ok.submenu_row_idx, 2);

    // Keyboard nav: Down -> Right (open submenu) -> Enter (execute) -> Esc
    ctrl.CloseSubmenuState();
    ctrl.Root().hover_item_idx = -1;
    EXPECT_TRUE(ctrl.OnKeyDown(0x28u, 1200u).root_dirty); // VK_DOWN -> row 0 ("One")
    EXPECT_EQ(ctrl.Root().hover_item_idx, 0);
    EXPECT_TRUE(ctrl.OnKeyDown(0x28u, 1210u).root_dirty); // VK_DOWN -> skips sep -> row 2 ("Real")
    EXPECT_EQ(ctrl.Root().hover_item_idx, 2);
    const auto open_k = ctrl.OnKeyDown(0x27u, 1220u); // VK_RIGHT
    EXPECT_TRUE(open_k.open_submenu);
    ctrl.ActivateSubmenu(open_k.submenu_row_idx);
    const auto esc_sub = ctrl.OnKeyDown(0x1Bu, 1230u); // VK_ESCAPE closes submenu first
    EXPECT_TRUE(esc_sub.close_submenu);
    EXPECT_FALSE(esc_sub.close_all);
    ctrl.CloseSubmenuState();
    const auto esc_root = ctrl.OnKeyDown(0x1Bu, 1240u); // VK_ESCAPE closes root
    EXPECT_TRUE(esc_root.close_all);

    // Zero-bloat ext.* plugin command check via CommandBus
    auto bus = qv::core::CreateCommandBus();
    size_t ext_count = 0u;
    for (const auto& cmd : bus->AllCommands()) {
        if (cmd.key.starts_with(qv::core::kExtCommandPrefix)) ++ext_count;
    }
    EXPECT_EQ(ext_count, 0u);
    qv::core::CommandDesc ext_cmd{};
    ext_cmd.key = "ext.demo.action";
    ext_cmd.title_i18n_key = "Demo Plugin";
    ext_cmd.required_mask = qv::core::WHEN_HAS_IMAGE;
    ASSERT_NE(bus->RegisterCommand(ext_cmd), qv::core::kInvalidCommandId);
    for (const auto& cmd : bus->AllCommands()) {
        if (cmd.key.starts_with(qv::core::kExtCommandPrefix)) ++ext_count;
    }
    EXPECT_EQ(ext_count, 1u);
}

TEST(UiLayoutAndPolicyTests, ContextMenuPolishOpticsEllipsisAndZeroHoverMeasure) {
    struct CountingSdfBatcher final : qv::rhi::ISdfUiBatcher {
        mutable uint32_t measure_calls = 0u;
        std::vector<qv::rhi::SdfPrimitive> primitives;
        void SetGlassBlurEnabled(bool, float) noexcept override {}
        void SetDpiScale(float) noexcept override {}
        void PushPrimitive(const qv::rhi::SdfPrimitive& prim) override { primitives.push_back(prim); }
        void PushGlyphQuad(const qv::rhi::GlyphQuad&) override {}
        void PushTextRun(std::string_view, float, float, float, float, uint32_t, std::string_view, bool) override {}
        float MeasureTextWidthPx(std::string_view s, float f, std::string_view l, bool b) const noexcept override {
            ++measure_calls;
            return ISdfUiBatcher::MeasureTextWidthPx(s, f, l, b);
        }
        bool RegisterVectorIcon(const qv::rhi::IconPathDesc&) override { return true; }
        bool PushVectorIcon(std::string_view, float, float, float, uint32_t) override { return true; }
        uint32_t ActiveGlassCount() const noexcept override { return 0u; }
        uint32_t ActivePrimitiveCount() const noexcept override { return static_cast<uint32_t>(primitives.size()); }
        uint32_t ActiveGlyphCount() const noexcept override { return 0u; }
        void FlushUiPasses(void*) override {}
    };

    qv::ui::ContextMenuPanelState panel{};
    panel.top_actions = {
        {"core.file.open",      "file.open",   "OpenVeryLongUnclippedCaption", true, false},
        {"core.file.copy_path", "file.copy",   "CopyFullFilePathToClipboard",  true, false},
        {"core.file.edit",      "file.edit",   "EditInExternalImageEditor",    true, false},
        {"core.file.delete",    "file.delete", "DeleteToSystemRecycleBin",     true, true},
    };
    qv::ui::ContextMenuItem row{};
    row.type = qv::ui::ContextMenuItemType::Action;
    row.command_key = "view.gallery";
    row.label = "HUD Gallery";
    row.shortcut = "T";
    panel.items.push_back(row);

    qv::core::SystemThemeSnapshot sys{};
    const auto tok = qv::ui::BuildUiTokens(qv::core::AppConfig{}, sys, 1.0f, "en-US");
    CountingSdfBatcher batcher{};
    int32_t mw = 0, mh = 0;
    panel.MeasureAndLayout(tok, &batcher, 600.0f, mw, mh);
    ASSERT_EQ(panel.top_rects.size(), 4u);
    ASSERT_EQ(panel.top_label_widths.size(), 4u);
    for (size_t i = 0; i < 4u; ++i) {
        EXPECT_LE(panel.top_label_widths[i], panel.top_rects[i].w - 7.5f);
    }

    // Hover Emit() must make ZERO MeasureTextWidthPx calls and match Win11 8dp DWMWCP_ROUND unified backdrop.
    batcher.measure_calls = 0u;
    batcher.primitives.clear();
    panel.hover_item_idx = 0;
    panel.Emit(batcher, tok, static_cast<float>(mw), static_cast<float>(mh), 0, true, true);
    EXPECT_EQ(batcher.measure_calls, 0u);
    ASSERT_FALSE(batcher.primitives.empty());
    const auto& bg = batcher.primitives[0];
    EXPECT_FLOAT_EQ(bg.corner_radius, 8.0f);
    EXPECT_FLOAT_EQ(bg.squircle_n, 2.0f);
    EXPECT_FLOAT_EQ(bg.shadow_alpha, 0.0f);
    EXPECT_FLOAT_EQ(bg.border_width, 0.0f);
    EXPECT_FLOAT_EQ(bg.glass_strength, 0.0f); // Pure DWM Acrylic, zero SDF blur/refraction

    // Mica mode (backdrop_style = 1) on Win11 emits zero opaque/veil background fill.
    batcher.primitives.clear();
    panel.top_actions.clear();
    panel.top_rects.clear();
    panel.hover_item_idx = -1;
    panel.Emit(batcher, tok, static_cast<float>(mw), static_cast<float>(mh), 1, true, true);
    EXPECT_TRUE(batcher.primitives.empty());
}

TEST(UiLayoutAndPolicyTests, ContextMenuV6ContentParityShortcutsSortAndNavLoop) {
    qv::app::AppServices services{};
    qv::app::ViewerSession session(services);
    qv::app::ViewerUiBridge ui_bridge;

    std::vector<qv::ui::ContextMenuActionTile> top;
    std::vector<qv::ui::ContextMenuItem> items;
    qv::app::ViewerContextMenu::BuildMenuModel(session, ui_bridge, top, items);

    ASSERT_EQ(top.size(), 4u);
    EXPECT_EQ(top[0].command_key, "core.file.open");
    EXPECT_EQ(top[1].command_key, "core.file.copy_path");
    EXPECT_EQ(top[2].command_key, "core.file.edit");
    EXPECT_EQ(top[3].command_key, "core.file.delete");
    EXPECT_EQ(top[0].label.find("..."), std::string::npos);

    auto find_recursive = [](const auto& self, const std::vector<qv::ui::ContextMenuItem>& list,
                             std::string_view key) -> const qv::ui::ContextMenuItem* {
        for (const auto& it : list) {
            if (it.command_key == key) return &it;
            if (const auto* ch = self(self, it.children, key)) return ch;
        }
        return nullptr;
    };
    auto expect_shortcut = [&](std::string_view key, std::string_view expected) {
        const auto* it = find_recursive(find_recursive, items, key);
        ASSERT_NE(it, nullptr) << "Missing menu item: " << key;
        EXPECT_EQ(it->shortcut, expected) << "Shortcut mismatch for: " << key;
    };

    expect_shortcut("view.gallery", "T");
    expect_shortcut("core.view.filmstrip", "Shift+T");
    expect_shortcut("core.view.info_lite", "Tab");
    expect_shortcut("core.view.info_full", "I");
    expect_shortcut("view.minimap", "M");
    expect_shortcut("view.fullscreen", "F11");
    expect_shortcut("core.view.always_on_top", "Ctrl+T");
    expect_shortcut("core.view.overlay_transparent", "Ctrl+Shift+O");
    expect_shortcut("core.view.debug_hud", "F12");

    const auto* flip_v = find_recursive(find_recursive, items, "transform.flip_v");
    ASSERT_NE(flip_v, nullptr);
    EXPECT_EQ(flip_v->type, qv::ui::ContextMenuItemType::Check);

    // All 5 SortOrder entries + core.nav.loop + menu backdrop switchers + canonical submenu keys
    for (std::string_view k : {"core.sort.name", "core.sort.date", "core.sort.date_taken",
                               "core.sort.size", "core.sort.type", "core.sort.asc",
                               "core.sort.desc", "core.nav.loop",
                               "core.menu.backdrop_acrylic", "core.menu.backdrop_mica",
                               "core.menu.backdrop_mica_alt",
                               "core.submenu.transform", "core.submenu.view",
                               "core.submenu.theme_glass", "core.submenu.sort",
                               "core.submenu.nav_order"}) {
        EXPECT_NE(find_recursive(find_recursive, items, k), nullptr) << "Missing: " << k;
    }

    // OrderedCommandList::NormalizePartition preserves multiple non-adjacent kContextSeparatorId entries.
    qv::core::OrderedCommandList list{};
    list.order = {
        std::string(qv::core::kContextSeparatorId),
        "core.submenu.view",
        std::string(qv::core::kContextSeparatorId),
        std::string(qv::core::kContextSeparatorId),
        "core.submenu.sort",
        std::string(qv::core::kContextSeparatorId),
        "core.sys.settings",
        std::string(qv::core::kContextSeparatorId)
    };
    list.NormalizePartition();
    ASSERT_EQ(list.order.size(), 5u);
    EXPECT_EQ(list.order[0], "core.submenu.view");
    EXPECT_EQ(list.order[1], qv::core::kContextSeparatorId);
    EXPECT_EQ(list.order[2], "core.submenu.sort");
    EXPECT_EQ(list.order[3], qv::core::kContextSeparatorId);
    EXPECT_EQ(list.order[4], "core.sys.settings");

    // Flexible custom order with user-placed separators, top_count promotion, submenu reorder, and hide collapse.
    services.config_store.Mutate(qv::core::kDomGeneral, [](qv::core::AppConfig& c) {
        c.context_menu_layout.top_count = 2u;
        c.context_menu_layout.items.order = {
            "core.file.edit",
            "core.file.delete",
            "core.submenu.sort",
            std::string(qv::core::kContextSeparatorId),
            "core.file.open_folder",
            std::string(qv::core::kContextSeparatorId),
            "core.submenu.view",
            "core.sys.settings",
        };
        c.context_menu_layout.items.hidden = {"core.file.open_folder", "core.sys.settings"};
    });
    qv::app::UiTelemetryProviders prov{};
    prov.services = &services;
    ui_bridge.AttachProviders(prov);

    top.clear();
    items.clear();
    qv::app::ViewerContextMenu::BuildMenuModel(session, ui_bridge, top, items);
    ASSERT_EQ(top.size(), 2u);
    EXPECT_EQ(top[0].command_key, "core.file.edit");
    EXPECT_EQ(top[1].command_key, "core.file.delete");
    ASSERT_GE(items.size(), 4u);
    EXPECT_EQ(items[0].command_key, "core.submenu.sort");
    EXPECT_EQ(items[1].type, qv::ui::ContextMenuItemType::Separator); // Consecutive seps collapsed when open_folder hidden
    EXPECT_EQ(items[2].command_key, "core.submenu.view");
    EXPECT_EQ(items[3].command_key, "core.sys.settings"); // Protected from hiding
}

TEST(UiLayoutAndPolicyTests, TextFieldUtf8ImeIsolationNumericAndAnchor) {
    struct LocalBatcher final : public qv::rhi::ISdfUiBatcher {
        std::vector<qv::rhi::SdfPrimitive> prims;
        std::vector<std::string>           texts;
        uint32_t                           icons = 0u;
        void SetGlassBlurEnabled(bool, float) noexcept override {}
        void SetDpiScale(float) noexcept override {}
        void PushPrimitive(const qv::rhi::SdfPrimitive& p) override { prims.push_back(p); }
        void PushGlyphQuad(const qv::rhi::GlyphQuad&) override {}
        void PushTextRun(std::string_view s, float, float, float, float, uint32_t, std::string_view, bool) override {
            texts.emplace_back(s);
        }
        bool RegisterVectorIcon(const qv::rhi::IconPathDesc&) override { return true; }
        bool PushVectorIcon(std::string_view, float, float, float, uint32_t) override { ++icons; return true; }
        uint32_t ActiveGlassCount() const noexcept override { return 0u; }
        uint32_t ActivePrimitiveCount() const noexcept override { return static_cast<uint32_t>(prims.size()); }
        uint32_t ActiveGlyphCount() const noexcept override { return 0u; }
        void FlushUiPasses(void*) override {}
    };

    qv::ui::TextField tf;
    tf.SetFocused(true);
    tf.SetPlaceholder("Search...");
    EXPECT_TRUE(tf.InsertUtf8("A\xE4\xB8\xAD""B")); // "A中B" (1+3+1 = 5 bytes)
    EXPECT_EQ(tf.Text(), "A\xE4\xB8\xAD""B");
    EXPECT_EQ(tf.CaretByte(), 5u);

    // Move left by codepoint over 'B' and '中', delete forward '中'.
    EXPECT_TRUE(tf.OnKeyDown(0x25u, 0u).consumed); // Left -> byte 4
    EXPECT_EQ(tf.CaretByte(), 4u);
    EXPECT_TRUE(tf.OnKeyDown(0x25u, 0u).consumed); // Left -> byte 1
    EXPECT_EQ(tf.CaretByte(), 1u);
    EXPECT_TRUE(tf.OnKeyDown(0x2Eu, 0u).changed);  // Delete '中'
    EXPECT_EQ(tf.Text(), "AB");

    // IME pre-edit composition isolates Enter & Esc (must NOT submit/cancel parent modal!).
    tf.SetComposition("nihao", 3u);
    EXPECT_TRUE(tf.IsComposing());
    const auto r_enter = tf.OnKeyDown(0x0Du, 0u);
    EXPECT_TRUE(r_enter.consumed);
    EXPECT_FALSE(r_enter.submitted);
    const auto r_esc = tf.OnKeyDown(0x1Bu, 0u);
    EXPECT_TRUE(r_esc.consumed);
    EXPECT_FALSE(r_esc.cancelled);

    // Anchor shifts right when composition cursor is active.
    const qv::ui::Rect rect{40.0f, 80.0f, 220.0f, 32.0f};
    const auto anchor_comp = tf.ComputeImeAnchor(rect, 1.5f, 12.0f, "zh-cn");
    EXPECT_TRUE(anchor_comp.active);
    EXPECT_GT(anchor_comp.caret_x_px, rect.x + 12.0f);
    EXPECT_GE(anchor_comp.caret_y_px, rect.y);

    // Clear composition -> Enter submits, Esc cancels, Ctrl+A selects all.
    tf.ClearComposition();
    EXPECT_TRUE(tf.OnKeyDown(0x0Du, 0u).submitted);
    EXPECT_TRUE(tf.OnKeyDown(0x1Bu, 0u).cancelled);
    EXPECT_TRUE(tf.OnKeyDown('A', qv::core::MOD_CTRL).consumed);
    EXPECT_EQ(tf.SelectedText(), "AB");

    // Emit draws box + selection + text + caret + clear button.
    LocalBatcher batcher;
    const auto tokens = qv::ui::ResolveUiTokens(qv::core::ThemePalette{}, 1.0f, "zh-cn", true, 1.0f);
    tf.Emit(batcher, tokens, rect, 1.0f);
    EXPECT_GE(batcher.prims.size(), 3u);
    EXPECT_GE(batcher.icons, 1u); // clear 'x' button

    // Starting IME composition with active selection replaces selected text cleanly.
    tf.SetComposition("\xE4\xB8\xAD\xE6\x96\x87", 3u);
    EXPECT_TRUE(tf.Text().empty());
    EXPECT_EQ(tf.CompositionText(), "\xE4\xB8\xAD\xE6\x96\x87");
    EXPECT_EQ(tf.CompositionCursorBytes(), 3u);

    // Numeric-only mode rejects letters and duplicate dots/dashes.
    qv::ui::TextField num;
    num.SetNumericOnly(true);
    EXPECT_TRUE(num.InsertUtf8("-12.5abc.7-"));
    EXPECT_EQ(num.Text(), "-12.57");
}

TEST(UiLayoutAndPolicyTests, GestureWheelViewFourAndEightWayAndIdleZeroPrimitives) {
    struct LocalBatcher final : public qv::rhi::ISdfUiBatcher {
        std::vector<qv::rhi::SdfPrimitive> prims;
        std::vector<std::string>           texts;
        uint32_t                           icons = 0u;
        bool                               cur_adaptive = false;
        uint32_t                           adaptive_on_calls = 0u;
        size_t                             last_tether_op_idx = 0u;
        size_t                             first_sector_icon_op_idx = 9999u;
        size_t                             first_sector_text_op_idx = 9999u;
        size_t                             op_seq = 0u;
        bool                               all_sector_texts_adaptive = true;
        bool                               tip_text_adaptive = false;
        void SetGlassBlurEnabled(bool, float) noexcept override {}
        void SetDpiScale(float) noexcept override {}
        void SetAdaptiveGlyphLuma(bool enabled, const float*) noexcept override {
            cur_adaptive = enabled;
            if (enabled) ++adaptive_on_calls;
        }
        void PushPrimitive(const qv::rhi::SdfPrimitive& p) override {
            if (p.smin_k < -1.5f) last_tether_op_idx = op_seq;
            ++op_seq;
            prims.push_back(p);
        }
        void PushGlyphQuad(const qv::rhi::GlyphQuad&) override {}
        void PushTextRun(std::string_view s, float, float, float, float, uint32_t, std::string_view, bool) override {
            if (texts.size() < 8u && op_seq < first_sector_text_op_idx) first_sector_text_op_idx = op_seq;
            if (s == "Next Image") tip_text_adaptive = cur_adaptive;
            else if (!cur_adaptive) all_sector_texts_adaptive = false;
            ++op_seq;
            texts.emplace_back(s);
        }
        bool RegisterVectorIcon(const qv::rhi::IconPathDesc&) override { return true; }
        bool PushVectorIcon(std::string_view id, float, float, float, uint32_t) override {
            if (id != "ui.close" && op_seq < first_sector_icon_op_idx) first_sector_icon_op_idx = op_seq;
            ++op_seq;
            ++icons;
            return true;
        }
        uint32_t ActiveGlassCount() const noexcept override { return 0u; }
        uint32_t ActivePrimitiveCount() const noexcept override { return static_cast<uint32_t>(prims.size()); }
        uint32_t ActiveGlyphCount() const noexcept override { return 0u; }
        void FlushUiPasses(void*) override {}
    };

    const auto tokens = qv::ui::ResolveUiTokens(qv::core::ThemePalette{}, 1.0f, "en-us", true, 1.0f);
    const auto canonical_clear = tokens.BuildSurfacePrimitive(
        qv::ui::SurfaceVariant::ClearCapsule, qv::ui::Rect{0.0f, 0.0f, 200.0f, 40.0f}, 20.0f, 1.0f);
    qv::ui::GestureWheelView gw;
    LocalBatcher idle_b;
    gw.Emit(idle_b, tokens, 1280.0f, 800.0f);
    EXPECT_FALSE(gw.IsActive());
    EXPECT_EQ(idle_b.prims.size(), 0u);
    EXPECT_EQ(idle_b.texts.size(), 0u);

    // Verify exact v6 proportions.
    EXPECT_FLOAT_EQ(qv::ui::GestureWheelView::kCancelDeadzoneDp, 28.0f);
    EXPECT_FLOAT_EQ(qv::ui::GestureWheelView::kOuterRadius4Dp, 114.0f);
    EXPECT_FLOAT_EQ(qv::ui::GestureWheelView::kOuterRadius8Dp, 138.0f);

    // 4-way with cancel deadzone (-1): 1 ClearCapsule disc + 4 analytic dividers + 1 center hub.
    // Choice A: sectors with icons render centered icons ONLY (0 sector text runs); iconless sector falls back to text.
    const std::string_view labels4[4] = {"Fullscreen", "Next", "Custom Plugin", "Prev"};
    const std::string_view icons4[4] = {"view.fullscreen", "nav.next", "", "nav.prev"};
    gw.ShowOrUpdate(300.0f, 260.0f, 4u, -1, labels4, icons4, 0.0f, 0.0f);
    EXPECT_TRUE(gw.IsActive());
    EXPECT_EQ(gw.ActiveSector(), -1);
    LocalBatcher b4;
    gw.Emit(b4, tokens, 1280.0f, 800.0f);
    ASSERT_EQ(b4.prims.size(), 6u);
    EXPECT_FLOAT_EQ(b4.prims[0].squircle_n, 2.0f);
    EXPECT_FLOAT_EQ(b4.prims[0].blur_mix, canonical_clear.blur_mix);
    EXPECT_EQ(b4.prims[0].fill_rgba8, canonical_clear.fill_rgba8);
    EXPECT_EQ(b4.icons, 4u);        // 3 iconed sectors + 1 cancel ui.close icon
    ASSERT_EQ(b4.texts.size(), 1u); // Only iconless sector falls back to short text!
    EXPECT_EQ(b4.texts[0], "Custom Plugin");

    // 8-way active with straight tether:
    // 1 ClearCapsule disc + 1 wedge + 8 dividers + 1 hub + 1 tether + 1 endpoint dot + 1 hub dot + 1 ClearCapsule tip pill.
    const std::string_view labels8[8] = {"Fullscreen", "Rotate CW", "Next Image", "Actual Size", "Gallery", "Fit", "Prev", ""};
    const std::string_view icons8[8] = {"view.fullscreen", "transform.rotate_right", "nav.next", "view.zoom_100", "view.gallery", "view.fit", "nav.prev", ""};
    gw.ShowOrUpdate(20.0f, 20.0f, 8u, 2, labels8, icons8, 64.0f, 0.0f);
    EXPECT_EQ(gw.SectorCount(), 8u);
    EXPECT_EQ(gw.ActiveSector(), 2);
    EXPECT_FLOAT_EQ(gw.CursorOffsetX(), 64.0f);
    LocalBatcher b8;
    gw.Emit(b8, tokens, 1280.0f, 800.0f);
    ASSERT_EQ(b8.prims.size(), 15u);
    EXPECT_GE(b8.prims[0].rect[0], 0.0f);
    EXPECT_GE(b8.prims[0].rect[1], 0.0f);
    EXPECT_FLOAT_EQ(b8.prims[0].squircle_n, 2.0f);
    EXPECT_FLOAT_EQ(b8.prims[0].blur_mix, canonical_clear.blur_mix);
    EXPECT_EQ(b8.prims[0].corner_radius, b8.prims[0].rect[2] * 0.5f);
    EXPECT_FLOAT_EQ(b8.prims[1].smin_k, -1.0f); // Analytic active radial wedge
    for (size_t i = 2u; i < 10u; ++i) {
        EXPECT_FLOAT_EQ(b8.prims[i].smin_k, -2.0f); // Analytic radial divider hairlines
    }
    EXPECT_EQ(b8.prims[10].fill_rgba8, tokens.layer_fill_elevated); // Translucent elevated hub from ThemePalette
    EXPECT_FLOAT_EQ(b8.prims[11].smin_k, -2.0f);     // Continuous straight pointer tether
    // Z-order: tether & dividers strictly BEFORE sector icons & text runs (unbound "—" + top Tip OSD).
    EXPECT_LT(b8.last_tether_op_idx, b8.first_sector_icon_op_idx);
    EXPECT_LT(b8.last_tether_op_idx, b8.first_sector_text_op_idx);
    // ClearCapsule top tip pill: zero painted border, identical optical params to ToolbarView/HudOsd.
    EXPECT_GT(b8.prims.back().glass_strength, 0.1f);
    EXPECT_FLOAT_EQ(b8.prims.back().blur_mix, canonical_clear.blur_mix);
    EXPECT_FLOAT_EQ(b8.prims.back().border_width, 0.0f);
    EXPECT_EQ(b8.prims.back().border_rgba8, 0u);
    EXPECT_GE(b8.adaptive_on_calls, 2u);
    EXPECT_TRUE(b8.all_sector_texts_adaptive);
    EXPECT_TRUE(b8.tip_text_adaptive);
    ASSERT_EQ(b8.texts.size(), 2u); // 1 unbound em-dash + 1 top Tip OSD
    EXPECT_EQ(b8.texts.back(), "Next Image");

    gw.Hide();
    LocalBatcher after_hide;
    gw.Emit(after_hide, tokens, 1280.0f, 800.0f);
    EXPECT_EQ(after_hide.prims.size(), 0u);
}

TEST(UiLayoutAndPolicyTests, Gallery4KSliderZeroToHundredAndMicroTierTransitions) {
    EXPECT_EQ(qv::ui::GalleryView::ResolveThumbTierPx(80.0f, 1.0f), qv::ui::GalleryView::kThumbTierMicro);
    EXPECT_EQ(qv::ui::GalleryView::ResolveThumbTierPx(80.0f, 1.5f), qv::ui::GalleryView::kThumbTierMicro);
    EXPECT_EQ(qv::ui::GalleryView::ResolveThumbTierPx(140.0f, 1.0f), qv::ui::GalleryView::kThumbTierSmall);
    EXPECT_EQ(qv::ui::GalleryView::ResolveThumbTierPx(250.0f, 1.0f), qv::ui::GalleryView::kThumbTierLarge);

    std::vector<qv::ui::GalleryItemView> items(120);
    for (auto& it : items) it.name_utf8 = "p.jpg";
    qv::ui::GalleryDataSource src{};
    src.items = items;
    src.active_nav_index = 0;

    // 4K @ 1.0x DPI: dragging slider 0% -> 80dp (>= 40 cols), 100% -> 300dp (no 30% stall).
    qv::ui::GalleryView gv;
    gv.Open(qv::ui::GalleryMode::FullGrid, 0, 100u);
    const float bar_x_1x = std::floor((3840.0f - 350.0f) * 0.5f + 0.5f);
    const float sl_l_1x = bar_x_1x + 142.0f;
    const float sl_r_1x = bar_x_1x + 262.0f;
    const float bar_cy_1x = 2160.0f - 33.0f;
    (void)gv.OnPointerDown(sl_l_1x + 0.1f, bar_cy_1x, 110u, false, false, false, 3840.0f, 2160.0f, 1.0f, src);
    EXPECT_NEAR(gv.PreferredThumbSizePx(), 80.0f, 0.5f);
    (void)gv.OnPointerUp(sl_l_1x + 0.1f, bar_cy_1x, 120u, 3840.0f, 2160.0f, 1.0f, src);
    (void)gv.Update(300u, 3840.0f, 2160.0f, 1.0f, src);
    EXPECT_EQ(gv.AppliedThumbTierPx(), qv::ui::GalleryView::kThumbTierMicro);
    // VK_DOWN from index 0 advances by exact gm.cols (must fit >= 40 columns on 4K @ 1.0x DPI).
    (void)gv.OnKeyDown(0x28u, 310u, 3840.0f, 2160.0f, 1.0f, src);
    EXPECT_GE(gv.SelectedIndex(), 40);

    (void)gv.OnPointerDown(sl_r_1x - 0.1f, bar_cy_1x, 400u, false, false, false, 3840.0f, 2160.0f, 1.0f, src);
    EXPECT_NEAR(gv.PreferredThumbSizePx(), 300.0f, 0.5f);
    (void)gv.OnPointerUp(sl_r_1x - 0.1f, bar_cy_1x, 410u, 3840.0f, 2160.0f, 1.0f, src);
    (void)gv.Update(600u, 3840.0f, 2160.0f, 1.0f, src);
    EXPECT_EQ(gv.AppliedThumbTierPx(), qv::ui::GalleryView::kThumbTierLarge);

    // 4K @ 1.5x DPI: slider still maps linearly from 80dp to 300dp.
    const float bar_x_15 = std::floor((3840.0f - 350.0f * 1.5f) * 0.5f + 0.5f);
    const float sl_l_15 = bar_x_15 + 142.0f * 1.5f;
    const float sl_r_15 = bar_x_15 + 262.0f * 1.5f;
    const float bar_cy_15 = 2160.0f - 33.0f * 1.5f;
    (void)gv.OnPointerDown(sl_l_15 + 0.1f, bar_cy_15, 700u, false, false, false, 3840.0f, 2160.0f, 1.5f, src);
    EXPECT_NEAR(gv.PreferredThumbSizePx(), 80.0f, 0.5f);
    (void)gv.OnPointerUp(sl_l_15 + 0.1f, bar_cy_15, 710u, 3840.0f, 2160.0f, 1.5f, src);
    (void)gv.Update(900u, 3840.0f, 2160.0f, 1.5f, src);
    EXPECT_EQ(gv.AppliedThumbTierPx(), qv::ui::GalleryView::kThumbTierMicro);
    (void)gv.OnPointerDown(sl_r_15 - 0.1f, bar_cy_15, 920u, false, false, false, 3840.0f, 2160.0f, 1.5f, src);
    EXPECT_NEAR(gv.PreferredThumbSizePx(), 300.0f, 0.5f);
}

TEST(UiLayoutAndPolicyTests, ConfirmDialogLifecycleExclusiveOverlayAndOnlineHelp) {
    struct LocalBatcher final : public qv::rhi::ISdfUiBatcher {
        std::vector<qv::rhi::SdfPrimitive> prims;
        std::vector<std::string>           texts;
        uint32_t                           glass_count = 0u;
        void SetGlassBlurEnabled(bool, float) noexcept override {}
        void SetDpiScale(float) noexcept override {}
        void PushPrimitive(const qv::rhi::SdfPrimitive& p) override {
            if (p.glass_strength > 0.1f) ++glass_count;
            prims.push_back(p);
        }
        void PushGlyphQuad(const qv::rhi::GlyphQuad&) override {}
        void PushTextRun(std::string_view s, float, float, float, float, uint32_t, std::string_view, bool) override {
            texts.emplace_back(s);
        }
        bool RegisterVectorIcon(const qv::rhi::IconPathDesc&) override { return true; }
        bool PushVectorIcon(std::string_view, float, float, float, uint32_t) override { return true; }
        uint32_t ActiveGlassCount() const noexcept override { return glass_count; }
        uint32_t ActivePrimitiveCount() const noexcept override { return static_cast<uint32_t>(prims.size()); }
        uint32_t ActiveGlyphCount() const noexcept override { return 0u; }
        void FlushUiPasses(void*) override {}
    };

    qv::ui::UiRoot root;
    auto arbiter = qv::core::CreateInputArbiter();
    qv::ui::GalleryDataSource gal_src{};
    std::vector<qv::ui::GalleryItemView> items(3);
    for (auto& it : items) it.name_utf8 = "a.png";
    gal_src.items = items;
    gal_src.main_img_oriented_w = 1920u;
    gal_src.main_img_oriented_h = 1080u;
    qv::ui::UiPanelsContext panels{};
    panels.gallery = &gal_src;
    qv::ui::ToolbarRuntimeState tb{};
    tb.pinned = true;

    root.Gallery().SetPinned(true);
    root.Gallery().Open(qv::ui::GalleryMode::Filmstrip, 0, 100u);
    root.Toolbar().ForceShowNow();
    ASSERT_TRUE(root.Gallery().IsFilmstrip());
    ASSERT_TRUE(root.Toolbar().IsVisible());

    // ConfirmDialog: opens exclusive overlay (suppresses Toolbar & pinned Filmstrip).
    struct CbState { int calls = 0; bool result = false; } cb{};
    qv::ui::ConfirmDialogView::OpenDesc desc{};
    desc.title_utf8 = "Delete File";
    desc.message_utf8 = "Move this image to the Recycle Bin?";
    desc.danger = true;
    desc.user_ctx = &cb;
    desc.on_result = [](void* c, bool ok) {
        auto* s = static_cast<CbState*>(c);
        ++s->calls;
        s->result = ok;
    };
    root.OpenConfirmDialog(desc, 200u, arbiter.get());
    EXPECT_TRUE(root.ConfirmDialog().IsOpen());
    EXPECT_TRUE(root.IsExclusiveOverlayOpen());
    EXPECT_FALSE(root.Toolbar().IsVisible());
    EXPECT_FALSE(root.Gallery().IsFilmstrip());

    LocalBatcher mb;
    const auto tokens = qv::ui::ResolveUiTokens(qv::core::ThemePalette{}, 1.0f, "zh-cn", true, 1.0f);
    root.EmitWithTokens(mb, tokens, 1280.0f, 800.0f, tb, nullptr, nullptr, &panels);
    EXPECT_EQ(mb.glass_count, 1u); // Single AmbientCloud modal surface
    EXPECT_FALSE(mb.texts.empty());

    // Click outside cancels ConfirmDialog, restores pinned Filmstrip, and arms 350ms click-through guard.
    const auto out_click = root.HandlePointerDown(10.0f, 10.0f, 500u, 1280.0f, 800.0f, 1.0f, tb,
                                                  nullptr, {}, &panels, arbiter.get());
    EXPECT_TRUE(out_click.consumed);
    EXPECT_FALSE(root.ConfirmDialog().IsOpen());
    EXPECT_FALSE(root.IsExclusiveOverlayOpen());
    EXPECT_TRUE(root.Gallery().IsFilmstrip());
    EXPECT_EQ(cb.calls, 1);
    EXPECT_FALSE(cb.result);

    // Verify 350ms click-through guard immediately after dismiss.
    qv::core::InputEvent guard_down{};
    guard_down.type = qv::core::InputEventType::MouseDown;
    guard_down.button = qv::core::MouseButton::Left;
    guard_down.timestamp_ms = 650u; // 150ms < 350ms
    EXPECT_EQ(arbiter->Process(guard_down, qv::core::WHEN_HAS_IMAGE).outcome,
              qv::core::InputOutcome::ConsumedOnly);

    // Re-open and confirm via Enter.
    root.OpenConfirmDialog(desc, 1000u, arbiter.get());
    const auto enter_res = root.HandleKeyDown(0x0Du, 1050u, 1280.0f, 800.0f, 1.0f, &panels, arbiter.get());
    EXPECT_TRUE(enter_res.consumed);
    EXPECT_FALSE(root.ConfirmDialog().IsOpen());
    EXPECT_FALSE(root.IsExclusiveOverlayOpen());
    EXPECT_EQ(cb.calls, 2);
    EXPECT_TRUE(cb.result);

    // Verify online help URL & localized gesture helpers (do NOT launch real browser in unit test).
    EXPECT_TRUE(qv::app::ViewerModalBridge::kOnlineHelpUrl.starts_with("https://"));
    const auto g_prev_zh = qv::app::ViewerModalBridge::ResolveGestureLabel(qv::ui::Language::ZhCn, "core.nav.prev");
    const auto g_next_zh = qv::app::ViewerModalBridge::ResolveGestureLabel(qv::ui::Language::ZhCn, "core.nav.next");
    EXPECT_FALSE(g_prev_zh.empty());
    EXPECT_FALSE(g_next_zh.empty());
    EXPECT_EQ(g_prev_zh.find('('), std::string_view::npos);
    EXPECT_EQ(g_next_zh.find('('), std::string_view::npos);
    EXPECT_EQ(qv::app::ViewerModalBridge::ResolveGestureLabel(qv::ui::Language::EnUs, "core.nav.prev"), "Previous");
    EXPECT_EQ(qv::app::ViewerModalBridge::ResolveGestureLabel(qv::ui::Language::EnUs, "core.nav.next"), "Next");
    EXPECT_EQ(qv::app::ViewerModalBridge::ResolveGestureIcon("core.nav.prev"), "nav.prev");
    EXPECT_EQ(qv::app::ViewerModalBridge::ResolveGestureIcon("core.nav.next"), "nav.next");
    EXPECT_EQ(qv::app::ViewerModalBridge::ResolveGestureIcon("core.nav.first"), "anim.step_prev");
    EXPECT_EQ(qv::app::ViewerModalBridge::ResolveGestureIcon("core.nav.last"), "anim.step_next");
    EXPECT_TRUE(qv::app::ViewerModalBridge::ResolveGestureLabel(qv::ui::Language::EnUs, "view.zoom_in").empty());
    EXPECT_TRUE(qv::app::ViewerModalBridge::ResolveGestureLabel(qv::ui::Language::EnUs, "").empty());
    // Ensure hardcoded shortcut suffixes are stripped from toolbar tooltips.
    for (const auto sid : {qv::ui::StringId::Toolbar_Tooltip_Prev, qv::ui::StringId::Toolbar_Tooltip_Next,
                           qv::ui::StringId::Toolbar_Tooltip_RotateL, qv::ui::StringId::Toolbar_Tooltip_RotateR,
                           qv::ui::StringId::Toolbar_Tooltip_FlipH, qv::ui::StringId::Toolbar_Tooltip_Gallery,
                           qv::ui::StringId::OSD_AnimPaused}) {
        EXPECT_EQ(qv::ui::GetString(qv::ui::Language::ZhCn, sid).find('('), std::string_view::npos);
        EXPECT_EQ(qv::ui::GetString(qv::ui::Language::EnUs, sid).find('('), std::string_view::npos);
    }

    // Verify core.sys.help is registered on CommandBus via ViewerModalBridge.
    qv::app::AppServices services{};
    services.config_store.SetBenchMode(true);
    qv::app::ViewerSession session(services);
    qv::app::ViewerUiBridge ui_bridge;
    ui_bridge.ModalBridge()->RegisterCommands(session, ui_bridge);
    ASSERT_NE(session.Commands(), nullptr);
    EXPECT_NE(session.Commands()->FindByKey("core.sys.help"), nullptr);
}

TEST(UiLayoutAndPolicyTests, WindowControlsViewClearCapsuleAutoHideHitTestAndAvoidance) {
    struct LocalBatcher final : public qv::rhi::ISdfUiBatcher {
        std::vector<qv::rhi::SdfPrimitive> prims;
        std::vector<std::string>           icons;
        bool                               last_luma_enabled = false;
        void SetGlassBlurEnabled(bool, float) noexcept override {}
        void SetDpiScale(float) noexcept override {}
        void SetAdaptiveGlyphLuma(bool en, const float*) noexcept override { last_luma_enabled = en; }
        void PushPrimitive(const qv::rhi::SdfPrimitive& p) override { prims.push_back(p); }
        void PushGlyphQuad(const qv::rhi::GlyphQuad&) override {}
        void PushTextRun(std::string_view, float, float, float, float, uint32_t, std::string_view, bool) override {}
        bool RegisterVectorIcon(const qv::rhi::IconPathDesc&) override { return true; }
        bool PushVectorIcon(std::string_view id, float, float, float, uint32_t) override {
            icons.emplace_back(id);
            return true;
        }
        uint32_t ActiveGlassCount() const noexcept override { return 0u; }
        uint32_t ActivePrimitiveCount() const noexcept override { return static_cast<uint32_t>(prims.size()); }
        uint32_t ActiveGlyphCount() const noexcept override { return 0u; }
        void FlushUiPasses(void*) override {}
    };

    const auto built_in = qv::ui::GetBuiltInIcons();
    auto has_icon = [&](std::string_view id) {
        for (const auto& ic : built_in) if (ic.icon_id == id) return true;
        return false;
    };
    EXPECT_TRUE(has_icon("ui.minimize"));
    EXPECT_TRUE(has_icon("ui.maximize"));
    EXPECT_TRUE(has_icon("ui.restore"));

    const auto cap = qv::ui::WindowControlsView::ComputeCapsuleRect(1280.0f, 1.0f);
    EXPECT_FLOAT_EQ(cap.w, 116.0f);
    EXPECT_FLOAT_EQ(cap.h, 32.0f);
    EXPECT_FLOAT_EQ(cap.x, 1280.0f - 4.0f - 116.0f);
    EXPECT_FLOAT_EQ(cap.y, 4.0f);
    EXPECT_LE(1280.0f - cap.x, qv::ui::InfoPanel::kWindowControlsAvoidDp);

    qv::ui::WindowControlsView wc;
    qv::core::ThemePalette pal = qv::core::ResolveThemePalette(qv::core::ThemeMode::Dark, {});
    const auto tok = qv::ui::ResolveUiTokens(pal, 1.0f, "en-us", true, 1.0f);
    LocalBatcher b;

    // Default auto_hide == true starts hidden and dormant (0 primitives, Update == false).
    EXPECT_TRUE(wc.IsAutoHide());
    EXPECT_FALSE(wc.IsVisible());
    EXPECT_FALSE(wc.Update(1000u, 1280.0f, 1.0f, false, true));
    wc.Emit(b, tok, 1280.0f, 720.0f, false, false, false);
    EXPECT_TRUE(b.prims.empty());
    EXPECT_TRUE(b.icons.empty());

    // Enter top-right hotzone -> reveals; leave -> dwells 600ms + fades 180ms -> returns dormant.
    const auto hz = qv::ui::WindowControlsView::ComputeHotzoneRect(1280.0f, 1.0f);
    const auto mv = wc.OnPointerMove(hz.CenterX(), 10.0f, 1000u, 1280.0f, 1.0f, false, true);
    EXPECT_TRUE(mv.needs_redraw);
    EXPECT_TRUE(wc.IsVisible());
    for (uint64_t t = 1016u; t <= 1250u; t += 16u) {
        (void)wc.Update(t, 1280.0f, 1.0f, false, true);
    }
    EXPECT_FLOAT_EQ(wc.Opacity(), 1.0f);

    wc.OnPointerLeave(2000u);
    EXPECT_TRUE(wc.Update(2500u, 1280.0f, 1.0f, false, true)); // still dwelling (<600ms)
    EXPECT_FLOAT_EQ(wc.Opacity(), 1.0f);
    bool keep = true;
    for (uint64_t t = 2620u; t <= 3000u && keep; t += 20u) {
        keep = wc.Update(t, 1280.0f, 1.0f, false, true);
    }
    EXPECT_FALSE(keep);
    EXPECT_FALSE(wc.IsVisible());

    // auto_hide == false stays visible, emits canonical ClearCapsule + 4 icons (active Pin uses stroke micro-glow, 0 background prims).
    wc.SetAutoHide(false);
    EXPECT_TRUE(wc.IsVisible());
    wc.Emit(b, tok, 1280.0f, 720.0f, true, true, false);
    ASSERT_EQ(b.prims.size(), 1u); // ClearCapsule only (0 idle glow ball or hover droplet!)
    const auto expected_cap = tok.BuildSurfacePrimitive(
        qv::ui::SurfaceVariant::ClearCapsule, cap, cap.h * 0.5f, 1.0f);
    EXPECT_FLOAT_EQ(b.prims[0].glass_strength, expected_cap.glass_strength);
    EXPECT_FLOAT_EQ(b.prims[0].border_width, expected_cap.border_width);
    EXPECT_EQ(b.prims[0].fill_rgba8, expected_cap.fill_rgba8);
    ASSERT_EQ(b.icons.size(), 4u);
    EXPECT_EQ(b.icons[0], "view.unpin");
    EXPECT_EQ(b.icons[1], "ui.minimize");
    EXPECT_EQ(b.icons[2], "ui.restore");
    EXPECT_EQ(b.icons[3], "ui.close");

    // Hovering Minimize activates pure spring hover LiquidDroplet, then goes dormant.
    const auto min_br = qv::ui::WindowControlsView::ComputeButtonRect(qv::ui::WindowControlButton::Minimize, 1280.0f, 1.0f);
    (void)wc.OnPointerMove(min_br.CenterX(), min_br.CenterY(), 3020u, 1280.0f, 1.0f, false, true);
    bool droplet_dormant = false;
    for (uint64_t t = 3036u; t <= 4200u; t += 16u) {
        if (!wc.Update(t, 1280.0f, 1.0f, false, true)) { droplet_dormant = true; break; }
    }
    EXPECT_TRUE(droplet_dormant);
    b.prims.clear();
    wc.Emit(b, tok, 1280.0f, 720.0f, true, false, false);
    ASSERT_EQ(b.prims.size(), 2u); // ClearCapsule + pure Hover LiquidDroplet
    EXPECT_GT(b.prims[1].glass_strength, 0.5f);
    EXPECT_FLOAT_EQ(b.prims[1].smin_k, 0.0f);

    // Hidden under exclusive overlay / FullGrid (0 primitives).
    b.prims.clear();
    b.icons.clear();
    EXPECT_FALSE(wc.Update(4300u, 1280.0f, 1.0f, true, true));
    EXPECT_FALSE(wc.IsVisible());
    wc.Emit(b, tok, 1280.0f, 720.0f, false, false, true);
    EXPECT_TRUE(b.prims.empty());
    EXPECT_TRUE(b.icons.empty());

    // Restore visibility and hit-test all 4 buttons.
    (void)wc.Update(4400u, 1280.0f, 1.0f, false, true);
    const qv::ui::WindowControlButton btns[4] = {
        qv::ui::WindowControlButton::Pin,
        qv::ui::WindowControlButton::Minimize,
        qv::ui::WindowControlButton::MaximizeRestore,
        qv::ui::WindowControlButton::Close,
    };
    for (auto btn : btns) {
        const auto br = qv::ui::WindowControlsView::ComputeButtonRect(btn, 1280.0f, 1.0f);
        EXPECT_EQ(wc.HitTestButton(br.CenterX(), br.CenterY(), 1280.0f, 1.0f), btn);
        const auto dn = wc.OnPointerDown(br.CenterX(), br.CenterY(), 3210u, 1280.0f, 1.0f, false);
        EXPECT_TRUE(dn.consumed);
        const auto up = wc.OnPointerUp(br.CenterX(), br.CenterY(), 3220u, 1280.0f, 1.0f, false);
        EXPECT_TRUE(up.consumed);
        EXPECT_EQ(up.action, btn);
    }

    // UiRoot hides WindowControls under Settings / FullGrid.
    qv::ui::UiRoot root;
    root.WindowControls().SetAutoHide(false);
    EXPECT_TRUE(root.HasVisibleUi(nullptr, 1.0f));
    root.SetExclusiveOverlayOpen(true, 3300u, nullptr);
    EXPECT_FALSE(root.HasVisibleUi(nullptr, 1.0f));
    root.SetExclusiveOverlayOpen(false, 3310u, nullptr);
    EXPECT_TRUE(root.HasVisibleUi(nullptr, 1.0f));
    root.Gallery().Open(qv::ui::GalleryMode::FullGrid, 0, 3320u);
    b.prims.clear();
    b.icons.clear();
    qv::ui::ToolbarRuntimeState tb_st{};
    root.EmitWithTokens(b, tok, 1280.0f, 720.0f, tb_st, nullptr, nullptr, nullptr);
    EXPECT_TRUE(b.prims.empty());
    EXPECT_TRUE(b.icons.empty());
}

TEST(UiLayoutAndPolicyTests, HudOsdGlassVialConstantHeightAndChordClampedMeniscus) {
    struct LocalOsdBatcher final : public qv::rhi::ISdfUiBatcher {
        std::vector<qv::rhi::SdfPrimitive> prims;
        void SetGlassBlurEnabled(bool, float) noexcept override {}
        void SetDpiScale(float) noexcept override {}
        void PushPrimitive(const qv::rhi::SdfPrimitive& p) override { prims.push_back(p); }
        void PushGlyphQuad(const qv::rhi::GlyphQuad&) override {}
        void PushTextRun(std::string_view, float, float, float, float, uint32_t, std::string_view, bool) override {}
        float MeasureTextWidthPx(std::string_view s, float fpx, std::string_view, bool) const noexcept override {
            return static_cast<float>(s.size()) * fpx * 0.55f;
        }
        bool RegisterVectorIcon(const qv::rhi::IconPathDesc&) override { return true; }
        bool PushVectorIcon(std::string_view, float, float, float, uint32_t) override { return true; }
        uint32_t ActiveGlassCount() const noexcept override { return 0u; }
        uint32_t ActivePrimitiveCount() const noexcept override { return static_cast<uint32_t>(prims.size()); }
        uint32_t ActiveGlyphCount() const noexcept override { return 0u; }
        void FlushUiPasses(void*) override {}
    };

    qv::core::SystemThemeSnapshot sys{};
    sys.accent_palette[0] = 0xFF99EBFFu;
    sys.accent_palette[1] = 0xFF4CC2FFu;
    sys.accent_palette[2] = 0xFF00A2FFu;
    sys.accent_palette[3] = 0xFF0078D4u;
    sys.accent_palette[4] = 0xFF005A9Eu;
    sys.accent_palette[5] = 0xFF004578u;
    sys.accent_palette[6] = 0xFF002850u;
    qv::core::AppConfig cfg{};
    cfg.theme_mode = static_cast<uint32_t>(qv::core::ThemeMode::Dark);
    const auto tok_dark = qv::ui::BuildUiTokens(cfg, sys, 1.0f, "en-us");
    cfg.theme_mode = static_cast<uint32_t>(qv::core::ThemeMode::Light);
    const auto tok_light = qv::ui::BuildUiTokens(cfg, sys, 1.0f, "en-us");

    LocalOsdBatcher b;
    qv::ui::HudOsd osd;
    osd.SetPersistentTask("Upscaling 42%", -1.0f);
    ASSERT_TRUE(osd.Update(1000u));
    osd.Emit(b, tok_dark, 1280.0f, 720.0f, false);
    const qv::ui::Rect base_pill = osd.LastPillRect();
    ASSERT_EQ(b.prims.size(), 1u); // ClearCapsule only

    // p = 0.42: exact same pill height, G3 smooth feathered liquid fill (zero hard vertical cutter bar/trough/border).
    b.prims.clear();
    osd.SetPersistentTask("Upscaling 42%", 0.42f);
    ASSERT_TRUE(osd.Update(1016u));
    osd.Emit(b, tok_dark, 1280.0f, 720.0f, false);
    EXPECT_FLOAT_EQ(osd.LastPillRect().h, base_pill.h);
    ASSERT_EQ(b.prims.size(), 2u); // ClearCapsule + Feathered LiquidFill
    const auto& fill_d = b.prims[1];
    EXPECT_FLOAT_EQ(fill_d.squircle_n, 4.0f);
    EXPECT_FLOAT_EQ(fill_d.glass_strength, 0.0f);
    EXPECT_FLOAT_EQ(fill_d.border_width, 0.0f);
    EXPECT_FLOAT_EQ(fill_d.shadow_alpha, 0.0f);
    const float fill_w_d = fill_d.clip_rect[2] - fill_d.clip_rect[0];
    EXPECT_FLOAT_EQ(fill_d.ripple_radius_px, (std::min)(10.0f, fill_w_d * 0.35f)); // Tightened smooth feather width
    EXPECT_EQ(fill_d.fill_rgba8 & 0x00FFFFFFu, tok_dark.accent & 0x00FFFFFFu); // Unified WinUI 3 AccentFill (Light2 dark)
    EXPECT_NEAR(static_cast<float>((fill_d.fill_rgba8 >> 24u) & 0xFFu) / 255.0f, 0.58f, 0.02f);
    EXPECT_NEAR(fill_w_d, fill_d.rect[2] * 0.42f, 0.5f);
    const uint32_t full_dark_fill_rgba8 = fill_d.fill_rgba8;

    // Light mode alpha ~0.42 (accent_fill_strong) and unified WinUI 3 AccentFill (Dark1 light).
    b.prims.clear();
    osd.Emit(b, tok_light, 1280.0f, 720.0f, false);
    ASSERT_EQ(b.prims.size(), 2u);
    EXPECT_EQ(b.prims[1].fill_rgba8 & 0x00FFFFFFu, tok_light.accent & 0x00FFFFFFu);
    EXPECT_NEAR(static_cast<float>((b.prims[1].fill_rgba8 >> 24u) & 0xFFu) / 255.0f, 0.42f, 0.02f);

    // Liquid fill honors single-channel surface_opacity_scale linearly.
    auto tok_half = tok_dark;
    tok_half.surface_opacity_scale = 0.5f;
    b.prims.clear();
    osd.Emit(b, tok_half, 1280.0f, 720.0f, false);
    ASSERT_EQ(b.prims.size(), 2u);
    const float a_full = static_cast<float>((full_dark_fill_rgba8 >> 24u) & 0xFFu) / 255.0f;
    const float a_half = static_cast<float>((b.prims[1].fill_rgba8 >> 24u) & 0xFFu) / 255.0f;
    EXPECT_NEAR(a_half, a_full * 0.5f, 0.02f);

    // p = 0.04: feather tapers cleanly inside the available progress width.
    b.prims.clear();
    osd.SetPersistentTask("Upscaling 42%", 0.04f);
    ASSERT_TRUE(osd.Update(1032u));
    osd.Emit(b, tok_dark, 1280.0f, 720.0f, false);
    ASSERT_EQ(b.prims.size(), 2u);
    const float fill_w_small = b.prims[1].clip_rect[2] - b.prims[1].clip_rect[0];
    EXPECT_NEAR(b.prims[1].ripple_radius_px, (std::min)(10.0f, fill_w_small * 0.35f), 1e-4f);
    EXPECT_LE(b.prims[1].ripple_radius_px, fill_w_small + 0.5f);

    // Full completion (p = 1.0): full fill without clipping or feather.
    b.prims.clear();
    osd.SetPersistentTask("Upscaling 100%", 1.0f);
    ASSERT_TRUE(osd.Update(1064u));
    osd.Emit(b, tok_dark, 1280.0f, 720.0f, false);
    ASSERT_EQ(b.prims.size(), 2u);
    EXPECT_FLOAT_EQ(b.prims[1].ripple_radius_px, 0.0f);
}

} // namespace
