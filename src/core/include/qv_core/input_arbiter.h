#pragma once
#include <cstdint>
#include <memory>

namespace qv::core {

enum class MouseButton : uint8_t { None, Left, Middle, Right, X1, X2 };

enum ModKeyFlags : uint8_t {
    MOD_NONE  = 0,
    MOD_CTRL  = 1u << 0,
    MOD_SHIFT = 1u << 1,
    MOD_ALT   = 1u << 2,
    MOD_WIN   = 1u << 3
};

enum class InputEventType : uint8_t {
    KeyDown, KeyUp, CharInput,
    MouseDown, MouseUp, MouseDblClick, MouseMove, MouseLeave, MouseWheel, MouseHWheel,
    ImeStart, ImeEnd,
    FocusLost, CaptureLost, OverlayClosed, TimerTick
};

struct InputEvent {
    InputEventType type = InputEventType::TimerTick;
    uint64_t       timestamp_ms = 0;
    uint32_t       vk_code = 0;
    uint32_t       utf32_char = 0;
    MouseButton    button = MouseButton::None;
    uint8_t        mods = MOD_NONE;
    float          x_dip = 0.0f;
    float          y_dip = 0.0f;
    float          viewport_w_dip = 1280.0f;
    float          viewport_h_dip = 800.0f;
    float          wheel_delta = 0.0f;
    bool           is_auto_repeat = false;
    bool           window_was_active = true;
    bool           hit_ui_control = false;
    bool           ime_composing = false;
    bool           text_input_focused = false;
};

enum class InputOutcome : uint8_t {
    Ignored,
    ConsumedOnly,
    ExecuteCommand,
    BeginWindowDrag,
    BeginCanvasPan,
    UpdateCanvasPan,
    EndCanvasPan,
    BeginRightDragZoom,
    UpdateRightDragZoom,
    BeginCropDrag,
    UpdateGestureWheel,
    CommitGestureWheel,
    ShowContextMenu,
    EnterLoupe,
    ExitLoupe
};

struct InputResult {
    InputOutcome outcome = InputOutcome::Ignored;
    uint32_t     command_id = 0;
    float        delta_x_dip = 0.0f;
    float        delta_y_dip = 0.0f;
    float        zoom_factor = 1.0f;
    int32_t      gesture_sector = -1; // -1 = center cancel deadzone
    float        gesture_visual_center_x = 0.0f;
    float        gesture_visual_center_y = 0.0f;
    float        click_x_dip = 0.0f;
    float        click_viewport_w_dip = 0.0f;
    bool         warp_active = false;
    bool         warp_exited = false;
    bool         suppress_system_beep = false;
    uint32_t     arm_timer_ms = 0;
};

struct InputArbiterConfig {
    bool     enable_double_click_toggle = true;
    bool     enable_gesture_wheel = true;
    uint32_t double_click_delay_ms = 220;
    uint32_t sys_dblclick_ms = 500;
    uint32_t overlay_guard_ms = 350;
    uint32_t warp_threshold_ms = 45;
    uint32_t warp_exit_threshold_ms = 100;
    uint32_t warp_hysteresis_frames = 3;
    float    drag_threshold_dip = 4.0f;
    float    right_menu_deadzone_dip = 6.0f;
    float    gesture_cancel_radius_dip = 24.0f;
    float    gesture_wheel_radius_dip = 96.0f;
    uint32_t gesture_sector_count = 8; // 4 or 8
    uint32_t cmd_single_click_left = 1001;
    uint32_t cmd_double_click_left = 1002;
    uint32_t cmd_nav_next = 1003;
    uint32_t cmd_nav_prev = 1004;
};

class InputArbiter {
public:
    virtual ~InputArbiter() = default;
    virtual void SetConfig(const InputArbiterConfig& cfg) noexcept = 0;
    virtual InputResult Process(const InputEvent& ev, uint32_t active_when_mask) noexcept = 0;
    virtual void ResetCaptureState() noexcept = 0;
    virtual void NotifyOverlayClosed(uint64_t timestamp_ms) noexcept = 0;
    virtual bool IsWarpModeActive() const noexcept = 0;
};

std::unique_ptr<InputArbiter> CreateInputArbiter(const InputArbiterConfig& cfg = {});

} // namespace qv::core
