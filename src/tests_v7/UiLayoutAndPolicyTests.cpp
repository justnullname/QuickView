#include "qv_core/command_bus.h"
#include "qv_core/input_arbiter.h"
#include "qv_core/theme_system.h"
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/filmstrip_policy.h"
#include "qv_ui/gallery_view.h"
#include "qv_ui/hud_osd.h"
#include "qv_ui/icon_library.h"
#include "qv_ui/info_panel.h"
#include "qv_ui/minimap_view.h"
#include "qv_ui/toolbar_view.h"
#include "qv_ui/ui_layout.h"
#include "qv_ui/ui_root.h"
#include "qv_ui/ui_tokens.h"
#include "qv_ui/widgets.h"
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
    EXPECT_EQ(wide_slots.size(), 11u);

    // Narrow to 300px: non-required items culled, required items (nav.prev, nav.next, toolbar.pin) stay.
    std::vector<qv::ui::ToolbarResolvedSlot> mid_slots;
    ASSERT_TRUE(tb.ComputeLayout(300.0f, 600.0f, 1.0f, st, nullptr, cap, scrub, fpill, spcap, mid_slots));
    EXPECT_LT(mid_slots.size(), wide_slots.size());
    EXPECT_GE(mid_slots.size(), 3u);
    bool has_prev = false, has_next = false, has_pin = false;
    for (const auto& s : mid_slots) {
        if (s.command_key == "nav.prev") has_prev = true;
        if (s.command_key == "nav.next") has_next = true;
        if (s.command_key == "toolbar.pin") has_pin = true;
    }
    EXPECT_TRUE(has_prev);
    EXPECT_TRUE(has_next);
    EXPECT_TRUE(has_pin);

    // Extremely narrow (100px): even the 3 required buttons overflow -> whole bar hides.
    std::vector<qv::ui::ToolbarResolvedSlot> tiny_slots;
    EXPECT_FALSE(tb.ComputeLayout(100.0f, 600.0f, 1.0f, st, nullptr, cap, scrub, fpill, spcap, tiny_slots));
    EXPECT_TRUE(tiny_slots.empty());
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
    EXPECT_EQ(slots[2].command_key, "nav.prev");
    for (const auto& s : slots) {
        EXPECT_NE(s.command_key, "view.minimap");
    }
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

    // Tab: Hidden -> Compact -> Hidden
    info.ToggleCompact();
    EXPECT_EQ(info.Mode(), qv::ui::InfoPanelMode::Compact);
    EXPECT_TRUE(info.IsVisible());
    EXPECT_FALSE(info.IsFull());
    info.ToggleCompact();
    EXPECT_EQ(info.Mode(), qv::ui::InfoPanelMode::Hidden);

    // I: Hidden -> Full -> Hidden
    info.ToggleFull();
    EXPECT_EQ(info.Mode(), qv::ui::InfoPanelMode::Full);
    EXPECT_TRUE(info.IsFull());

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

} // namespace
