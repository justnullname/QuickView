#include "pch.h"
#include <gtest/gtest.h>
#include "FilmstripPolicy.h"

using QuickView::FilmstripAutoState;
using QuickView::FilmstripSuspendReason;

TEST(FilmstripPolicyTests, ShouldAutoShowRespectsConfigAndContextMatrix) {
    FilmstripAutoState state;

    // Disabled config -> never auto-show
    EXPECT_FALSE(state.ShouldAutoShow(false, false, true, 5, false));

    // Enabled config: single-image folders also show the pinned filmstrip (Option A)
    EXPECT_TRUE(state.ShouldAutoShow(true, false, true, 1, false));
    EXPECT_TRUE(state.ShouldAutoShow(true, false, true, 12, false));

    // Guard conditions
    EXPECT_FALSE(state.ShouldAutoShow(true, true, true, 5, false));   // Peek mode
    EXPECT_FALSE(state.ShouldAutoShow(true, false, false, 5, false)); // No active image
    EXPECT_FALSE(state.ShouldAutoShow(true, false, true, 0, false));  // Empty navigator
    EXPECT_FALSE(state.ShouldAutoShow(true, false, true, 5, true));   // FullGrid active

    // Session dismissal suppresses auto-show until cleared
    state.dismissedByUser = true;
    EXPECT_FALSE(state.ShouldAutoShow(true, false, true, 5, false));
}

TEST(FilmstripPolicyTests, NestedSuspendAndResumeRestoresOnlyWhenAllReasonsClear) {
    FilmstripAutoState state;

    // Enter Compare while filmstrip is visible and pinned
    EXPECT_TRUE(state.BeginSuspend(FilmstripSuspendReason::Compare, true, true));
    EXPECT_TRUE(state.IsSuspended());
    EXPECT_TRUE(state.HasReason(FilmstripSuspendReason::Compare));
    EXPECT_FALSE(state.ShouldAutoShow(true, false, true, 4, false));

    // Enter Overlay nested while already suspended by Compare
    state.BeginSuspend(FilmstripSuspendReason::Overlay, false, false);
    EXPECT_TRUE(state.HasReason(FilmstripSuspendReason::Compare));
    EXPECT_TRUE(state.HasReason(FilmstripSuspendReason::Overlay));

    // Exit Overlay first -> still suspended by Compare, do not restore yet
    bool shouldRestore = false;
    EXPECT_FALSE(state.EndSuspend(FilmstripSuspendReason::Overlay, false, shouldRestore));
    EXPECT_FALSE(shouldRestore);
    EXPECT_TRUE(state.IsSuspended());

    // Exit Compare -> all reasons cleared, restore because it was pinned before suspend
    EXPECT_TRUE(state.EndSuspend(FilmstripSuspendReason::Compare, false, shouldRestore));
    EXPECT_TRUE(shouldRestore);
    EXPECT_FALSE(state.IsSuspended());
}

TEST(FilmstripPolicyTests, SessionDismissedIsRespectedAcrossSuspendUnlessExplicitlyPinned) {
    FilmstripAutoState state;
    state.dismissedByUser = true;

    // Suspended while hidden/unpinned with AlwaysShowFilmstrip=true but dismissedByUser=true
    state.BeginSuspend(FilmstripSuspendReason::Crop, false, false);
    bool shouldRestore = false;
    EXPECT_FALSE(state.EndSuspend(FilmstripSuspendReason::Crop, true, shouldRestore));
    EXPECT_FALSE(shouldRestore);

    // If user explicitly pinned in session before suspend (even if dismissedByUser was stale), restore it
    state.BeginSuspend(FilmstripSuspendReason::Crop, true, true);
    EXPECT_TRUE(state.EndSuspend(FilmstripSuspendReason::Crop, true, shouldRestore));
    EXPECT_TRUE(shouldRestore);
}

TEST(FilmstripPolicyTests, WindowTooSmallThresholdScalesWithDpi) {
    // 100% DPI: threshold is 360x280
    EXPECT_TRUE(FilmstripAutoState::IsWindowLargeEnough(360.0f, 280.0f, 1.0f));
    EXPECT_FALSE(FilmstripAutoState::IsWindowLargeEnough(359.0f, 280.0f, 1.0f));
    EXPECT_FALSE(FilmstripAutoState::IsWindowLargeEnough(360.0f, 279.0f, 1.0f));

    // 150% DPI: threshold is 540x420
    EXPECT_TRUE(FilmstripAutoState::IsWindowLargeEnough(540.0f, 420.0f, 1.5f));
    EXPECT_FALSE(FilmstripAutoState::IsWindowLargeEnough(539.0f, 420.0f, 1.5f));

    // 200% DPI: threshold is 720x560
    EXPECT_TRUE(FilmstripAutoState::IsWindowLargeEnough(720.0f, 560.0f, 2.0f));
    EXPECT_FALSE(FilmstripAutoState::IsWindowLargeEnough(720.0f, 559.0f, 2.0f));

    // Guard against zero/negative uiScale
    EXPECT_TRUE(FilmstripAutoState::IsWindowLargeEnough(360.0f, 280.0f, 0.0f));
}

TEST(FilmstripPolicyTests, SettingsAndHelpHandoffSuspendsUntilBothClosed) {
    FilmstripAutoState state;

    // Open Settings while filmstrip is visible and pinned
    EXPECT_TRUE(state.BeginSuspend(FilmstripSuspendReason::Settings, true, true));
    EXPECT_TRUE(state.HasReason(FilmstripSuspendReason::Settings));

    // From Settings About tab, user opens Help and Settings closes
    state.BeginSuspend(FilmstripSuspendReason::Help, false, false);
    bool shouldRestore = false;
    EXPECT_FALSE(state.EndSuspend(FilmstripSuspendReason::Settings, true, shouldRestore));
    EXPECT_FALSE(shouldRestore);
    EXPECT_TRUE(state.IsSuspended());

    // Closing Help clears the last suspend reason -> filmstrip restores
    EXPECT_TRUE(state.EndSuspend(FilmstripSuspendReason::Help, true, shouldRestore));
    EXPECT_TRUE(shouldRestore);
    EXPECT_FALSE(state.IsSuspended());
}

TEST(FilmstripPolicyTests, DisablingAlwaysShowInsideSettingsClearsSavedRestoreState) {
    FilmstripAutoState state;

    // Filmstrip was auto-pinned when opening Settings
    EXPECT_TRUE(state.BeginSuspend(FilmstripSuspendReason::Settings, true, true));

    // User toggles AlwaysShowFilmstrip OFF while Settings is open -> ClearSavedSuspendState
    state.ClearSavedSuspendState();

    // Closing Settings with alwaysShowConfig=false must NOT restore the filmstrip
    bool shouldRestore = false;
    EXPECT_FALSE(state.EndSuspend(FilmstripSuspendReason::Settings, false, shouldRestore));
    EXPECT_FALSE(shouldRestore);
}

TEST(FilmstripPolicyTests, EnablingAlwaysShowInsideSettingsRestoresOnSettingsClose) {
    FilmstripAutoState state;

    // Filmstrip was hidden when user opened Settings
    EXPECT_TRUE(state.BeginSuspend(FilmstripSuspendReason::Settings, false, false));

    // User toggles AlwaysShowFilmstrip ON inside Settings, then closes Settings
    bool shouldRestore = false;
    EXPECT_TRUE(state.EndSuspend(FilmstripSuspendReason::Settings, true, shouldRestore));
    EXPECT_TRUE(shouldRestore);
}

