#include "pch.h"
#include <gtest/gtest.h>
#include "GestureWheelController.h"
#include "EditState.h"
#include <array>
#include <cmath>

using namespace QuickView;

namespace {

std::array<MouseActionTarget, 4> MakeDefault4Actions() {
    const auto raw = GetDefaultGestureWheelActions4();
    return {
        static_cast<MouseActionTarget>(raw[0]),
        static_cast<MouseActionTarget>(raw[1]),
        static_cast<MouseActionTarget>(raw[2]),
        static_cast<MouseActionTarget>(raw[3]),
    };
}

std::array<MouseActionTarget, 8> MakeDefault8Actions() {
    const auto raw = GetDefaultGestureWheelActions8();
    return {
        static_cast<MouseActionTarget>(raw[0]),
        static_cast<MouseActionTarget>(raw[1]),
        static_cast<MouseActionTarget>(raw[2]),
        static_cast<MouseActionTarget>(raw[3]),
        static_cast<MouseActionTarget>(raw[4]),
        static_cast<MouseActionTarget>(raw[5]),
        static_cast<MouseActionTarget>(raw[6]),
        static_cast<MouseActionTarget>(raw[7]),
    };
}

} // namespace

// ---------------------------------------------------------------------------
// 1. Sector Geometry & Deadzone Math
// ---------------------------------------------------------------------------

TEST(GestureWheelMathTests, InnerDeadzoneReturnsCancelSector) {
    EXPECT_EQ(GestureWheelMath::ResolveSector(0.0f, 0.0f, 4, 28.0f), -1);
    EXPECT_EQ(GestureWheelMath::ResolveSector(19.0f, -19.0f, 4, 28.0f), -1); // 19^2 + 19^2 = 722 <= 784
    EXPECT_EQ(GestureWheelMath::ResolveSector(0.0f, -28.0f, 8, 28.0f), -1);
    EXPECT_NE(GestureWheelMath::ResolveSector(0.0f, -29.0f, 8, 28.0f), -1);
}

TEST(GestureWheelMathTests, FourWaySectorsMapClockwiseFromUp) {
    EXPECT_EQ(GestureWheelMath::ResolveSector(0.0f, -60.0f, 4, 28.0f), 0);  // Up
    EXPECT_EQ(GestureWheelMath::ResolveSector(60.0f, 0.0f, 4, 28.0f), 1);   // Right
    EXPECT_EQ(GestureWheelMath::ResolveSector(0.0f, 60.0f, 4, 28.0f), 2);   // Down
    EXPECT_EQ(GestureWheelMath::ResolveSector(-60.0f, 0.0f, 4, 28.0f), 3);  // Left

    // Near 45-degree boundary checks
    EXPECT_EQ(GestureWheelMath::ResolveSector(40.0f, -50.0f, 4, 28.0f), 0);
    EXPECT_EQ(GestureWheelMath::ResolveSector(50.0f, -40.0f, 4, 28.0f), 1);
    EXPECT_EQ(GestureWheelMath::ResolveSector(-50.0f, -40.0f, 4, 28.0f), 3);
    EXPECT_EQ(GestureWheelMath::ResolveSector(-40.0f, -50.0f, 4, 28.0f), 0);
}

TEST(GestureWheelMathTests, EightWaySectorsMapAllOctantsClockwise) {
    EXPECT_EQ(GestureWheelMath::ResolveSector(0.0f, -70.0f, 8, 28.0f), 0);   // Up
    EXPECT_EQ(GestureWheelMath::ResolveSector(50.0f, -50.0f, 8, 28.0f), 1);  // Up-Right
    EXPECT_EQ(GestureWheelMath::ResolveSector(70.0f, 0.0f, 8, 28.0f), 2);    // Right
    EXPECT_EQ(GestureWheelMath::ResolveSector(50.0f, 50.0f, 8, 28.0f), 3);   // Down-Right
    EXPECT_EQ(GestureWheelMath::ResolveSector(0.0f, 70.0f, 8, 28.0f), 4);    // Down
    EXPECT_EQ(GestureWheelMath::ResolveSector(-50.0f, 50.0f, 8, 28.0f), 5);  // Down-Left
    EXPECT_EQ(GestureWheelMath::ResolveSector(-70.0f, 0.0f, 8, 28.0f), 6);   // Left
    EXPECT_EQ(GestureWheelMath::ResolveSector(-50.0f, -50.0f, 8, 28.0f), 7); // Up-Left
}

TEST(GestureWheelMathTests, ClampVisualCenterKeepsWheelInsideViewport) {
    const D2D1_POINT_2F cTopLeft = GestureWheelMath::ClampVisualCenter(
        POINT{ 10, 15 }, 1280.0f, 800.0f, 114.0f, 14.0f);
    EXPECT_FLOAT_EQ(cTopLeft.x, 128.0f);
    EXPECT_FLOAT_EQ(cTopLeft.y, 128.0f);

    const D2D1_POINT_2F cBottomRight = GestureWheelMath::ClampVisualCenter(
        POINT{ 1275, 795 }, 1280.0f, 800.0f, 114.0f, 14.0f);
    EXPECT_FLOAT_EQ(cBottomRight.x, 1280.0f - 128.0f);
    EXPECT_FLOAT_EQ(cBottomRight.y, 800.0f - 128.0f);

    // Undersized viewport falls back to center without inversion
    const D2D1_POINT_2F cTiny = GestureWheelMath::ClampVisualCenter(
        POINT{ 10, 10 }, 200.0f, 180.0f, 114.0f, 14.0f);
    EXPECT_FLOAT_EQ(cTiny.x, 100.0f);
    EXPECT_FLOAT_EQ(cTiny.y, 90.0f);
}

// ---------------------------------------------------------------------------
// 2. Controller Lifecycle: Release Mode, Crossing Mode & Edge Stability
// ---------------------------------------------------------------------------

TEST(GestureWheelControllerTests, ReleaseModeHighlightsSwitchesAndCancelsInCenter) {
    GestureWheelController ctrl;
    const auto actions = MakeDefault4Actions();

    ctrl.Begin(POINT{ 400, 400 }, POINT{ 400, 392 }, 1280.0f, 800.0f, 1.0f, VK_RBUTTON, 4, false, actions);
    EXPECT_TRUE(ctrl.IsActive());
    EXPECT_EQ(ctrl.GetActiveSector(), -1);

    MouseActionTarget triggered = MouseActionTarget::None;
    // Move right past inner deadzone (28px at 1.0x DPI)
    EXPECT_EQ(ctrl.UpdateCursor(POINT{ 460, 400 }, triggered), GestureWheelUpdateResult::HighlightChanged);
    EXPECT_EQ(triggered, MouseActionTarget::None);
    EXPECT_EQ(ctrl.GetActiveSector(), 1);

    // Move back into center deadzone -> cancels safely on release
    EXPECT_EQ(ctrl.UpdateCursor(POINT{ 405, 405 }, triggered), GestureWheelUpdateResult::HighlightChanged);
    EXPECT_EQ(ctrl.GetActiveSector(), -1);
    MouseActionTarget committed = MouseActionTarget::ZoomFit;
    EXPECT_FALSE(ctrl.CommitOnRelease(committed));
    EXPECT_EQ(committed, MouseActionTarget::None);
    EXPECT_FALSE(ctrl.IsActive());

    // Start again, select Right (NavNext), commit on release
    ctrl.Begin(POINT{ 400, 400 }, POINT{ 460, 400 }, 1280.0f, 800.0f, 1.0f, VK_RBUTTON, 4, false, actions);
    EXPECT_EQ(ctrl.GetActiveSector(), 1);
    EXPECT_TRUE(ctrl.CommitOnRelease(committed));
    EXPECT_EQ(committed, MouseActionTarget::NavNext);
    EXPECT_FALSE(ctrl.IsActive());
}

TEST(GestureWheelControllerTests, CrossingModeTriggersImmediatelyOutsideOuterRing) {
    GestureWheelController ctrl;
    auto actions = MakeDefault8Actions();
    actions[6] = MouseActionTarget::None; // Unbound Left sector

    ctrl.Begin(POINT{ 500, 400 }, POINT{ 500, 390 }, 1280.0f, 800.0f, 1.0f, VK_MBUTTON, 8, true, actions);
    EXPECT_TRUE(ctrl.IsActive());
    EXPECT_TRUE(ctrl.IsCrossingMode());

    MouseActionTarget triggered = MouseActionTarget::None;
    // Inside sector 2 (Right) but not yet past triggerRadius (132 + 6 = 138px)
    EXPECT_EQ(ctrl.UpdateCursor(POINT{ 600, 400 }, triggered), GestureWheelUpdateResult::HighlightChanged);
    EXPECT_EQ(ctrl.GetActiveSector(), 2);
    EXPECT_EQ(triggered, MouseActionTarget::None);
    EXPECT_TRUE(ctrl.IsActive());

    // Crossing unbound Left sector (6) does NOT falsely trigger or close the wheel
    EXPECT_EQ(ctrl.UpdateCursor(POINT{ 300, 400 }, triggered), GestureWheelUpdateResult::HighlightChanged);
    EXPECT_EQ(ctrl.GetActiveSector(), 6);
    EXPECT_EQ(triggered, MouseActionTarget::None);
    EXPECT_TRUE(ctrl.IsActive());

    // Crossing bound Up-Right sector (1 = RotateCW) triggers and closes immediately
    EXPECT_EQ(ctrl.UpdateCursor(POINT{ 620, 280 }, triggered), GestureWheelUpdateResult::TriggeredAndClosed);
    EXPECT_EQ(triggered, MouseActionTarget::RotateCW);
    EXPECT_FALSE(ctrl.IsActive());
}

TEST(GestureWheelControllerTests, HotkeyHoldAndStickyBlenderHybridFlow) {
    GestureWheelController ctrl;
    const auto actions = MakeDefault4Actions();

    // 1. HotkeyHold: move out of deadzone -> release commits immediately
    ctrl.BeginFromHotkey(POINT{ 500, 400 }, 1280.0f, 800.0f, 1.0f, 'Q', 4, false, actions);
    EXPECT_TRUE(ctrl.IsActive());
    EXPECT_TRUE(ctrl.IsHotkeyHold());
    EXPECT_EQ(ctrl.GetTriggerHotkeyVk(), static_cast<uint32_t>('Q'));
    EXPECT_EQ(ctrl.GetActiveSector(), -1);

    MouseActionTarget triggered = MouseActionTarget::None;
    EXPECT_EQ(ctrl.UpdateCursor(POINT{ 560, 400 }, triggered), GestureWheelUpdateResult::HighlightChanged);
    EXPECT_EQ(ctrl.GetActiveSector(), 1); // Right = NavNext

    MouseActionTarget committed = MouseActionTarget::None;
    EXPECT_TRUE(ctrl.CommitOnRelease(committed));
    EXPECT_EQ(committed, MouseActionTarget::NavNext);
    EXPECT_FALSE(ctrl.IsActive());

    // 2. HotkeyHold near left edge -> released inside deadzone -> promotes to HotkeySticky
    ctrl.BeginFromHotkey(POINT{ 12, 400 }, 1280.0f, 800.0f, 1.0f, 'Q', 4, true, actions);
    EXPECT_TRUE(ctrl.IsHotkeyHold());
    EXPECT_TRUE(ctrl.IsCrossingMode());
    ctrl.PromoteToSticky();
    EXPECT_TRUE(ctrl.IsActive());
    EXPECT_TRUE(ctrl.IsHotkeySticky());
    EXPECT_FALSE(ctrl.IsCrossingMode()); // Sticky disables crossing auto-fire

    // Sticky resolves relative to clamped visualCenter (~128, 400): clicking right of visualCenter at (220, 400) selects Right (1)
    EXPECT_EQ(ctrl.UpdateCursor(POINT{ 320, 400 }, triggered), GestureWheelUpdateResult::HighlightChanged);
    EXPECT_EQ(triggered, MouseActionTarget::None);
    EXPECT_EQ(ctrl.GetActiveSector(), 1);

    // Moving into visual center deadzone (128, 400) cancels
    EXPECT_EQ(ctrl.UpdateCursor(POINT{ 128, 400 }, triggered), GestureWheelUpdateResult::HighlightChanged);
    EXPECT_EQ(ctrl.GetActiveSector(), -1);
    EXPECT_FALSE(ctrl.CommitOnRelease(committed));
    EXPECT_FALSE(ctrl.IsActive());
}

TEST(GestureWheelControllerTests, EdgeClampedVisualCenterDoesNotInvertPointerDirection) {
    GestureWheelController ctrl;
    const auto actions = MakeDefault4Actions();

    // Activate near left window edge (x = 12) at 100% DPI -> visual center clamps to x = 128,
    // while originPt remains (12, 400). Dragging right to (70, 400) is to the LEFT of visualCenter (128),
    // but to the RIGHT of originPt (12) -> must resolve to Right (sector 1), not Left (sector 3).
    ctrl.Begin(POINT{ 12, 400 }, POINT{ 70, 400 }, 1280.0f, 800.0f, 1.0f, VK_RBUTTON, 4, false, actions);
    EXPECT_FLOAT_EQ(ctrl.GetVisualCenter().x, 128.0f);
    EXPECT_EQ(ctrl.GetActiveSector(), 1);
}

TEST(GestureWheelControllerTests, DpiScalingScalesDeadzoneAndTriggerRadius) {
    GestureWheelController ctrl;
    const auto actions = MakeDefault4Actions();

    // At 200% DPI, inner deadzone = 56px, outer = 228px, trigger = 240px.
    ctrl.Begin(POINT{ 500, 500 }, POINT{ 500, 460 }, 2560.0f, 1600.0f, 2.0f, VK_RBUTTON, 4, true, actions);
    EXPECT_FLOAT_EQ(ctrl.GetInnerRadiusPx(), 56.0f);
    EXPECT_FLOAT_EQ(ctrl.GetOuterRadiusPx(), 228.0f);
    EXPECT_FLOAT_EQ(ctrl.GetTriggerRadiusPx(), 240.0f);
    // 40px displacement is inside 56px DPI-scaled deadzone
    EXPECT_EQ(ctrl.GetActiveSector(), -1);
}

TEST(GestureWheelControllerTests, ReleaseModeInfiniteOuterRadiusKeepsHighlightBeyondOuterRing) {
    GestureWheelController ctrl;
    const auto actions = MakeDefault8Actions();

    ctrl.Begin(POINT{ 500, 500 }, POINT{ 500, 460 }, 1920.0f, 1080.0f, 1.0f, VK_RBUTTON, 8, false, actions);
    EXPECT_EQ(ctrl.GetActiveSector(), 0); // Up

    // Fast flick 450px past outerRadius (138px): must remain highlighted and commit on release
    MouseActionTarget triggered = MouseActionTarget::None;
    EXPECT_EQ(ctrl.UpdateCursor(POINT{ 950, 500 }, triggered), GestureWheelUpdateResult::HighlightChanged);
    EXPECT_EQ(triggered, MouseActionTarget::None);
    EXPECT_EQ(ctrl.GetActiveSector(), 2); // Right
    EXPECT_TRUE(ctrl.IsActive());

    MouseActionTarget committed = MouseActionTarget::None;
    EXPECT_TRUE(ctrl.CommitOnRelease(committed));
    EXPECT_EQ(committed, MouseActionTarget::NavNext);
    EXPECT_FALSE(ctrl.IsActive());
}

TEST(GestureWheelControllerTests, EdgeClampAllFourSidesPreservesOriginDirection) {
    const auto actions = MakeDefault4Actions();
    GestureWheelController ctrl;

    // Right edge clamp: visual center shifts left, small upward drag stays Up (0), not Right (1)
    ctrl.Begin(POINT{ 1270, 400 }, POINT{ 1270, 355 }, 1280.0f, 800.0f, 1.0f, VK_RBUTTON, 4, false, actions);
    EXPECT_LT(ctrl.GetVisualCenter().x, 1200.0f);
    EXPECT_EQ(ctrl.GetActiveSector(), 0);

    // Top edge clamp: visual center shifts down, leftward drag stays Left (3), not Up (0)
    ctrl.Begin(POINT{ 640, 10 }, POINT{ 595, 10 }, 1280.0f, 800.0f, 1.0f, VK_RBUTTON, 4, false, actions);
    EXPECT_GT(ctrl.GetVisualCenter().y, 100.0f);
    EXPECT_EQ(ctrl.GetActiveSector(), 3);

    // Bottom edge clamp: visual center shifts up, downward drag stays Down (2), not Up (0)
    ctrl.Begin(POINT{ 640, 790 }, POINT{ 640, 835 }, 1280.0f, 800.0f, 1.0f, VK_RBUTTON, 4, false, actions);
    EXPECT_LT(ctrl.GetVisualCenter().y, 700.0f);
    EXPECT_EQ(ctrl.GetActiveSector(), 2);
}

// ---------------------------------------------------------------------------
// 3. Compatibility & Config Guardrails
// ---------------------------------------------------------------------------

TEST(GestureWheelConfigTests, TriggerAndSlotActionCompatibilityMatrix) {
    EXPECT_TRUE(IsMouseTriggerActionCompatible(MouseTrigger::LeftDrag, MouseActionTarget::GestureWheel));
    EXPECT_TRUE(IsMouseTriggerActionCompatible(MouseTrigger::MiddleDrag, MouseActionTarget::GestureWheel));
    EXPECT_TRUE(IsMouseTriggerActionCompatible(MouseTrigger::RightDrag, MouseActionTarget::GestureWheel));
    EXPECT_TRUE(IsMouseTriggerActionCompatible(MouseTrigger::XButton1Drag, MouseActionTarget::GestureWheel));
    EXPECT_TRUE(IsMouseTriggerActionCompatible(MouseTrigger::XButton2Drag, MouseActionTarget::GestureWheel));

    EXPECT_FALSE(IsMouseTriggerActionCompatible(MouseTrigger::RightClick, MouseActionTarget::GestureWheel));
    EXPECT_FALSE(IsMouseTriggerActionCompatible(MouseTrigger::LeftDblClick, MouseActionTarget::GestureWheel));
    EXPECT_FALSE(IsMouseTriggerActionCompatible(MouseTrigger::VerticalWheel, MouseActionTarget::GestureWheel));

    // Slot allowlist permits discrete commands and forbids self-recursion / continuous drag actions
    EXPECT_TRUE(IsGestureWheelSlotActionAllowed(MouseActionTarget::None));
    EXPECT_TRUE(IsGestureWheelSlotActionAllowed(MouseActionTarget::ZoomFit));
    EXPECT_TRUE(IsGestureWheelSlotActionAllowed(MouseActionTarget::ContextMenu));
    EXPECT_TRUE(IsGestureWheelSlotActionAllowed(MouseActionTarget::ExitApp));
    EXPECT_TRUE(IsGestureWheelSlotActionAllowed(MouseActionTarget::ViewPan));

    EXPECT_FALSE(IsGestureWheelSlotActionAllowed(MouseActionTarget::GestureWheel));
    EXPECT_FALSE(IsGestureWheelSlotActionAllowed(MouseActionTarget::WindowDrag));
    EXPECT_FALSE(IsGestureWheelSlotActionAllowed(MouseActionTarget::PanImage));
    EXPECT_FALSE(IsGestureWheelSlotActionAllowed(MouseActionTarget::Zoom));
    EXPECT_FALSE(IsGestureWheelSlotActionAllowed(MouseActionTarget::Loupe));
    EXPECT_FALSE(IsGestureWheelSlotActionAllowed(MouseActionTarget::CropRegionDrag));

    // Verify orthogonal 4/8-way defaults (cardinal inheritance + zero destructive defaults)
    const auto d4 = GetDefaultGestureWheelActions4();
    const auto d8 = GetDefaultGestureWheelActions8();
    EXPECT_EQ(static_cast<MouseActionTarget>(d4[0]), MouseActionTarget::ToggleFullscreen);
    EXPECT_EQ(static_cast<MouseActionTarget>(d4[1]), MouseActionTarget::NavNext);
    EXPECT_EQ(static_cast<MouseActionTarget>(d4[2]), MouseActionTarget::ToggleGallery);
    EXPECT_EQ(static_cast<MouseActionTarget>(d4[3]), MouseActionTarget::NavPrev);

    EXPECT_EQ(d8[0], d4[0]);
    EXPECT_EQ(d8[2], d4[1]);
    EXPECT_EQ(d8[4], d4[2]);
    EXPECT_EQ(d8[6], d4[3]);
    EXPECT_EQ(static_cast<MouseActionTarget>(d8[1]), MouseActionTarget::RotateCW);
    EXPECT_EQ(static_cast<MouseActionTarget>(d8[3]), MouseActionTarget::OcrText);
    EXPECT_EQ(static_cast<MouseActionTarget>(d8[5]), MouseActionTarget::CopyPixels);
    EXPECT_EQ(static_cast<MouseActionTarget>(d8[7]), MouseActionTarget::RotateCCW);
}
