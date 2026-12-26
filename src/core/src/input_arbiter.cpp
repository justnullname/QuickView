#include "qv_core/input_arbiter.h"
#include "qv_core/command_bus.h"
#include <algorithm>
#include <cmath>

namespace qv::core {

namespace {

constexpr uint32_t kVkReturn = 0x0Du;
constexpr uint32_t kVkEscape = 0x1Bu;
constexpr uint32_t kVkSpace  = 0x20u;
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
        warp_consecutive_slow_ = 0;
        warp_frame_count_ = 0;
        last_nav_key_ts_ms_ = 0;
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

    void ExitWarp() noexcept {
        warp_active_ = false;
        warp_consecutive_slow_ = 0;
        warp_frame_count_ = 0;
    }

    bool IsInsideLateDblClickGuard(uint64_t now_ms) const noexcept {
        if (last_single_click_fired_ts_ms_ == 0) return false;
        const uint64_t guard_window = static_cast<uint64_t>(cfg_.sys_dblclick_ms) + 50u;
        return now_ms >= last_single_click_fired_ts_ms_ &&
               (now_ms - last_single_click_fired_ts_ms_) <= guard_window;
    }

    InputResult HandleTimerTick(const InputEvent& ev) noexcept {
        InputResult res{};
        if (pending_single_click_ && ev.timestamp_ms >= pending_single_click_due_ms_) {
            pending_single_click_ = false;
            last_single_click_fired_ts_ms_ = ev.timestamp_ms;
            res.outcome = InputOutcome::ExecuteCommand;
            res.command_id = cfg_.cmd_single_click_left;
            res.click_x_dip = pending_click_x_dip_;
            res.click_viewport_w_dip = pending_click_vp_w_dip_;
            return res;
        }
        if (warp_active_ && last_nav_key_ts_ms_ != 0 && ev.timestamp_ms >= last_nav_key_ts_ms_) {
            const uint64_t delta = ev.timestamp_ms - last_nav_key_ts_ms_;
            if (delta > cfg_.warp_exit_threshold_ms) {
                ExitWarp();
                res.outcome = InputOutcome::ConsumedOnly;
                res.warp_exited = true;
                return res;
            }
            res.arm_timer_ms = static_cast<uint32_t>((cfg_.warp_exit_threshold_ms + 1u) - delta);
        }
        return res;
    }

    InputResult HandleKeyDown(const InputEvent& ev, uint32_t active_when_mask) noexcept {
        InputResult res{};

        // Contract 03#8: Suppress Windows system menu beep when Alt is pressed/combined.
        if (ev.vk_code == kVkMenu || (ev.mods & MOD_ALT) != 0) {
            res.suppress_system_beep = true;
        }

        // Contract 03#7: IME composing state locks Enter / Esc / 1..9 / hotkeys so UI never steals them.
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

        // Contract 03#9: 45ms Warp rapid-flip mode on Left/Right/Space navigation keys
        // with >100ms immediate exit and 3-frame hysteresis in [45ms, 100ms].
        const bool is_nav_key =
            (ev.vk_code == kVkRight || ev.vk_code == kVkLeft || ev.vk_code == kVkSpace) &&
            (ev.mods & (MOD_CTRL | MOD_ALT)) == 0;
        if (is_nav_key) {
            if ((active_when_mask & WHEN_HAS_IMAGE) == 0 ||
                (active_when_mask & WHEN_IS_GALLERY_OPEN) != 0) {
                return res;
            }
            const bool has_prev = (last_nav_key_ts_ms_ != 0 && ev.timestamp_ms >= last_nav_key_ts_ms_);
            const uint64_t delta = has_prev ? (ev.timestamp_ms - last_nav_key_ts_ms_) : UINT64_MAX;
            last_nav_key_ts_ms_ = ev.timestamp_ms;

            if (has_prev && delta < cfg_.warp_threshold_ms) {
                warp_consecutive_slow_ = 0;
                warp_active_ = true;
                ++warp_frame_count_;
            } else if (warp_active_) {
                if (!has_prev || delta > cfg_.warp_exit_threshold_ms) {
                    ExitWarp();
                    res.warp_exited = true;
                } else {
                    ++warp_consecutive_slow_;
                    if (warp_consecutive_slow_ >= cfg_.warp_hysteresis_frames) {
                        ExitWarp();
                        res.warp_exited = true;
                    }
                }
            }

            res.outcome = InputOutcome::ExecuteCommand;
            res.command_id = (ev.vk_code == kVkLeft) ? cfg_.cmd_nav_prev : cfg_.cmd_nav_next;
            res.warp_active = warp_active_;
            if (warp_active_) {
                res.arm_timer_ms = cfg_.warp_exit_threshold_ms + 5u;
            }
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
        if (ev.vk_code == kVkLeft || ev.vk_code == kVkRight || ev.vk_code == kVkSpace) {
            if (warp_active_) {
                ExitWarp();
                res.outcome = InputOutcome::ConsumedOnly;
                res.warp_exited = true;
            }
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
                pending_single_click_ = false;
                return InputResult{InputOutcome::BeginCropDrag};
            }
            const bool cur_right_side = (ev.viewport_w_dip > 0.0f) && (ev.x_dip >= ev.viewport_w_dip * 0.5f);
            if (pending_single_click_ && cur_right_side != pending_click_right_side_) {
                pending_single_click_ = false;
                last_single_click_fired_ts_ms_ = ev.timestamp_ms;
                InputResult res{};
                res.outcome = InputOutcome::ExecuteCommand;
                res.command_id = cfg_.cmd_single_click_left;
                res.click_x_dip = pending_click_x_dip_;
                res.click_viewport_w_dip = pending_click_vp_w_dip_;
                return res;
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
                res.delta_x_dip = dx_total;
                res.delta_y_dip = dy_total;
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
                last_single_click_fired_ts_ms_ = ev.timestamp_ms;
                res.outcome = InputOutcome::ExecuteCommand;
                res.command_id = cfg_.cmd_single_click_left;
                res.click_x_dip = ev.x_dip;
                res.click_viewport_w_dip = ev.viewport_w_dip;
                return res;
            }
            pending_single_click_ = true;
            pending_single_click_due_ms_ = ev.timestamp_ms + cfg_.double_click_delay_ms;
            pending_click_x_dip_ = ev.x_dip;
            pending_click_vp_w_dip_ = ev.viewport_w_dip;
            pending_click_right_side_ = (ev.viewport_w_dip > 0.0f) && (ev.x_dip >= ev.viewport_w_dip * 0.5f);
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
            last_single_click_fired_ts_ms_ = ev.timestamp_ms;
            InputResult res{};
            res.outcome = InputOutcome::ExecuteCommand;
            res.command_id = cfg_.cmd_single_click_left;
            res.click_x_dip = ev.x_dip;
            res.click_viewport_w_dip = ev.viewport_w_dip;
            return res;
        }
        // Contract 03#3: Late double-click within sys_dblclick_ms + 50ms after single-click
        // already fired is suppressed instead of double-triggering both single and double actions.
        if (!pending_single_click_) {
            suppress_next_left_up_ = true;
            if (IsInsideLateDblClickGuard(ev.timestamp_ms)) {
                return InputResult{InputOutcome::ConsumedOnly};
            }
            InputResult res{};
            res.outcome = InputOutcome::ExecuteCommand;
            res.command_id = cfg_.cmd_double_click_left;
            return res;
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
        const uint32_t count = (cfg_.gesture_sector_count == 4u) ? 4u : 8u;
        const float sector_arc = (2.0f * kPi) / static_cast<float>(count);
        // atan2(dy, dx): Up is -pi/2, Right is 0, Down is +pi/2, Left is +/-pi.
        // Add +pi/2 so sector 0 centers on Up (-90 deg) and advances clockwise.
        float shifted = std::atan2(dy, dx) + kPi * 0.5f + sector_arc * 0.5f;
        while (shifted < 0.0f) shifted += 2.0f * kPi;
        while (shifted >= 2.0f * kPi) shifted -= 2.0f * kPi;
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
    bool               pending_click_right_side_ = false;
    bool               suppress_next_left_up_ = false;
    bool               warp_active_ = false;
    bool               ime_composing_ = false;
    uint32_t           warp_consecutive_slow_ = 0;
    uint32_t           warp_frame_count_ = 0;
    uint64_t           pending_single_click_due_ms_ = 0;
    uint64_t           last_single_click_fired_ts_ms_ = 0;
    uint64_t           overlay_closed_ts_ms_ = 0;
    uint64_t           last_nav_key_ts_ms_ = 0;
    float              pending_click_x_dip_ = 0.0f;
    float              pending_click_vp_w_dip_ = 0.0f;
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
