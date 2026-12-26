#include "qv_core/command_bus.h"
#include "qv_core/input_arbiter.h"
#include "qv_ui/ui_root.h"
#include <gtest/gtest.h>

namespace {

using qv::core::InputArbiterConfig;
using qv::core::InputEvent;
using qv::core::InputEventType;
using qv::core::InputOutcome;
using qv::core::MouseButton;

TEST(InputArbiterTests, OverlayClosed350msGuardBlocksCanvasClickThrough) {
    // Contract 03#1
    auto arbiter = qv::core::CreateInputArbiter();
    arbiter->NotifyOverlayClosed(1000);

    InputEvent down{};
    down.type = InputEventType::MouseDown;
    down.button = MouseButton::Left;
    down.timestamp_ms = 1200; // 200ms < 350ms guard
    auto r_down = arbiter->Process(down, qv::core::WHEN_HAS_IMAGE);
    EXPECT_EQ(r_down.outcome, InputOutcome::ConsumedOnly);

    InputEvent up = down;
    up.type = InputEventType::MouseUp;
    up.timestamp_ms = 1220;
    auto r_up = arbiter->Process(up, qv::core::WHEN_HAS_IMAGE);
    EXPECT_EQ(r_up.outcome, InputOutcome::ConsumedOnly);

    // After 350ms guard expires, clicks work normally.
    down.timestamp_ms = 1400;
    arbiter->Process(down, qv::core::WHEN_HAS_IMAGE);
    up.timestamp_ms = 1420;
    auto r_up2 = arbiter->Process(up, qv::core::WHEN_HAS_IMAGE);
    EXPECT_EQ(r_up2.arm_timer_ms, 220u);
}

TEST(InputArbiterTests, InactiveWindowFirstClickNeverFlips) {
    // Contract 03#2
    InputArbiterConfig cfg{};
    cfg.enable_double_click_toggle = false; // Even in 0ms instant single-click mode
    auto arbiter = qv::core::CreateInputArbiter(cfg);

    InputEvent down{};
    down.type = InputEventType::MouseDown;
    down.button = MouseButton::Left;
    down.window_was_active = false;
    down.timestamp_ms = 500;
    EXPECT_EQ(arbiter->Process(down, qv::core::WHEN_HAS_IMAGE).outcome, InputOutcome::ConsumedOnly);

    InputEvent up = down;
    up.type = InputEventType::MouseUp;
    up.window_was_active = true;
    up.timestamp_ms = 520;
    EXPECT_EQ(arbiter->Process(up, qv::core::WHEN_HAS_IMAGE).outcome, InputOutcome::ConsumedOnly);
}

TEST(InputArbiterTests, DualTrackSingleAndDoubleClickWithLateDblClickBlock) {
    // Contract 03#3
    InputArbiterConfig cfg{};
    cfg.enable_double_click_toggle = true;
    cfg.double_click_delay_ms = 220;
    auto arbiter = qv::core::CreateInputArbiter(cfg);

    InputEvent down{};
    down.type = InputEventType::MouseDown;
    down.button = MouseButton::Left;
    down.timestamp_ms = 100;
    arbiter->Process(down, qv::core::WHEN_HAS_IMAGE);

    InputEvent up = down;
    up.type = InputEventType::MouseUp;
    up.timestamp_ms = 120;
    auto r_up = arbiter->Process(up, qv::core::WHEN_HAS_IMAGE);
    EXPECT_EQ(r_up.outcome, InputOutcome::ConsumedOnly);
    EXPECT_EQ(r_up.arm_timer_ms, 220u);

    // Timer fires at 340ms -> executes single click.
    InputEvent tick{};
    tick.type = InputEventType::TimerTick;
    tick.timestamp_ms = 340;
    auto r_tick = arbiter->Process(tick, qv::core::WHEN_HAS_IMAGE);
    EXPECT_EQ(r_tick.outcome, InputOutcome::ExecuteCommand);
    EXPECT_EQ(r_tick.command_id, cfg.cmd_single_click_left);

    // Late double-click arrives after single click already fired -> MUST be suppressed.
    InputEvent late_dbl{};
    late_dbl.type = InputEventType::MouseDblClick;
    late_dbl.button = MouseButton::Left;
    late_dbl.timestamp_ms = 360;
    auto r_late = arbiter->Process(late_dbl, qv::core::WHEN_HAS_IMAGE);
    EXPECT_EQ(r_late.outcome, InputOutcome::ConsumedOnly);

    // Normal timely double-click cancels single click and fires double click command.
    down.timestamp_ms = 1000;
    arbiter->Process(down, qv::core::WHEN_HAS_IMAGE);
    up.timestamp_ms = 1020;
    arbiter->Process(up, qv::core::WHEN_HAS_IMAGE);

    InputEvent dbl{};
    dbl.type = InputEventType::MouseDblClick;
    dbl.button = MouseButton::Left;
    dbl.timestamp_ms = 1100;
    auto r_dbl = arbiter->Process(dbl, qv::core::WHEN_HAS_IMAGE);
    EXPECT_EQ(r_dbl.outcome, InputOutcome::ExecuteCommand);
    EXPECT_EQ(r_dbl.command_id, cfg.cmd_double_click_left);
}

TEST(InputArbiterTests, RightButtonDeadzoneAndEdgeClampedGestureWheelOrigin) {
    // Contract 03#4 & 03#5
    auto arbiter = qv::core::CreateInputArbiter();

    // Case A: Right click moving < 6 DIP -> Context Menu.
    InputEvent rdown{};
    rdown.type = InputEventType::MouseDown;
    rdown.button = MouseButton::Right;
    rdown.x_dip = 500.0f;
    rdown.y_dip = 400.0f;
    rdown.timestamp_ms = 100;
    arbiter->Process(rdown, qv::core::WHEN_HAS_IMAGE);

    InputEvent rmove = rdown;
    rmove.type = InputEventType::MouseMove;
    rmove.x_dip = 503.0f;
    rmove.y_dip = 402.0f;
    EXPECT_EQ(arbiter->Process(rmove, qv::core::WHEN_HAS_IMAGE).outcome, InputOutcome::Ignored);

    InputEvent rup = rmove;
    rup.type = InputEventType::MouseUp;
    EXPECT_EQ(arbiter->Process(rup, qv::core::WHEN_HAS_IMAGE).outcome, InputOutcome::ShowContextMenu);

    // Case B: Right press near left edge (x=10) -> visual center clamped (>=104),
    // but dragging rightward (+40 DIP to x=50) MUST still evaluate East (sector 2 in Up-centered 8-way), never inverted West!
    rdown.x_dip = 10.0f;
    rdown.y_dip = 400.0f;
    rdown.viewport_w_dip = 1280.0f;
    rdown.viewport_h_dip = 800.0f;
    arbiter->Process(rdown, qv::core::WHEN_HAS_IMAGE);

    rmove.x_dip = 50.0f;
    rmove.y_dip = 400.0f;
    auto r_wheel = arbiter->Process(rmove, qv::core::WHEN_HAS_IMAGE);
    EXPECT_EQ(r_wheel.outcome, InputOutcome::UpdateGestureWheel);
    EXPECT_GE(r_wheel.gesture_visual_center_x, 100.0f); // Visually clamped inward
    EXPECT_EQ(r_wheel.gesture_sector, 2);               // True East sector relative to x=10!
    EXPECT_FLOAT_EQ(r_wheel.delta_x_dip, 40.0f);
    EXPECT_FLOAT_EQ(r_wheel.delta_y_dip, 0.0f);

    rup.x_dip = 50.0f;
    rup.y_dip = 400.0f;
    auto r_commit = arbiter->Process(rup, qv::core::WHEN_HAS_IMAGE);
    EXPECT_EQ(r_commit.outcome, InputOutcome::CommitGestureWheel);
    EXPECT_EQ(r_commit.gesture_sector, 2);
}

TEST(InputArbiterTests, FocusLostResetImeLockAltBeepAndWarpMode) {
    // Contract 03#6, 03#7, 03#8, 03#9
    auto arbiter = qv::core::CreateInputArbiter();

    // IME composing locks Enter & Esc.
    InputEvent ime_start{};
    ime_start.type = InputEventType::ImeStart;
    arbiter->Process(ime_start, qv::core::WHEN_HAS_IMAGE);

    InputEvent key_enter{};
    key_enter.type = InputEventType::KeyDown;
    key_enter.vk_code = 0x0Du;
    EXPECT_EQ(arbiter->Process(key_enter, qv::core::WHEN_HAS_IMAGE).outcome, InputOutcome::ConsumedOnly);

    InputEvent ime_end{};
    ime_end.type = InputEventType::ImeEnd;
    arbiter->Process(ime_end, qv::core::WHEN_HAS_IMAGE);

    // Alt suppresses Windows system menu beep.
    InputEvent key_alt{};
    key_alt.type = InputEventType::KeyDown;
    key_alt.vk_code = 0x12u;
    auto r_alt = arbiter->Process(key_alt, qv::core::WHEN_HAS_IMAGE);
    EXPECT_TRUE(r_alt.suppress_system_beep);

    // 45ms Warp mode on rapid Right arrow navigation.
    InputEvent nav1{};
    nav1.type = InputEventType::KeyDown;
    nav1.vk_code = 0x27u;
    nav1.timestamp_ms = 1000;
    auto r1 = arbiter->Process(nav1, qv::core::WHEN_HAS_IMAGE);
    EXPECT_EQ(r1.outcome, InputOutcome::ExecuteCommand);
    EXPECT_FALSE(r1.warp_active);

    InputEvent nav2 = nav1;
    nav2.timestamp_ms = 1030; // 30ms <= 45ms
    auto r2 = arbiter->Process(nav2, qv::core::WHEN_HAS_IMAGE);
    EXPECT_TRUE(r2.warp_active);
    EXPECT_TRUE(arbiter->IsWarpModeActive());

    // FocusLost atomically resets Warp & capture states.
    InputEvent focus_lost{};
    focus_lost.type = InputEventType::FocusLost;
    arbiter->Process(focus_lost, qv::core::WHEN_HAS_IMAGE);
    EXPECT_FALSE(arbiter->IsWarpModeActive());
}

TEST(InputArbiterTests, WarpModeHysteresisTimerFallbackAndSpaceKey) {
    auto arbiter = qv::core::CreateInputArbiter();

    // First Space press -> normal nav, not yet Warp.
    InputEvent nav{};
    nav.type = InputEventType::KeyDown;
    nav.vk_code = 0x20u; // VK_SPACE
    nav.timestamp_ms = 1000;
    auto r1 = arbiter->Process(nav, qv::core::WHEN_HAS_IMAGE);
    EXPECT_EQ(r1.outcome, InputOutcome::ExecuteCommand);
    EXPECT_EQ(r1.command_id, 1003u);
    EXPECT_FALSE(r1.warp_active);

    // Second press within < 45ms -> enters Warp and arms timer.
    nav.timestamp_ms = 1030;
    auto r2 = arbiter->Process(nav, qv::core::WHEN_HAS_IMAGE);
    EXPECT_TRUE(r2.warp_active);
    EXPECT_GT(r2.arm_timer_ms, 0u);
    EXPECT_TRUE(arbiter->IsWarpModeActive());

    // 3-frame hysteresis in [45ms, 100ms]: frames 1 & 2 stay in Warp, frame 3 exits.
    nav.timestamp_ms = 1090; // delta = 60ms (slow frame 1)
    auto r3 = arbiter->Process(nav, qv::core::WHEN_HAS_IMAGE);
    EXPECT_TRUE(r3.warp_active);
    EXPECT_FALSE(r3.warp_exited);

    nav.timestamp_ms = 1150; // delta = 60ms (slow frame 2)
    auto r4 = arbiter->Process(nav, qv::core::WHEN_HAS_IMAGE);
    EXPECT_TRUE(r4.warp_active);
    EXPECT_FALSE(r4.warp_exited);

    nav.timestamp_ms = 1210; // delta = 60ms (slow frame 3 -> exit)
    auto r5 = arbiter->Process(nav, qv::core::WHEN_HAS_IMAGE);
    EXPECT_FALSE(r5.warp_active);
    EXPECT_TRUE(r5.warp_exited);
    EXPECT_FALSE(arbiter->IsWarpModeActive());

    // Re-enter Warp and verify TimerTick fallback exit (> 100ms).
    nav.timestamp_ms = 1240; // delta = 30ms -> enters Warp
    EXPECT_TRUE(arbiter->Process(nav, qv::core::WHEN_HAS_IMAGE).warp_active);

    InputEvent early_tick{};
    early_tick.type = InputEventType::TimerTick;
    early_tick.timestamp_ms = 1320; // delta = 80ms <= 100ms
    auto r_early = arbiter->Process(early_tick, qv::core::WHEN_HAS_IMAGE);
    EXPECT_FALSE(r_early.warp_exited);
    EXPECT_TRUE(arbiter->IsWarpModeActive());
    EXPECT_GT(r_early.arm_timer_ms, 0u);

    InputEvent late_tick{};
    late_tick.type = InputEventType::TimerTick;
    late_tick.timestamp_ms = 1345; // delta = 105ms > 100ms
    auto r_late = arbiter->Process(late_tick, qv::core::WHEN_HAS_IMAGE);
    EXPECT_TRUE(r_late.warp_exited);
    EXPECT_FALSE(arbiter->IsWarpModeActive());

    // Re-enter Warp and verify KeyUp exits immediately with warp_exited.
    nav.vk_code = 0x25u; // VK_LEFT
    nav.timestamp_ms = 2000;
    arbiter->Process(nav, qv::core::WHEN_HAS_IMAGE);
    nav.timestamp_ms = 2025;
    EXPECT_TRUE(arbiter->Process(nav, qv::core::WHEN_HAS_IMAGE).warp_active);

    InputEvent key_up{};
    key_up.type = InputEventType::KeyUp;
    key_up.vk_code = 0x25u;
    key_up.timestamp_ms = 2040;
    auto r_up = arbiter->Process(key_up, qv::core::WHEN_HAS_IMAGE);
    EXPECT_TRUE(r_up.warp_exited);
    EXPECT_FALSE(arbiter->IsWarpModeActive());

    // When gallery is open, arrow keys pass through (Ignored) instead of triggering canvas Warp.
    nav.timestamp_ms = 3000;
    auto r_gal = arbiter->Process(nav, qv::core::WHEN_HAS_IMAGE | qv::core::WHEN_IS_GALLERY_OPEN);
    EXPECT_EQ(r_gal.outcome, InputOutcome::Ignored);
}

TEST(InputArbiterTests, ImeCompositionLocksViewerHotkeysUntilImeEnd) {
    auto arbiter = qv::core::CreateInputArbiter();

    InputEvent ime_start{};
    ime_start.type = InputEventType::ImeStart;
    EXPECT_EQ(arbiter->Process(ime_start, qv::core::WHEN_HAS_IMAGE).outcome, InputOutcome::ConsumedOnly);

    const uint32_t locked_keys[] = {'R', 'H', 'Z', 'F', 0x0Du, 0x1Bu, 0x25u, 0x27u, 0x20u};
    for (uint32_t vk : locked_keys) {
        InputEvent kd{};
        kd.type = InputEventType::KeyDown;
        kd.vk_code = vk;
        kd.timestamp_ms = 1000;
        EXPECT_EQ(arbiter->Process(kd, qv::core::WHEN_HAS_IMAGE).outcome, InputOutcome::ConsumedOnly);
    }

    InputEvent ime_end{};
    ime_end.type = InputEventType::ImeEnd;
    EXPECT_EQ(arbiter->Process(ime_end, qv::core::WHEN_HAS_IMAGE).outcome, InputOutcome::ConsumedOnly);

    InputEvent key_r{};
    key_r.type = InputEventType::KeyDown;
    key_r.vk_code = 'R';
    EXPECT_EQ(arbiter->Process(key_r, qv::core::WHEN_HAS_IMAGE).outcome, InputOutcome::Ignored);

    InputEvent key_right{};
    key_right.type = InputEventType::KeyDown;
    key_right.vk_code = 0x27u;
    key_right.timestamp_ms = 1100;
    EXPECT_EQ(arbiter->Process(key_right, qv::core::WHEN_HAS_IMAGE).outcome, InputOutcome::ExecuteCommand);
}

TEST(InputArbiterTests, DualTrackOppositeSideFlushLateDblClickWindowAndConfigUpdate) {
    InputArbiterConfig cfg{};
    cfg.enable_double_click_toggle = true;
    cfg.double_click_delay_ms = 220;
    cfg.sys_dblclick_ms = 400; // Late double-click guard = 400 + 50 = 450ms
    auto arbiter = qv::core::CreateInputArbiter(cfg);

    // Click on left half (x=200 of 1000).
    InputEvent down_l{};
    down_l.type = InputEventType::MouseDown;
    down_l.button = MouseButton::Left;
    down_l.x_dip = 200.0f;
    down_l.viewport_w_dip = 1000.0f;
    down_l.timestamp_ms = 100;
    EXPECT_EQ(arbiter->Process(down_l, qv::core::WHEN_HAS_IMAGE).outcome, InputOutcome::ConsumedOnly);

    InputEvent up_l = down_l;
    up_l.type = InputEventType::MouseUp;
    up_l.timestamp_ms = 120;
    auto r_up_l = arbiter->Process(up_l, qv::core::WHEN_HAS_IMAGE);
    EXPECT_EQ(r_up_l.arm_timer_ms, 220u);

    // Opposite-side MouseDown (x=800 of 1000) flushes pending left click immediately.
    InputEvent down_r = down_l;
    down_r.x_dip = 800.0f;
    down_r.timestamp_ms = 180;
    auto r_flush = arbiter->Process(down_r, qv::core::WHEN_HAS_IMAGE);
    EXPECT_EQ(r_flush.outcome, InputOutcome::ExecuteCommand);
    EXPECT_EQ(r_flush.command_id, cfg.cmd_single_click_left);
    EXPECT_FLOAT_EQ(r_flush.click_x_dip, 200.0f);
    EXPECT_FLOAT_EQ(r_flush.click_viewport_w_dip, 1000.0f);

    // Complete right click and let timer fire at 420ms.
    InputEvent up_r = down_r;
    up_r.type = InputEventType::MouseUp;
    up_r.timestamp_ms = 200;
    EXPECT_EQ(arbiter->Process(up_r, qv::core::WHEN_HAS_IMAGE).arm_timer_ms, 220u);

    InputEvent tick{};
    tick.type = InputEventType::TimerTick;
    tick.timestamp_ms = 420;
    auto r_tick = arbiter->Process(tick, qv::core::WHEN_HAS_IMAGE);
    EXPECT_EQ(r_tick.outcome, InputOutcome::ExecuteCommand);
    EXPECT_EQ(r_tick.command_id, cfg.cmd_single_click_left);
    EXPECT_FLOAT_EQ(r_tick.click_x_dip, 800.0f);

    // Late MouseDblClick within sys_dblclick_ms + 50ms (420 + 450 = 870) is suppressed.
    InputEvent dbl{};
    dbl.type = InputEventType::MouseDblClick;
    dbl.button = MouseButton::Left;
    dbl.x_dip = 800.0f;
    dbl.viewport_w_dip = 1000.0f;
    dbl.timestamp_ms = 870;
    EXPECT_EQ(arbiter->Process(dbl, qv::core::WHEN_HAS_IMAGE).outcome, InputOutcome::ConsumedOnly);

    // MouseDblClick after guard window (871ms) triggers double-click zoom.
    dbl.timestamp_ms = 871;
    auto r_dbl = arbiter->Process(dbl, qv::core::WHEN_HAS_IMAGE);
    EXPECT_EQ(r_dbl.outcome, InputOutcome::ExecuteCommand);
    EXPECT_EQ(r_dbl.command_id, cfg.cmd_double_click_left);

    // Updating double_click_delay_ms via SetConfig updates armed timer delay.
    cfg.double_click_delay_ms = 350;
    arbiter->SetConfig(cfg);
    down_l.timestamp_ms = 2000;
    arbiter->Process(down_l, qv::core::WHEN_HAS_IMAGE);
    up_l.timestamp_ms = 2020;
    EXPECT_EQ(arbiter->Process(up_l, qv::core::WHEN_HAS_IMAGE).arm_timer_ms, 350u);
}

TEST(InputArbiterTests, GestureWheelUpCenteredClockwise4WayAnd8Way) {
    auto test_sector = [](uint32_t count, float dx, float dy) -> int32_t {
        InputArbiterConfig cfg{};
        cfg.enable_gesture_wheel = true;
        cfg.gesture_sector_count = count;
        auto arbiter = qv::core::CreateInputArbiter(cfg);

        InputEvent down{};
        down.type = InputEventType::MouseDown;
        down.button = MouseButton::Right;
        down.x_dip = 500.0f;
        down.y_dip = 400.0f;
        arbiter->Process(down, qv::core::WHEN_HAS_IMAGE);

        InputEvent move = down;
        move.type = InputEventType::MouseMove;
        move.x_dip = 500.0f + dx;
        move.y_dip = 400.0f + dy;
        auto r = arbiter->Process(move, qv::core::WHEN_HAS_IMAGE);
        EXPECT_EQ(r.outcome, InputOutcome::UpdateGestureWheel);
        return r.gesture_sector;
    };

    // 8-way: Up=0, Up-Right=1, Right=2, Down-Right=3, Down=4, Down-Left=5, Left=6, Up-Left=7
    EXPECT_EQ(test_sector(8u,   0.0f, -60.0f), 0);
    EXPECT_EQ(test_sector(8u,  60.0f, -60.0f), 1);
    EXPECT_EQ(test_sector(8u,  60.0f,   0.0f), 2);
    EXPECT_EQ(test_sector(8u,  60.0f,  60.0f), 3);
    EXPECT_EQ(test_sector(8u,   0.0f,  60.0f), 4);
    EXPECT_EQ(test_sector(8u, -60.0f,  60.0f), 5);
    EXPECT_EQ(test_sector(8u, -60.0f,   0.0f), 6);
    EXPECT_EQ(test_sector(8u, -60.0f, -60.0f), 7);
    EXPECT_EQ(test_sector(8u,  10.0f,   0.0f), -1); // Inside 24 DIP cancel radius

    // 4-way: Up=0, Right=1, Down=2, Left=3
    EXPECT_EQ(test_sector(4u,   0.0f, -60.0f), 0);
    EXPECT_EQ(test_sector(4u,  60.0f,   0.0f), 1);
    EXPECT_EQ(test_sector(4u,   0.0f,  60.0f), 2);
    EXPECT_EQ(test_sector(4u, -60.0f,   0.0f), 3);
}

TEST(InputArbiterTests, RightDragZoomEmitsBeginAndUpdateWhenGestureWheelDisabled) {
    InputArbiterConfig cfg{};
    cfg.enable_gesture_wheel = false;
    auto arbiter = qv::core::CreateInputArbiter(cfg);

    InputEvent rdown{};
    rdown.type = InputEventType::MouseDown;
    rdown.button = MouseButton::Right;
    rdown.x_dip = 400.0f;
    rdown.y_dip = 300.0f;
    arbiter->Process(rdown, qv::core::WHEN_HAS_IMAGE);

    InputEvent rmove = rdown;
    rmove.type = InputEventType::MouseMove;
    rmove.y_dip = 290.0f; // 10 DIP >= 6 DIP deadzone
    EXPECT_EQ(arbiter->Process(rmove, qv::core::WHEN_HAS_IMAGE).outcome, InputOutcome::BeginRightDragZoom);

    rmove.y_dip = 250.0f; // Drag up -> zoom in
    auto r_in = arbiter->Process(rmove, qv::core::WHEN_HAS_IMAGE);
    EXPECT_EQ(r_in.outcome, InputOutcome::UpdateRightDragZoom);
    EXPECT_GT(r_in.zoom_factor, 1.0f);

    rmove.y_dip = 310.0f; // Drag down -> zoom out
    auto r_out = arbiter->Process(rmove, qv::core::WHEN_HAS_IMAGE);
    EXPECT_EQ(r_out.outcome, InputOutcome::UpdateRightDragZoom);
    EXPECT_LT(r_out.zoom_factor, 1.0f);

    InputEvent rup = rmove;
    rup.type = InputEventType::MouseUp;
    EXPECT_EQ(arbiter->Process(rup, qv::core::WHEN_HAS_IMAGE).outcome, InputOutcome::ConsumedOnly);
}

TEST(InputArbiterTests, ToolbarOnPointerLeaveClearsDragAndPressAndHidesAfter150ms) {
    qv::ui::UiRoot root{};
    auto bus = qv::core::CreateCommandBus();
    bool cmd_fired = false;
    qv::core::CommandDesc desc{};
    desc.id = 2104u;
    desc.key = "view.zoom_100";
    desc.required_mask = qv::core::WHEN_HAS_IMAGE;
    desc.invoke = [](void* ctx, const qv::core::CommandContext&) {
        *static_cast<bool*>(ctx) = true;
        return true;
    };
    desc.user_ctx = &cmd_fired;
    bus->RegisterCommand(desc);

    qv::ui::ToolbarRuntimeState st{};
    st.mode = qv::ui::ToolbarMode::Animated;
    st.active_when_mask = qv::core::WHEN_HAS_IMAGE | qv::core::WHEN_IS_ANIMATED;
    st.anim_frame_count = 10u;
    st.anim_frame_index = 2u;
    st.show_toolbar = true;
    st.pinned = false;
    st.ui_animations_enabled = true;

    const float vw = 1280.0f, vh = 800.0f, dpi = 1.0f;
    // Hover into bottom toolbar trigger zone so toolbar becomes visible.
    root.HandlePointerMove(640.0f, 760.0f, 1000u, vw, vh, dpi, st, bus.get());
    root.Update(1200u, vw, vh, dpi, st, bus.get());
    EXPECT_TRUE(root.Toolbar().IsVisible());

    // Compute exact slot and scrub bar rects.
    qv::ui::Rect cap{}, scrub{}, pill{}, speed{};
    std::vector<qv::ui::ToolbarResolvedSlot> slots;
    ASSERT_TRUE(root.Toolbar().ComputeLayout(vw, vh, dpi, st, bus.get(), cap, scrub, pill, speed, slots));
    ASSERT_FALSE(scrub.Empty());

    qv::core::CommandContext cctx{0u, st.active_when_mask, {}, {}};

    // 1) Start scrub drag, then trigger PointerLeave -> subsequent move must NOT scrub.
    const float sx = scrub.x + scrub.w * 0.5f;
    const float sy = scrub.y + scrub.h * 0.5f;
    auto down_scrub = root.Toolbar().OnPointerDown(sx, sy, 1250u, vw, vh, dpi, st, bus.get(), cctx);
    EXPECT_TRUE(down_scrub.scrub_changed);

    root.HandlePointerLeave(1300u);
    auto move_after_leave = root.Toolbar().OnPointerMove(sx + 20.0f, sy, 1310u, vw, vh, dpi, st, bus.get());
    EXPECT_FALSE(move_after_leave.scrub_changed);

    // 2) Press down on view.zoom_100 button, then trigger PointerLeave -> PointerUp must NOT dispatch.
    for (const auto& s : slots) {
        if (s.command_key == "core.view.zoom_100" || s.command_key == "view.zoom_100") {
            const float bx = s.rect_px.x + s.rect_px.w * 0.5f;
            const float by = s.rect_px.y + s.rect_px.h * 0.5f;
            root.Toolbar().OnPointerDown(bx, by, 1350u, vw, vh, dpi, st, bus.get(), cctx);
            root.HandlePointerLeave(1360u);
            auto up_after = root.Toolbar().OnPointerUp(bx, by, 1370u, vw, vh, dpi, st, bus.get(), cctx);
            EXPECT_FALSE(up_after.dispatched_command);
            EXPECT_FALSE(cmd_fired);
            break;
        }
    }

    // 3) After 150ms leave delay + fade out, toolbar hides cleanly.
    root.HandlePointerLeave(2000u);
    root.Update(2100u, vw, vh, dpi, st, bus.get()); // 100ms < 150ms -> still visible
    EXPECT_TRUE(root.Toolbar().IsVisible());
    for (uint64_t t = 2160u; t <= 2600u; t += 20u) {
        root.Update(t, vw, vh, dpi, st, bus.get());
    }
    EXPECT_FALSE(root.Toolbar().IsVisible());
}

} // namespace
