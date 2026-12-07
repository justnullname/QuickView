#include "qv_core/view_state.h"
#include <gtest/gtest.h>
#include <cmath>

namespace {

using namespace qv::core;

TEST(ViewportPhysicsTests, TallSkinnyImageClampsAxesIndependently) {
    // Audit #9: extreme aspect ratio (100 x 8000) must clamp width/height independently
    // to min_window_w / max_work_area instead of scaling up the long edge proportionally.
    ViewportConstraints c{};
    c.work_area = {0.0f, 0.0f, 1920.0f, 1040.0f};
    c.min_window_w = 240.0f;
    c.min_window_h = 180.0f;
    c.max_screen_ratio = 0.80f;

    const RectF cur{100.0f, 100.0f, 800.0f, 600.0f};
    const auto res = ComputeAdaptedWindowRect(100.0f, 8000.0f, cur, c);
    ASSERT_TRUE(res.should_resize);
    EXPECT_GE(res.window_rect.width, c.min_window_w - 0.5f);
    EXPECT_LE(res.window_rect.height, c.work_area.height * c.max_screen_ratio + 1.0f);
    EXPECT_LE(res.window_rect.width, c.work_area.width * c.max_screen_ratio + 1.0f);
}

TEST(ViewportPhysicsTests, TinyPlaceholderSuppressesWindowResize) {
    // Audit #10: <= 16x16 non-vector placeholder must NOT trigger window resize.
    ViewportConstraints c{};
    const RectF cur{200.0f, 150.0f, 800.0f, 600.0f};

    const auto res = ComputeAdaptedWindowRect(16.0f, 16.0f, cur, c);
    EXPECT_FALSE(res.should_resize);
    EXPECT_FLOAT_EQ(res.window_rect.width, cur.width);
    EXPECT_FLOAT_EQ(res.window_rect.height, cur.height);

    // Vector <= 16px IS allowed to adapt normally.
    c.is_vector = true;
    const auto vec_res = ComputeAdaptedWindowRect(16.0f, 16.0f, cur, c);
    EXPECT_TRUE(vec_res.should_resize);
}

TEST(ViewportPhysicsTests, FixedViewportScaleModesRespectRules) {
    ViewportConstraints c{};
    c.viewport_w = 1000.0f;
    c.viewport_h = 800.0f;

    // Small icon (64x64) in Auto mode stays at 1.0x (never upscaled blurry; audit #9).
    EXPECT_FLOAT_EQ(ComputeFixedViewportScale(64.0f, 64.0f, FixedViewportScaleMode::Auto, 0.0f, c), 1.0f);
    // Fit mode explicitly allows upscaling small icons.
    EXPECT_FLOAT_EQ(ComputeFixedViewportScale(64.0f, 64.0f, FixedViewportScaleMode::Fit, 0.0f, c), 800.0f / 64.0f);
    // Fill mode covers the viewport.
    EXPECT_FLOAT_EQ(ComputeFixedViewportScale(2000.0f, 1000.0f, FixedViewportScaleMode::Fill, 0.0f, c), 0.8f);
    // Actual100 is always 1.0.
    EXPECT_FLOAT_EQ(ComputeFixedViewportScale(4000.0f, 3000.0f, FixedViewportScaleMode::Actual100, 0.0f, c), 1.0f);
    // KeepScale clamps previous valid scale to [0.05, 50.0], falls back to Auto if 0.
    EXPECT_FLOAT_EQ(ComputeFixedViewportScale(4000.0f, 3000.0f, FixedViewportScaleMode::KeepScale, 2.5f, c), 2.5f);
    EXPECT_FLOAT_EQ(ComputeFixedViewportScale(4000.0f, 3000.0f, FixedViewportScaleMode::KeepScale, 120.0f, c), 50.0f);
    EXPECT_FLOAT_EQ(ComputeFixedViewportScale(4000.0f, 3000.0f, FixedViewportScaleMode::KeepScale, 0.0f, c), 0.25f);
}

TEST(ViewportPhysicsTests, WindowAnchorZoomEdgeClampZeroDrift) {
    // Audit #13: window near right/bottom work-area edge hits boundary during anchor zoom;
    // remaining displacement converts into internal pan so the image pixel under cursor does not drift.
    ViewportConstraints c{};
    c.work_area = {0.0f, 0.0f, 1920.0f, 1040.0f};
    c.min_window_w = 200.0f;
    c.min_window_h = 150.0f;

    const float img_w = 1000.0f;
    const float img_h = 800.0f;
    // Place window right up against the right & bottom edge of work area.
    const RectF cur_win{1120.0f, 440.0f, 800.0f, 600.0f};
    const float cur_scale = 0.8f;
    const float cur_pan_x = 0.0f;
    const float cur_pan_y = 0.0f;
    const PointF cursor_screen{1720.0f, 840.0f}; // Inside window

    // Image coordinate under cursor before zoom (relative to image center).
    const float old_cx = cur_win.x + cur_win.width * 0.5f;
    const float old_cy = cur_win.y + cur_win.height * 0.5f;
    const float img_u_before = (cursor_screen.x - (old_cx + cur_pan_x)) / cur_scale;
    const float img_v_before = (cursor_screen.y - (old_cy + cur_pan_y)) / cur_scale;

    const float target_scale = 3.0f;
    const auto res = ApplyWindowAnchorZoom(
        img_w, img_h, cur_win, cur_scale, cur_pan_x, cur_pan_y, target_scale, cursor_screen, c);

    EXPECT_TRUE(res.hit_work_area_edge);
    EXPECT_LE(res.window_rect.x + res.window_rect.width, c.work_area.x + c.work_area.width + 0.5f);
    EXPECT_LE(res.window_rect.y + res.window_rect.height, c.work_area.y + c.work_area.height + 0.5f);

    // Verify image coordinate under cursor after zoom matches (within clamp limits).
    const float new_cx = res.window_rect.x + res.window_rect.width * 0.5f;
    const float new_cy = res.window_rect.y + res.window_rect.height * 0.5f;
    const float img_u_after = (cursor_screen.x - (new_cx + res.pan_x)) / res.scale;
    const float img_v_after = (cursor_screen.y - (new_cy + res.pan_y)) / res.scale;

    EXPECT_NEAR(img_u_after, img_u_before, 0.5f);
    EXPECT_NEAR(img_v_after, img_v_before, 0.5f);
}

TEST(ViewportPhysicsTests, Actual100PixelSnappingAndAntiDeadlockMagneticSnap) {
    // Audit #12: 100% +/- 0.1% orthogonal render origin must snap to integer pixels.
    const PointF snapped = ComputeSnappedRenderOrigin(
        101.0f, 101.0f, 1.0005f, 800.0f, 600.0f, 0.3f, -0.4f, true);
    EXPECT_FLOAT_EQ(snapped.x, std::round(snapped.x));
    EXPECT_FLOAT_EQ(snapped.y, std::round(snapped.y));

    // Magnetic snap triggers when crossing or approaching within 2.5% of 100%.
    bool snapped_100 = false;
    const float s1 = ComputeNextZoomScale(0.95f, 1.07f, 0.1f, 50.0f, true, &snapped_100);
    EXPECT_TRUE(snapped_100);
    EXPECT_FLOAT_EQ(s1, 1.0f);

    // Anti-deadlock: already within +/- 0.1% of 100% must step away cleanly instead of snapping back.
    snapped_100 = false;
    const float s2 = ComputeNextZoomScale(1.0f, 1.02f, 0.1f, 50.0f, true, &snapped_100);
    EXPECT_FALSE(snapped_100);
    EXPECT_NEAR(s2, 1.02f, 1e-5f);
}

TEST(ViewportPhysicsTests, ExifAndVisualFlipAxisSwap) {
    // Audit #15: visual H/V flip operates in screen space; at 90/270 deg rotation,
    // visual H flip maps to physical V flip and vice versa.
    TransformState st{};
    st.exif_orientation = 6; // 90 deg CW
    st.auto_rotate = true;

    const SizeU dim_exif6 = ComputeVisualDimensions(4000, 3000, st);
    EXPECT_EQ(dim_exif6.width, 3000u);
    EXPECT_EQ(dim_exif6.height, 4000u);

    const VisualTransform t0 = ComputeVisualTransform(st);
    EXPECT_TRUE(t0.swaps_axes);

    // Apply visual horizontal flip while rotated 90 deg CW.
    ApplyVisualFlipH(st);
    const VisualTransform t1 = ComputeVisualTransform(st);
    EXPECT_EQ(t1.m01, -t0.m01);
    // Applying visual H flip again must cancel back to t0.
    ApplyVisualFlipH(st);
    const VisualTransform t2 = ComputeVisualTransform(st);
    EXPECT_EQ(t2.m00, t0.m00);
    EXPECT_EQ(t2.m01, t0.m01);
    EXPECT_EQ(t2.m10, t0.m10);
    EXPECT_EQ(t2.m11, t0.m11);

    // Pure user rotation 90 CW + visual H flip -> physical flip axes swapped vs 0 deg.
    TransformState u{};
    ApplyVisualRotateCW(u, 1);
    ApplyVisualFlipH(u);
    const VisualTransform ut = ComputeVisualTransform(u);
    EXPECT_TRUE(ut.swaps_axes);
    // Test vector (1, 0): 90 CW -> (0, 1), then visual H flip negates X -> (0, 1).
    // Test vector (0, 1): 90 CW -> (-1, 0), then visual H flip negates X -> (1, 0).
    EXPECT_EQ(ut.m00 * 1 + ut.m01 * 0, 0);
    EXPECT_EQ(ut.m10 * 1 + ut.m11 * 0, 1);
    EXPECT_EQ(ut.m00 * 0 + ut.m01 * 1, 1);
    EXPECT_EQ(ut.m10 * 0 + ut.m11 * 1, 0);

    // Turning off auto_rotate forces EXIF orientation 1.
    st.auto_rotate = false;
    const SizeU dim_raw = ComputeVisualDimensions(4000, 3000, st);
    EXPECT_EQ(dim_raw.width, 4000u);
    EXPECT_EQ(dim_raw.height, 3000u);
}

TEST(ViewportPhysicsTests, SmoothZoomPreemptionAndRtsPowerLawPan) {
    // Audit #14: viewport size jump > 0.5px or <= 16px aborts smooth zoom immediately.
    ViewState st{};
    st.scale = 1.0f;
    BeginSmoothZoom(st, 2.0f, 50.0f, -30.0f, 800.0f, 600.0f);
    ASSERT_TRUE(st.smooth.active);

    EXPECT_TRUE(StepSmoothZoom(st, 0.016f, 800.0f, 600.0f));
    EXPECT_GT(st.scale, 1.0f);
    EXPECT_LT(st.scale, 2.0f);

    // External viewport resize > 0.5px aborts animation and snaps to logical state.
    EXPECT_FALSE(StepSmoothZoom(st, 0.016f, 805.0f, 600.0f));
    EXPECT_FALSE(st.smooth.active);

    // <= 16px transient viewport also aborts immediately.
    BeginSmoothZoom(st, 3.0f, 0.0f, 0.0f, 800.0f, 600.0f);
    EXPECT_FALSE(StepSmoothZoom(st, 0.016f, 16.0f, 16.0f));
    EXPECT_FALSE(st.smooth.active);

    // RTS power-law auto-pan: inside 12 DIP deadzone -> 0 velocity.
    const PointF v_dead = ComputeRtsPanVelocity({100.0f, 100.0f}, {111.5f, 88.5f});
    EXPECT_FLOAT_EQ(v_dead.x, 0.0f);
    EXPECT_FLOAT_EQ(v_dead.y, 0.0f);

    // Outside deadzone: 0.055 * (eff ^ 2.1), capped at 12000 DIP/s.
    const PointF v_mid = ComputeRtsPanVelocity({0.0f, 0.0f}, {112.0f, 0.0f});
    EXPECT_NEAR(v_mid.x, 0.055f * std::pow(100.0f, 2.1f), 1.0f);
    const PointF v_cap = ComputeRtsPanVelocity({0.0f, 0.0f}, {10000.0f, -10000.0f});
    EXPECT_FLOAT_EQ(v_cap.x, 12000.0f);
    EXPECT_FLOAT_EQ(v_cap.y, -12000.0f);
}

} // namespace
