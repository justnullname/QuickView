#include "viewer_input_router.h"
#include "qv_core/mouse_gesture_table.h"
#include "viewer_media_bridge.h"
#include "viewer_modal_bridge.h"
#include "viewer_plugin_bridge.h"
#include "viewer_session.h"
#include "viewer_titan_bridge.h"
#include "viewer_toolbar_commands.h"
#include "viewer_ui_bridge.h"
#include <windows.h>
#undef MOD_ALT
#undef MOD_CONTROL
#undef MOD_SHIFT
#undef MOD_WIN
#undef IsMinimized
#undef IsMaximized
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace qv::app {

namespace {

constexpr uint32_t kCmdSmartZoom = 1002u;
constexpr uint32_t kCmdExit = 2016u;
constexpr float kAuxDragThresholdDip = 4.0f;

uint8_t ButtonHoldBit(qv::core::MouseButton btn) noexcept {
    switch (btn) {
        case qv::core::MouseButton::Left:   return qv::core::MouseModMask::kHoldLeft;
        case qv::core::MouseButton::Right:  return qv::core::MouseModMask::kHoldRight;
        case qv::core::MouseButton::Middle: return qv::core::MouseModMask::kHoldMiddle;
        case qv::core::MouseButton::X1:     return qv::core::MouseModMask::kHoldX1;
        case qv::core::MouseButton::X2:     return qv::core::MouseModMask::kHoldX2;
        default:                            return 0u;
    }
}

} // namespace

void ViewerInputRouter::StartWindowDrag(ViewerSession& session) noexcept {
    if (!session.window_ || session.window_->IsFullscreen() || session.window_->IsMaximized()) return;
    POINT pt{};
    ::GetCursorPos(&pt);
    session.win_drag_start_cursor_[0] = pt.x;
    session.win_drag_start_cursor_[1] = pt.y;
    int32_t wrect[4]{};
    session.window_->GetWindowRectPx(wrect);
    session.win_drag_start_pos_[0] = wrect[0];
    session.win_drag_start_pos_[1] = wrect[1];
    session.dragging_window_ = true;
}

bool ViewerInputRouter::IsImageOverflowing(const ViewerSession& session) noexcept {
    if (session.img_logical_w_ == 0u || session.img_logical_h_ == 0u) return false;
    const auto vis = qv::core::ComputeVisualDimensions(
        session.img_logical_w_, session.img_logical_h_, session.view_.transform);
    return (static_cast<float>(vis.width) * session.view_.scale > static_cast<float>(session.client_w_) + 1.0f) ||
           (static_cast<float>(vis.height) * session.view_.scale > static_cast<float>(session.client_h_) + 1.0f);
}

void ViewerInputRouter::ApplyCanvasPanDelta(ViewerSession& session, float dx_dip, float dy_dip, float raw_dpi) noexcept {
    if (!session.window_) return;
    const auto vis = qv::core::ComputeVisualDimensions(
        session.img_logical_w_, session.img_logical_h_, session.view_.transform);
    const auto clamped = qv::core::ClampPan(
        static_cast<float>(vis.width), static_cast<float>(vis.height),
        session.view_.scale, static_cast<float>(session.client_w_), static_cast<float>(session.client_h_),
        session.view_.pan_x + dx_dip * raw_dpi, session.view_.pan_y + dy_dip * raw_dpi, false);
    session.view_.pan_x = clamped.x;
    session.view_.pan_y = clamped.y;
    session.svg_roi_valid_ = false;
    session.RenderCanvasGpu(false);
    if (session.titan_bridge_ && session.titan_bridge_->IsActive()) {
        session.window_->SetTimerMs(ViewerSession::kTimerTitanDebounce, ViewerTitanBridge::kTitanDebounceMs);
    }
    if (session.media_bridge_) {
        session.window_->SetTimerMs(ViewerSession::kTimerSvgRoi, ViewerMediaBridge::kSvgRoiDebounceMs);
    }
}

uint8_t ViewerInputRouter::BuildHeldModMask(uint8_t key_mods, uint8_t exclude_hold_bit) const noexcept {
    uint8_t mask = static_cast<uint8_t>(key_mods & (qv::core::MOD_CTRL | qv::core::MOD_SHIFT | qv::core::MOD_ALT));
    if (held_left_)   mask = static_cast<uint8_t>(mask | qv::core::MouseModMask::kHoldLeft);
    if (held_right_)  mask = static_cast<uint8_t>(mask | qv::core::MouseModMask::kHoldRight);
    if (held_middle_) mask = static_cast<uint8_t>(mask | qv::core::MouseModMask::kHoldMiddle);
    if (held_x1_)     mask = static_cast<uint8_t>(mask | qv::core::MouseModMask::kHoldX1);
    if (held_x2_)     mask = static_cast<uint8_t>(mask | qv::core::MouseModMask::kHoldX2);
    return static_cast<uint8_t>(mask & ~exclude_hold_bit);
}

void ViewerInputRouter::TrackMouseButtonState(const qv::core::InputEvent& ev) noexcept {
    if (ev.type == qv::core::InputEventType::MouseDown ||
        ev.type == qv::core::InputEventType::MouseDblClick) {
        switch (ev.button) {
            case qv::core::MouseButton::Left:   held_left_ = true; break;
            case qv::core::MouseButton::Right:  held_right_ = true; break;
            case qv::core::MouseButton::Middle: held_middle_ = true; break;
            case qv::core::MouseButton::X1:     held_x1_ = true; break;
            case qv::core::MouseButton::X2:     held_x2_ = true; break;
            default: break;
        }
    } else if (ev.type == qv::core::InputEventType::MouseUp) {
        switch (ev.button) {
            case qv::core::MouseButton::Left:   held_left_ = false; break;
            case qv::core::MouseButton::Right:  held_right_ = false; break;
            case qv::core::MouseButton::Middle: held_middle_ = false; break;
            case qv::core::MouseButton::X1:     held_x1_ = false; break;
            case qv::core::MouseButton::X2:     held_x2_ = false; break;
            default: break;
        }
    }
}

void ViewerInputRouter::ResetMouseGestureState() noexcept {
    held_left_ = held_right_ = held_middle_ = held_x1_ = held_x2_ = false;
    suppress_right_up_ = false;
    suppress_left_up_ = false;
    chord_fired_ = false;
    left_drag_mode_ = DragMode::None;
    right_drag_mode_ = DragMode::None;
    aux_btn_ = qv::core::MouseButton::None;
    aux_dragging_ = false;
    aux_drag_mode_ = DragMode::None;
}

ViewerInputRouter::DragMode ViewerInputRouter::ClassifyDragAction(std::string_view action,
                                                                    const ViewerSession& session) const noexcept {
    if (action == "core.mouse.window_drag") return DragMode::WindowDrag;
    if (action == "core.mouse.smart_drag") {
        return IsImageOverflowing(session) ? DragMode::Pan : DragMode::WindowDrag;
    }
    if (action == "core.mouse.pan") return DragMode::Pan;
    if (action == "core.mouse.zoom") return DragMode::Zoom;
    return DragMode::None;
}

void ViewerInputRouter::ExecuteMouseAction(ViewerSession& session,
                                           ViewerUiBridge& ui_bridge,
                                           std::string_view action_id,
                                           const qv::core::InputEvent& ev,
                                           uint64_t now_ms,
                                           const qv::core::CommandContext& cctx,
                                           bool is_xbutton) noexcept {
    if (action_id.empty() || !session.window_) return;
    if (action_id == "core.mouse.context_menu") {
        ui_bridge.OpenContextMenuAtClientDip(ev.x_dip, ev.y_dip, now_ms);
        return;
    }
    if (action_id == "core.sys.exit") {
        if (!session.cmd_bus_ || !session.cmd_bus_->Dispatch(kCmdExit, cctx)) {
            session.window_->Close();
        }
        return;
    }
    if (action_id == "core.view.smart_zoom") {
        if (session.cmd_bus_) (void)session.cmd_bus_->Dispatch(kCmdSmartZoom, cctx);
        return;
    }
    if (is_xbutton && session.services_.config_store.Config().invert_xbutton) {
        if (action_id == "core.nav.prev") action_id = "core.nav.next";
        else if (action_id == "core.nav.next") action_id = "core.nav.prev";
    }
    if (session.cmd_bus_) {
        (void)session.cmd_bus_->DispatchByKey(action_id, cctx);
    }
}

void ViewerInputRouter::HandleMouseWheelGesture(ViewerSession& session,
                                                ViewerUiBridge& ui_bridge,
                                                const qv::core::InputEvent& ev,
                                                uint64_t now_ms) noexcept {
    if (!session.window_) return;
    auto& store = session.services_.config_store;
    const auto& cfg = store.Config();
    const bool is_h = (ev.type == qv::core::InputEventType::MouseHWheel);
    const uint8_t trig = static_cast<uint8_t>(
        is_h ? qv::core::MouseTrig::HorizontalWheel : qv::core::MouseTrig::VerticalWheel);
    const uint8_t mask = BuildHeldModMask(ev.mods, 0u);
    std::string_view act = qv::core::ResolveMouseGesture(cfg.mouse_gestures, mask, trig);
    if (act.empty() && held_right_) {
        act = qv::core::ResolveMouseGesture(cfg.mouse_gestures, static_cast<uint8_t>(mask & ~qv::core::MouseModMask::kHoldRight), trig);
    } else if (!act.empty() && held_right_) {
        suppress_right_up_ = true;
    }
    if (act.empty()) return;

    const float delta = cfg.invert_wheel ? -ev.wheel_delta : ev.wheel_delta;
    if (act == "core.mouse.navigate") {
        (void)session.NavigateStep(delta > 0.0f ? -1 : +1);
    } else if (act == "core.mouse.zoom") {
        const bool compare_active = session.ui_bridge_ && session.ui_bridge_->PluginBridge() &&
                                    session.ui_bridge_->PluginBridge()->SrBridge().IsCompareActive();
        if (!is_h && !compare_active && ViewerToolbarCommands::CanAdaptWindow(session)) {
            const auto vis = qv::core::ComputeVisualDimensions(
                session.img_logical_w_, session.img_logical_h_, session.view_.transform);
            const float fit = qv::core::ComputeFitScale(
                static_cast<float>(vis.width), static_cast<float>(vis.height),
                static_cast<float>(session.client_w_), static_cast<float>(session.client_h_));
            qv::core::ViewportConstraints vc{};
            vc.viewport_w = static_cast<float>(session.client_w_);
            vc.viewport_h = static_cast<float>(session.client_h_);
            if (session.media_bridge_ &&
                ((session.media_bridge_->IsStaticSvgActive() && !session.media_bridge_->IsStaticSvgMasked()) ||
                 session.media_bridge_->IsWebViewRoiAllowed())) {
                vc.is_complex_vector = true;
            }
            float min_s = 0.05f, max_s = 50.0f;
            qv::core::ComputeZoomLimits(fit, vc, min_s, max_s);
            const float prev_scale = session.view_.scale;
            const float step = cfg.zoom_step;
            const float factor = (delta >= 0.0f)
                                     ? (1.0f + (step - 1.0f) * delta)
                                     : (1.0f / (1.0f + (step - 1.0f) * (-delta)));
            const float next_s = qv::core::ComputeNextZoomScale(prev_scale, factor, min_s, max_s, true);
            int32_t wrect[4]{};
            session.window_->GetWindowRectPx(wrect);
            const float raw_dpi = session.window_->DpiScale();
            const qv::core::PointF cursor_screen{
                static_cast<float>(wrect[0]) + ev.x_dip * raw_dpi,
                static_cast<float>(wrect[1]) + ev.y_dip * raw_dpi};
            if (ViewerToolbarCommands::ApplyWindowAdaptForViewOp(session, next_s, true, cursor_screen)) {
                if (std::fabs(session.view_.scale - prev_scale) > 0.002f) {
                    ViewerToolbarCommands::ShowZoomOsd(session, ui_bridge, now_ms);
                }
                return;
            }
        }
        const bool force = is_h || (mask != 0u);
        HandleMouseWheelZoom(session, ui_bridge, ev, now_ms, force);
    } else if (act == "core.mouse.zoom_lock_window") {
        HandleMouseWheelZoom(session, ui_bridge, ev, now_ms, true);
    } else if (act == "core.mouse.adjust_zoom_speed") {
        float next_step = cfg.zoom_step;
        store.Mutate(qv::core::kDomControls, [&](qv::core::AppConfig& c) {
            c.zoom_step = std::clamp(c.zoom_step + (delta > 0.0f ? 0.05f : -0.05f), 1.01f, 4.0f);
            next_step = c.zoom_step;
        });
        const std::string_view zlbl = qv::ui::GetString(
            ui_bridge.ActiveLanguage(), qv::ui::StringId::Settings_Label_ZoomStep);
        char obuf[64]{};
        std::snprintf(obuf, sizeof(obuf), "%.*s: %.2fx",
                      static_cast<int>(zlbl.size()), zlbl.data(), static_cast<double>(next_step));
        ui_bridge.ShowTransientOsd(obuf, now_ms, 900u);
    }
}

bool ViewerInputRouter::HandleAuxOrChordMouse(ViewerSession& session,
                                              ViewerUiBridge& ui_bridge,
                                              const qv::core::InputEvent& raw_ev,
                                              uint64_t now_ms,
                                              const qv::core::CommandContext& cctx) noexcept {
    const auto& cfg = session.services_.config_store.Config();
    const float raw_dpi = session.window_->DpiScale();
    const bool is_aux = (raw_ev.button == qv::core::MouseButton::Middle ||
                         raw_ev.button == qv::core::MouseButton::X1 ||
                         raw_ev.button == qv::core::MouseButton::X2);

    // Handle Left+Right chord and HoldRight+LeftClick before normal Left/Right arbitration.
    if (raw_ev.type == qv::core::InputEventType::MouseDown &&
        ((raw_ev.button == qv::core::MouseButton::Left && held_right_) ||
         (raw_ev.button == qv::core::MouseButton::Right && held_left_))) {
        const uint8_t lr_mask = static_cast<uint8_t>(qv::core::MouseModMask::kHoldLeft | qv::core::MouseModMask::kHoldRight);
        const std::string_view chord_act = qv::core::ResolveMouseGesture(
            cfg.mouse_gestures, BuildHeldModMask(raw_ev.mods, lr_mask),
            static_cast<uint8_t>(qv::core::MouseTrig::LeftRightChord));
        if (!chord_act.empty()) {
            chord_fired_ = true;
            suppress_right_up_ = true;
            ExecuteMouseAction(session, ui_bridge, chord_act, raw_ev, now_ms, cctx, false);
            return true;
        }
        if (raw_ev.button == qv::core::MouseButton::Left && held_right_) {
            const std::string_view lclk_act = qv::core::ResolveMouseGesture(
                cfg.mouse_gestures, BuildHeldModMask(raw_ev.mods, qv::core::MouseModMask::kHoldLeft),
                static_cast<uint8_t>(qv::core::MouseTrig::LeftClick));
            if (!lclk_act.empty()) {
                suppress_right_up_ = true;
                suppress_left_up_ = true;
                ExecuteMouseAction(session, ui_bridge, lclk_act, raw_ev, now_ms, cctx, false);
                return true;
            }
        }
    }

    // Support Ctrl/Shift/Alt + LeftClick mouse gesture bindings cleanly without disturbing normal LeftClick/Drag.
    if (suppress_left_up_ && raw_ev.type == qv::core::InputEventType::MouseUp &&
        raw_ev.button == qv::core::MouseButton::Left) {
        suppress_left_up_ = false;
        return true;
    }
    if (raw_ev.type == qv::core::InputEventType::MouseDown &&
        raw_ev.button == qv::core::MouseButton::Left && !held_right_ &&
        (raw_ev.mods & (qv::core::MOD_CTRL | qv::core::MOD_SHIFT | qv::core::MOD_ALT)) != 0u) {
        const std::string_view lclk_act = qv::core::ResolveMouseGesture(
            cfg.mouse_gestures, BuildHeldModMask(raw_ev.mods, qv::core::MouseModMask::kHoldLeft),
            static_cast<uint8_t>(qv::core::MouseTrig::LeftClick));
        if (!lclk_act.empty()) {
            suppress_left_up_ = true;
            ExecuteMouseAction(session, ui_bridge, lclk_act, raw_ev, now_ms, cctx, false);
            return true;
        }
    }

    if (raw_ev.type == qv::core::InputEventType::MouseDown && is_aux) {
        const uint8_t dtrig = static_cast<uint8_t>(
            (raw_ev.button == qv::core::MouseButton::Middle) ? qv::core::MouseTrig::MiddleDrag :
            (raw_ev.button == qv::core::MouseButton::X1) ? qv::core::MouseTrig::X1Drag : qv::core::MouseTrig::X2Drag);
        const std::string_view dact = qv::core::ResolveMouseGesture(
            cfg.mouse_gestures, BuildHeldModMask(raw_ev.mods, ButtonHoldBit(raw_ev.button)), dtrig);
        // Zero-latency click dispatch when no drag action is bound for this aux button.
        if (dact.empty()) {
            const uint8_t ctrig = static_cast<uint8_t>(
                (raw_ev.button == qv::core::MouseButton::Middle) ? qv::core::MouseTrig::MiddleClick :
                (raw_ev.button == qv::core::MouseButton::X1) ? qv::core::MouseTrig::X1Click : qv::core::MouseTrig::X2Click);
            const std::string_view cact = qv::core::ResolveMouseGesture(
                cfg.mouse_gestures, BuildHeldModMask(raw_ev.mods, ButtonHoldBit(raw_ev.button)), ctrig);
            ExecuteMouseAction(session, ui_bridge, cact, raw_ev, now_ms, cctx,
                               raw_ev.button == qv::core::MouseButton::X1 || raw_ev.button == qv::core::MouseButton::X2);
            aux_btn_ = qv::core::MouseButton::None;
            return true;
        }
        aux_btn_ = raw_ev.button;
        aux_dragging_ = false;
        aux_drag_mode_ = DragMode::None;
        aux_down_x_ = aux_last_x_ = raw_ev.x_dip;
        aux_down_y_ = aux_last_y_ = raw_ev.y_dip;
        return true;
    }

    if (raw_ev.type == qv::core::InputEventType::MouseMove && aux_btn_ != qv::core::MouseButton::None) {
        const float dist = std::hypot(raw_ev.x_dip - aux_down_x_, raw_ev.y_dip - aux_down_y_);
        if (!aux_dragging_ && dist >= kAuxDragThresholdDip) {
            aux_dragging_ = true;
            const uint8_t dtrig = static_cast<uint8_t>(
                (aux_btn_ == qv::core::MouseButton::Middle) ? qv::core::MouseTrig::MiddleDrag :
                (aux_btn_ == qv::core::MouseButton::X1) ? qv::core::MouseTrig::X1Drag : qv::core::MouseTrig::X2Drag);
            const std::string_view dact = qv::core::ResolveMouseGesture(
                cfg.mouse_gestures, BuildHeldModMask(raw_ev.mods, ButtonHoldBit(aux_btn_)), dtrig);
            aux_drag_mode_ = ClassifyDragAction(dact, session);
            if (aux_drag_mode_ == DragMode::WindowDrag) StartWindowDrag(session);
            else if (aux_drag_mode_ == DragMode::Zoom) {
                right_zoom_active_ = true;
                right_zoom_anchor_px_ = {aux_down_x_ * raw_dpi, aux_down_y_ * raw_dpi};
            }
        }
        if (aux_dragging_) {
            if (aux_drag_mode_ == DragMode::Pan) {
                ApplyCanvasPanDelta(session, raw_ev.x_dip - aux_last_x_, raw_ev.y_dip - aux_last_y_, raw_dpi);
            } else if (aux_drag_mode_ == DragMode::Zoom) {
                ApplyRightDragZoom(session, ui_bridge, std::exp((aux_last_y_ - raw_ev.y_dip) * 0.005f), now_ms);
            }
            aux_last_x_ = raw_ev.x_dip;
            aux_last_y_ = raw_ev.y_dip;
        }
        return true;
    }

    if (raw_ev.type == qv::core::InputEventType::MouseUp && aux_btn_ == raw_ev.button &&
        aux_btn_ != qv::core::MouseButton::None) {
        const auto btn = aux_btn_;
        const bool was_drag = aux_dragging_;
        const auto mode = aux_drag_mode_;
        aux_btn_ = qv::core::MouseButton::None;
        aux_dragging_ = false;
        aux_drag_mode_ = DragMode::None;
        if (was_drag) {
            if (mode == DragMode::Zoom) right_zoom_active_ = false;
            return true;
        }
        const uint8_t ctrig = static_cast<uint8_t>(
            (btn == qv::core::MouseButton::Middle) ? qv::core::MouseTrig::MiddleClick :
            (btn == qv::core::MouseButton::X1) ? qv::core::MouseTrig::X1Click : qv::core::MouseTrig::X2Click);
        const std::string_view cact = qv::core::ResolveMouseGesture(
            cfg.mouse_gestures, BuildHeldModMask(raw_ev.mods, ButtonHoldBit(btn)), ctrig);
        ExecuteMouseAction(session, ui_bridge, cact, raw_ev, now_ms, cctx,
                           btn == qv::core::MouseButton::X1 || btn == qv::core::MouseButton::X2);
        return true;
    }
    return false;
}

void ViewerInputRouter::HandleBeginPrimaryDrag(ViewerSession& session,
                                               const qv::core::InputEvent& ev,
                                               bool is_right,
                                               float raw_dpi) noexcept {
    const auto& cfg = session.services_.config_store.Config();
    const uint8_t trig = static_cast<uint8_t>(is_right ? qv::core::MouseTrig::RightDrag : qv::core::MouseTrig::LeftDrag);
    const uint8_t ex = is_right ? qv::core::MouseModMask::kHoldRight : qv::core::MouseModMask::kHoldLeft;
    const DragMode mode = ClassifyDragAction(
        qv::core::ResolveMouseGesture(cfg.mouse_gestures, BuildHeldModMask(ev.mods, ex), trig), session);
    if (is_right) right_drag_mode_ = mode;
    else left_drag_mode_ = mode;

    if (mode == DragMode::WindowDrag) {
        StartWindowDrag(session);
    } else if (mode == DragMode::Pan) {
        session.drag_last_x_dip_ = ev.x_dip;
        session.drag_last_y_dip_ = ev.y_dip;
    } else if (mode == DragMode::Zoom) {
        right_zoom_active_ = true;
        right_zoom_anchor_px_ = {ev.x_dip * raw_dpi, ev.y_dip * raw_dpi};
        last_zoom_y_dip_ = ev.y_dip;
    }
}

void ViewerInputRouter::HandleUpdatePrimaryDrag(ViewerSession& session,
                                                ViewerUiBridge& ui_bridge,
                                                const qv::core::InputEvent& ev,
                                                const qv::core::InputResult& res,
                                                bool is_right,
                                                float raw_dpi,
                                                uint64_t now_ms) noexcept {
    const DragMode mode = is_right ? right_drag_mode_ : left_drag_mode_;
    if (mode == DragMode::Pan) {
        ApplyCanvasPanDelta(session, ev.x_dip - session.drag_last_x_dip_, ev.y_dip - session.drag_last_y_dip_, raw_dpi);
        session.drag_last_x_dip_ = ev.x_dip;
        session.drag_last_y_dip_ = ev.y_dip;
    } else if (mode == DragMode::Zoom && right_zoom_active_) {
        const float factor = is_right ? res.zoom_factor : std::exp((last_zoom_y_dip_ - ev.y_dip) * 0.005f);
        last_zoom_y_dip_ = ev.y_dip;
        ApplyRightDragZoom(session, ui_bridge, factor, now_ms);
    }
}

} // namespace qv::app
