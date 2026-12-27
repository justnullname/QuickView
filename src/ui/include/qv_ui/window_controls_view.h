#pragma once
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/ui_layout.h"
#include "qv_ui/ui_tokens.h"
#include <cstdint>

namespace qv::ui {

enum class WindowControlButton : uint8_t {
    None = 0,
    Pin = 1,
    Minimize = 2,
    MaximizeRestore = 3,
    Close = 4
};

struct WindowControlsAction {
    bool                consumed = false;
    bool                needs_redraw = false;
    WindowControlButton action = WindowControlButton::None;
};

// Floating right-top ClearCapsule window controls pill aligned with v6 blueprint:
// - 4 buttons left-to-right: Pin, Minimize, Maximize/Restore, Close (28x28dp each)
// - Outer capsule: 116x32dp (2dp pad), corner radius 16dp, anchored (vp_w - 120dp, 4dp)
//   so total footprint stays strictly inside InfoPanel::kWindowControlsAvoidDp (138dp).
// - Zero-cost when auto-hidden (opacity == 0 -> IsVisible() == false, 0 GPU primitives).
class WindowControlsView {
public:
    static constexpr float    kBtnSizeDp = 28.0f;
    static constexpr float    kCapsulePadDp = 2.0f;
    static constexpr float    kEdgeMarginDp = 4.0f;
    static constexpr float    kCapsuleWidthDp = kBtnSizeDp * 4.0f + kCapsulePadDp * 2.0f;
    static constexpr float    kCapsuleHeightDp = kBtnSizeDp + kCapsulePadDp * 2.0f;
    static constexpr float    kHotzoneWidthDp = 180.0f;
    static constexpr float    kHotzoneHeightDp = 56.0f;
    static constexpr float    kFadeInMs = 150.0f;
    static constexpr float    kFadeOutMs = 180.0f;
    static constexpr uint64_t kDwellBeforeHideMs = 600u;

    static Rect ComputeCapsuleRect(float vp_w_px, float dpi_scale) noexcept;
    static Rect ComputeButtonRect(WindowControlButton btn, float vp_w_px, float dpi_scale) noexcept;
    static Rect ComputeHotzoneRect(float vp_w_px, float dpi_scale) noexcept;

    void SetAutoHide(bool auto_hide) noexcept;
    bool IsAutoHide() const noexcept { return auto_hide_; }

    void ForceShowNow() noexcept;
    void ForceHide() noexcept;

    bool IsVisible() const noexcept { return opacity_ > 0.005f && !hidden_by_overlay_ && !hidden_by_width_; }
    bool NeedsAnimTick() const noexcept { return animating_; }
    float Opacity() const noexcept { return opacity_; }
    WindowControlButton HoveredButton() const noexcept { return hovered_btn_; }
    WindowControlButton PressedButton() const noexcept { return pressed_btn_; }

    // Steps hover reveal / dwell / fade animation. Returns true while another tick is needed.
    bool Update(uint64_t now_ms, float vp_w_px, float dpi_scale,
                bool hidden_by_overlay, bool anim_enabled) noexcept;

    WindowControlsAction OnPointerMove(float x_px, float y_px, uint64_t now_ms,
                                       float vp_w_px, float dpi_scale,
                                       bool hidden_by_overlay, bool anim_enabled) noexcept;
    WindowControlsAction OnPointerDown(float x_px, float y_px, uint64_t now_ms,
                                       float vp_w_px, float dpi_scale,
                                       bool hidden_by_overlay) noexcept;
    WindowControlsAction OnPointerUp(float x_px, float y_px, uint64_t now_ms,
                                     float vp_w_px, float dpi_scale,
                                     bool hidden_by_overlay) noexcept;
    void OnPointerLeave(uint64_t now_ms) noexcept;

    WindowControlButton HitTestButton(float x_px, float y_px, float vp_w_px, float dpi_scale) const noexcept;

    void Emit(qv::rhi::ISdfUiBatcher& batcher,
              const UiTokens& tokens,
              float vp_w_px,
              float vp_h_px,
              bool always_on_top,
              bool is_maximized_or_fullscreen,
              bool hidden_by_overlay) const noexcept;

private:
    bool                auto_hide_ = true;
    bool                hidden_by_overlay_ = false;
    bool                hidden_by_width_ = false;
    bool                pointer_in_hotzone_ = false;
    bool                animating_ = false;
    float               opacity_ = 0.0f;
    uint64_t            leave_ms_ = 0u;
    uint64_t            last_tick_ms_ = 0u;
    WindowControlButton hovered_btn_ = WindowControlButton::None;
    WindowControlButton pressed_btn_ = WindowControlButton::None;
    float               lens_cx_ = 0.0f;
    float               lens_vx_ = 0.0f;
    float               lens_alpha_ = 0.0f;
    bool                lens_init_ = false;
    float               ripple_t_ = 1.0f;
    float               ripple_cx_ = 0.0f;
    float               ripple_cy_ = 0.0f;
};

} // namespace qv::ui
