#include "qv_core/command_bus.h"
#include "qv_core/input_arbiter.h"
#include "qv_core/theme_system.h"
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/hud_osd.h"
#include "qv_ui/icon_library.h"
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

} // namespace
