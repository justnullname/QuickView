#pragma once
#include "qv_core/types.h"
#include <cstdint>

namespace qv::core {

enum class FixedViewportScaleMode : uint8_t {
    Fit = 0,
    Auto = 1,
    Fill = 2,
    Actual100 = 3,
    KeepScale = 4
};

struct TransformState {
    uint8_t exif_orientation = 1; // 1..8
    uint8_t user_rot_steps = 0;   // 0..3 clockwise 90-degree steps
    bool    user_flip_h = false;  // Visual horizontal flip
    bool    user_flip_v = false;  // Visual vertical flip
    bool    auto_rotate = true;   // Apply EXIF orientation when true
};

// Canonical 2D orthogonal transform composed of EXIF + visual user ops.
// Represented as a 2x2 signed orthogonal matrix:
//   [ m00 m01 ]
//   [ m10 m11 ]
// applied to normalized centered image coordinates.
struct VisualTransform {
    int8_t  m00 = 1;
    int8_t  m01 = 0;
    int8_t  m10 = 0;
    int8_t  m11 = 1;
    uint8_t total_rot_steps = 0; // 0..3 clockwise 90-degree steps (before/after canonical flip)
    bool    swaps_axes = false;  // True when effective visual width/height swap
    bool    phys_flip_h = false; // Equivalent physical horizontal flip after rotation
    bool    phys_flip_v = false; // Equivalent physical vertical flip after rotation
};

struct ViewportConstraints {
    float    viewport_w = 800.0f;
    float    viewport_h = 600.0f;
    RectF    work_area = {0.0f, 0.0f, 1920.0f, 1040.0f};
    float    ui_scale = 1.0f;
    float    min_window_w = 200.0f;
    float    min_window_h = 150.0f;
    float    max_screen_ratio = 0.80f;
    bool     window_locked = false;
    bool     is_vector = false;
    bool     is_complex_vector = false;
    bool     is_compare_mode = false;
    float    max_vector_surface_edge = 8192.0f;
};

struct WindowAdaptResult {
    bool  should_resize = false;
    RectF window_rect{};
    float scale = 1.0f;
    float pan_x = 0.0f;
    float pan_y = 0.0f;
};

struct AnchorZoomResult {
    RectF window_rect{};
    float scale = 1.0f;
    float pan_x = 0.0f;
    float pan_y = 0.0f;
    bool  snapped_to_100 = false;
    bool  hit_work_area_edge = false;
};

struct RtsPanState {
    bool   active = false;
    PointF anchor_dip{};
    PointF cursor_dip{};
};

struct SmoothZoomState {
    bool  active = false;
    float target_scale = 1.0f;
    float target_pan_x = 0.0f;
    float target_pan_y = 0.0f;
    float last_viewport_w = 0.0f;
    float last_viewport_h = 0.0f;
};

struct ViewState {
    float           scale = 1.0f; // Absolute scale (screen px per visual image px)
    float           pan_x = 0.0f;
    float           pan_y = 0.0f;
    float           last_valid_scale = 0.0f; // For KeepScale mode (0 = none)
    TransformState  transform{};
    SmoothZoomState smooth{};
    RtsPanState     rts{};
};

// Transform math (EXIF 1..8 + visual rotation/flip mapping; audit #15).
VisualTransform ComputeVisualTransform(const TransformState& st) noexcept;
SizeU ComputeVisualDimensions(uint32_t raw_w, uint32_t raw_h, const TransformState& st) noexcept;
void ApplyVisualFlipH(TransformState& st) noexcept;
void ApplyVisualFlipV(TransformState& st) noexcept;
void ApplyVisualRotateCW(TransformState& st, int32_t delta_steps) noexcept;
bool IsTransformIdentity(const TransformState& st) noexcept;

// Scale bounds & initial viewport/window sizing (audit #9, #10).
float ComputeFitScale(float img_w, float img_h, float vp_w, float vp_h) noexcept;
float ComputeFillScale(float img_w, float img_h, float vp_w, float vp_h) noexcept;
void ComputeZoomLimits(float fit_scale, const ViewportConstraints& c,
                       float& out_min_scale, float& out_max_scale) noexcept;
float ComputeFixedViewportScale(float img_w, float img_h,
                                FixedViewportScaleMode mode,
                                float last_valid_scale,
                                const ViewportConstraints& c) noexcept;
// Computes initial/adapted window rect; returns should_resize=false for <=16px non-vector placeholders.
WindowAdaptResult ComputeAdaptedWindowRect(float img_w, float img_h,
                                           const RectF& current_window_rect,
                                           const ViewportConstraints& c) noexcept;

// Pan clamping & 100% orthogonal pixel snapping (audit #12).
PointF ClampPan(float img_w, float img_h, float scale,
                float vp_w, float vp_h, float pan_x, float pan_y,
                bool is_compare_mode = false) noexcept;
bool CanPan(float img_w, float img_h, float scale,
            float vp_w, float vp_h, bool is_compare_mode = false) noexcept;
// Returns top-left render origin snapped to integer pixels when orthogonal & 100% +/- 0.1%.
PointF ComputeSnappedRenderOrigin(float img_w, float img_h, float scale,
                                  float vp_w, float vp_h, float pan_x, float pan_y,
                                  bool is_orthogonal = true) noexcept;

// Zoom with 100% magnetic snap (anti-deadlock outside +/-0.1%) & edge-clamped anchor stability (audit #12, #13).
float ComputeNextZoomScale(float current_scale, float factor,
                           float min_scale, float max_scale,
                           bool allow_100_snap, bool* out_snapped_100 = nullptr) noexcept;
AnchorZoomResult ApplyViewportAnchorZoom(float img_w, float img_h,
                                         float vp_w, float vp_h,
                                         float current_scale, float current_pan_x, float current_pan_y,
                                         float target_scale, PointF anchor_in_vp,
                                         bool is_compare_mode = false) noexcept;
AnchorZoomResult ApplyWindowAnchorZoom(float img_w, float img_h,
                                       const RectF& current_window_rect,
                                       float current_scale, float current_pan_x, float current_pan_y,
                                       float target_scale, PointF cursor_in_screen,
                                       const ViewportConstraints& c) noexcept;

// Smooth zoom stepping & preemption cancellation (audit #14).
void BeginSmoothZoom(ViewState& state, float target_scale, float target_pan_x, float target_pan_y,
                     float vp_w, float vp_h) noexcept;
void CancelSmoothZoom(ViewState& state) noexcept;
// Returns true while animation remains active; aborts immediately on viewport jump >0.5px or <=16px.
bool StepSmoothZoom(ViewState& state, float dt_sec, float vp_w, float vp_h,
                    float half_life_sec = 0.045f) noexcept;

// RTS power-law auto-pan (12 DIP deadzone, 0.055 * eff^2.1, max 12000 DIP/s, dt <= 0.1s).
PointF ComputeRtsPanVelocity(PointF anchor_dip, PointF cursor_dip) noexcept;
PointF StepRtsAutoPan(ViewState& state, float img_w, float img_h,
                      float vp_w, float vp_h, float dt_sec,
                      bool is_compare_mode = false) noexcept;

} // namespace qv::core
