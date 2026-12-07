#include "qv_core/command_bus.h"
#include "qv_core/input_arbiter.h"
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
    // but dragging rightward (+40 DIP to x=50) MUST still evaluate East (sector 0), never inverted West!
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
    EXPECT_EQ(r_wheel.gesture_sector, 0);               // True East sector relative to x=10!

    rup.x_dip = 50.0f;
    rup.y_dip = 400.0f;
    auto r_commit = arbiter->Process(rup, qv::core::WHEN_HAS_IMAGE);
    EXPECT_EQ(r_commit.outcome, InputOutcome::CommitGestureWheel);
    EXPECT_EQ(r_commit.gesture_sector, 0);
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

} // namespace
