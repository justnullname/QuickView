#include "qv_core/input_arbiter.h"
#include "qv_core/command_bus.h"
#include <algorithm>
#include <cmath>

namespace qv::core {

namespace {

constexpr uint32_t kVkReturn = 0x0Du;
constexpr uint32_t kVkEscape = 0x1Bu;
constexpr uint32_t kVkMenu   = 0x12u; // Alt
constexpr uint32_t kVkLeft   = 0x25u;
constexpr uint32_t kVkRight  = 0x27u;
constexpr float    kPi       = 3.14159265358979323846f;

class InputArbiterImpl final : public InputArbiter {
public:
    explicit InputArbiterImpl(const InputArbiterConfig& cfg) noexcept : cfg_(cfg) {}

    void SetConfig(const InputArbiterConfig& cfg) noexcept override {
        cfg_ = cfg;
    }

    void ResetCaptureState() noexcept override {
        left_down_ = false;
        left_dragging_ = false;
        right_down_ = false;
        gesture_active_ = false;
        right_zoom_active_ = false;
        pending_single_click_ = false;
        suppress_next_left_up_ = false;
        warp_active_ = false;
        ime_composing_ = false;
    }

    void NotifyOverlayClosed(uint64_t timestamp_ms) noexcept override {
        overlay_closed_ts_ms_ = timestamp_ms;
        pending_single_click_ = false;
    }

    bool IsWarpModeActive() const noexcept override {
        return warp_active_;
    }

    InputResult Process(const InputEvent& ev, uint32_t active_when_mask) noexcept override {
        switch (ev.type) {
            case InputEventType::ImeStart:
                ime_composing_ = true;
                return InputResult{InputOutcome::ConsumedOnly};

            case InputEventType::ImeEnd:
                ime_composing_ = false;
                return InputResult{InputOutcome::ConsumedOnly};

            case InputEventType::FocusLost:
            case InputEventType::CaptureLost:
                ResetCaptureState();
                return InputResult{InputOutcome::ConsumedOnly};

            case InputEventType::OverlayClosed:
                NotifyOverlayClosed(ev.timestamp_ms);
                return InputResult{InputOutcome::ConsumedOnly};

            case InputEventType::TimerTick:
                return HandleTimerTick(ev);

            case InputEventType::KeyDown:
                return HandleKeyDown(ev, active_when_mask);

            case InputEventType::KeyUp:
                return HandleKeyUp(ev);

            case InputEventType::MouseDown:
                return HandleMouseDown(ev, active_when_mask);

            case InputEventType::MouseMove:
                return HandleMouseMove(ev);

            case InputEventType::MouseUp:
                return HandleMouseUp(ev);

            case InputEventType::MouseDblClick:
                return HandleMouseDblClick(ev);

            default:
                return {};
        }
    }

private:
    bool IsInsideOverlayGuard(uint64_t now_ms) const noexcept {
        if (overlay_closed_ts_ms_ == 0) return false;
        return now_ms >= overlay_closed_ts_ms_ &&
               (now_ms - overlay_closed_ts_ms_) < cfg_.overlay_guard_ms;
    }

    InputResult HandleTimerTick(const InputEvent& ev) noexcept {
        if (pending_single_click_ && ev.timestamp_ms >= pending_single_click_due_ms_) {
            pending_single_click_ = false;
            InputResult res{};
            res.outcome = InputOutcome::ExecuteCommand;
            res.command_id = cfg_.cmd_single_click_left;
            return res;
        }
        return {};
    }

    InputResult HandleKeyDown(const InputEvent& ev, uint32_t active_when_mask) noexcept {
        InputResult res{};

        // Contract 03#8: Suppress Windows system menu beep when Alt is pressed/combined.
        if (ev.vk_code == kVkMenu || (ev.mods & MOD_ALT) != 0) {
            res.suppress_system_beep = true;
        }

        // Contract 03#7: IME composing state locks Enter / Esc / 1..9 so UI never steals them.
        if (ev.ime_composing || ime_composing_) {
            res.outcome = InputOutcome::ConsumedOnly;
            return res;
        }

        if (ev.text_input_focused) {
            if (ev.vk_code == kVkReturn || ev.vk_code == kVkEscape) {
                res.outcome = InputOutcome::ConsumedOnly;
                return res;
            }
            return res;
        }

        // Contract 03#9: 45ms Warp rapid-flip mode on Left/Right navigation keys.
        if (ev.vk_code == kVkRight || ev.vk_code == kVkLeft) {
            if ((active_when_mask & WHEN_HAS_IMAGE) == 0) {
                return res;
            }
            const bool rapid = ev.is_auto_repeat ||
                               (last_nav_key_ts_ms_ != 0 &&
                                ev.timestamp_ms >= last_nav_key_ts_ms_ &&
                                (ev.timestamp_ms - last_nav_key_ts_ms_) <= cfg_.warp_threshold_ms);
            warp_active_ = rapid;
            last_nav_key_ts_ms_ = ev.timestamp_ms;

            res.outcome = InputOutcome::ExecuteCommand;
            res.command_id = (ev.vk_code == kVkRight) ? cfg_.cmd_nav_next : cfg_.cmd_nav_prev;
            res.warp_active = warp_active_;
            return res;
        }

        if (ev.vk_code == kVkMenu) {
            res.outcome = InputOutcome::ConsumedOnly;
            return res;
        }

        return res;
    }

    InputResult HandleKeyUp(const InputEvent& ev) noexcept {
        InputResult res{};
        if (ev.vk_code == kVkMenu) {
            res.suppress_system_beep = true;
            res.outcome = InputOutcome::ConsumedOnly;
            return res;
        }
        if (ev.vk_code == kVkLeft || ev.vk_code == kVkRight) {
            warp_active_ = false;
        }
        return res;
    }

    InputResult HandleMouseDown(const InputEvent& ev, uint32_t active_when_mask) noexcept {
        // Contract 03#2: First click on an inactive window only activates; never flips or clicks through.
        if (!ev.window_was_active) {
            suppress_next_left_up_ = (ev.button == MouseButton::Left);
            return InputResult{InputOutcome::ConsumedOnly};
        }

        // Contract 03#1: 350ms post-overlay-close guard prevents canvas click-through.
        if (!ev.hit_ui_control && IsInsideOverlayGuard(ev.timestamp_ms)) {
            suppress_next_left_up_ = (ev.button == MouseButton::Left);
            return InputResult{InputOutcome::ConsumedOnly};
        }

        if (ev.hit_ui_control) {
            return InputResult{InputOutcome::Ignored};
        }

        if (ev.button == MouseButton::Left) {
            left_down_ = true;
            left_dragging_ = false;
            suppress_next_left_up_ = false;
            down_x_ = ev.x_dip;
            down_y_ = ev.y_dip;
            last_x_ = ev.x_dip;
            last_y_ = ev.y_dip;
            if ((active_when_mask & WHEN_IS_CROP_MODE) != 0) {
                return InputResult{InputOutcome::BeginCropDrag};
            }
            return InputResult{InputOutcome::ConsumedOnly};
        }

        if (ev.button == MouseButton::Right) {
            right_down_ = true;
            gesture_active_ = false;
            right_zoom_active_ = false;
            down_x_ = ev.x_dip;
            down_y_ = ev.y_dip;
            last_x_ = ev.x_dip;
            last_y_ = ev.y_dip;
            // Contract 03#5: Clamp visual center inside viewport, keep true down_x_/down_y_ for angle!
            const float margin = cfg_.gesture_wheel_radius_dip + 8.0f;
            const float max_x = std::max(margin, ev.viewport_w_dip - margin);
            const float max_y = std::max(margin, ev.viewport_h_dip - margin);
            visual_center_x_ = std::clamp(ev.x_dip, margin, max_x);
            visual_center_y_ = std::clamp(ev.y_dip, margin, max_y);
            return InputResult{InputOutcome::ConsumedOnly};
        }

        return {};
    }

    InputResult HandleMouseMove(const InputEvent& ev) noexcept {
        InputResult res{};
        const float dx_total = ev.x_dip - down_x_;
        const float dy_total = ev.y_dip - down_y_;
        const float dist = std::hypot(dx_total, dy_total);

        if (left_down_) {
            if (!left_dragging_ && dist >= cfg_.drag_threshold_dip) {
                left_dragging_ = true;
                pending_single_click_ = false;
                res.outcome = InputOutcome::BeginCanvasPan;
                res.delta_x_dip = ev.x_dip - last_x_;
                res.delta_y_dip = ev.y_dip - last_y_;
                last_x_ = ev.x_dip;
                last_y_ = ev.y_dip;
                return res;
            }
            if (left_dragging_) {
                res.outcome = InputOutcome::UpdateCanvasPan;
                res.delta_x_dip = ev.x_dip - last_x_;
                res.delta_y_dip = ev.y_dip - last_y_;
                last_x_ = ev.x_dip;
                last_y_ = ev.y_dip;
                return res;
            }
            return {};
        }

        if (right_down_) {
            // Contract 03#4: 6 DIP deadzone before leaving context-menu zone.
            if (!gesture_active_ && !right_zoom_active_ && dist >= cfg_.right_menu_deadzone_dip) {
                if (cfg_.enable_gesture_wheel) {
                    gesture_active_ = true;
                } else {
                    right_zoom_active_ = true;
                    res.outcome = InputOutcome::BeginRightDragZoom;
                    last_x_ = ev.x_dip;
                    last_y_ = ev.y_dip;
                    return res;
                }
            }

            if (gesture_active_) {
                res.outcome = InputOutcome::UpdateGestureWheel;
                res.gesture_visual_center_x = visual_center_x_;
                res.gesture_visual_center_y = visual_center_y_;
                // Contract 03#5: Compute sector angle from TRUE press origin (down_x_, down_y_),
                // never from clamped visual center so edge clicks never invert direction.
                res.gesture_sector = ComputeGestureSector(dx_total, dy_total, dist);
                last_x_ = ev.x_dip;
                last_y_ = ev.y_dip;
                return res;
            }

            if (right_zoom_active_) {
                res.outcome = InputOutcome::UpdateRightDragZoom;
                const float dy_step = last_y_ - ev.y_dip;
                res.zoom_factor = std::exp(dy_step * 0.005f);
                last_x_ = ev.x_dip;
                last_y_ = ev.y_dip;
                return res;
            }
        }
        return {};
    }

    InputResult HandleMouseUp(const InputEvent& ev) noexcept {
        InputResult res{};
        if (ev.button == MouseButton::Left) {
            const bool was_dragging = left_dragging_;
            const bool was_down = left_down_;
            left_down_ = false;
            left_dragging_ = false;

            if (suppress_next_left_up_) {
                suppress_next_left_up_ = false;
                return InputResult{InputOutcome::ConsumedOnly};
            }
            if (!was_down) {
                return {};
            }
            if (was_dragging) {
                res.outcome = InputOutcome::EndCanvasPan;
                return res;
            }
            // Contract 03#3: Dual-track 0ms / 220ms single-vs-double-click arbitration.
            if (!cfg_.enable_double_click_toggle) {
                res.outcome = InputOutcome::ExecuteCommand;
                res.command_id = cfg_.cmd_single_click_left;
                return res;
            }
            pending_single_click_ = true;
            pending_single_click_due_ms_ = ev.timestamp_ms + cfg_.double_click_delay_ms;
            res.outcome = InputOutcome::ConsumedOnly;
            res.arm_timer_ms = cfg_.double_click_delay_ms;
            return res;
        }

        if (ev.button == MouseButton::Right && right_down_) {
            const bool was_gesture = gesture_active_;
            const bool was_zoom = right_zoom_active_;
            right_down_ = false;
            gesture_active_ = false;
            right_zoom_active_ = false;

            if (was_gesture) {
                const float dx_total = ev.x_dip - down_x_;
                const float dy_total = ev.y_dip - down_y_;
                const float dist = std::hypot(dx_total, dy_total);
                res.outcome = InputOutcome::CommitGestureWheel;
                res.gesture_sector = ComputeGestureSector(dx_total, dy_total, dist);
                return res;
            }
            if (was_zoom) {
                res.outcome = InputOutcome::ConsumedOnly;
                return res;
            }
            // Released inside 6 DIP deadzone -> open context menu.
            res.outcome = InputOutcome::ShowContextMenu;
            return res;
        }

        return {};
    }

    InputResult HandleMouseDblClick(const InputEvent& ev) noexcept {
        if (ev.button != MouseButton::Left || ev.hit_ui_control) {
            return {};
        }
        if (!ev.window_was_active || IsInsideOverlayGuard(ev.timestamp_ms)) {
            suppress_next_left_up_ = true;
            return InputResult{InputOutcome::ConsumedOnly};
        }
        if (!cfg_.enable_double_click_toggle) {
            // In 0ms single-click mode, a second click is just another immediate single click.
            suppress_next_left_up_ = true;
            InputResult res{};
            res.outcome = InputOutcome::ExecuteCommand;
            res.command_id = cfg_.cmd_single_click_left;
            return res;
        }
        // Contract 03#3: Late double-click after single-click timer already fired is suppressed
        // instead of double-triggering both single and double actions.
        if (!pending_single_click_) {
            suppress_next_left_up_ = true;
            return InputResult{InputOutcome::ConsumedOnly};
        }
        pending_single_click_ = false;
        suppress_next_left_up_ = true;
        InputResult res{};
        res.outcome = InputOutcome::ExecuteCommand;
        res.command_id = cfg_.cmd_double_click_left;
        return res;
    }

    int32_t ComputeGestureSector(float dx, float dy, float dist) const noexcept {
        if (dist < cfg_.gesture_cancel_radius_dip) {
            return -1;
        }
        const uint32_t count = (cfg_.gesture_sector_count == 4) ? 4u : 8u;
        float angle = std::atan2(dy, dx); // [-pi, pi], 0 = East (+X)
        if (angle < 0.0f) {
            angle += 2.0f * kPi;
        }
        const float sector_arc = (2.0f * kPi) / static_cast<float>(count);
        const float shifted = angle + sector_arc * 0.5f;
        const uint32_t idx = static_cast<uint32_t>(std::floor(shifted / sector_arc)) % count;
        return static_cast<int32_t>(idx);
    }

    InputArbiterConfig cfg_{};
    bool               left_down_ = false;
    bool               left_dragging_ = false;
    bool               right_down_ = false;
    bool               gesture_active_ = false;
    bool               right_zoom_active_ = false;
    bool               pending_single_click_ = false;
    bool               suppress_next_left_up_ = false;
    bool               warp_active_ = false;
    bool               ime_composing_ = false;
    uint64_t           pending_single_click_due_ms_ = 0;
    uint64_t           overlay_closed_ts_ms_ = 0;
    uint64_t           last_nav_key_ts_ms_ = 0;
    float              down_x_ = 0.0f;
    float              down_y_ = 0.0f;
    float              last_x_ = 0.0f;
    float              last_y_ = 0.0f;
    float              visual_center_x_ = 0.0f;
    float              visual_center_y_ = 0.0f;
};

} // namespace

std::unique_ptr<InputArbiter> CreateInputArbiter(const InputArbiterConfig& cfg) {
    return std::make_unique<InputArbiterImpl>(cfg);
}

} // namespace qv::core
