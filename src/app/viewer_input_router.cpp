#include "viewer_input_router.h"
#include "viewer_gallery_bridge.h"
#include "viewer_media_bridge.h"
#include "viewer_modal_bridge.h"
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
#include <string_view>

namespace qv::app {

namespace {

constexpr uint32_t kCmdSingleClickLeft = 1001u;
constexpr uint32_t kCmdNavNext = 1003u;
constexpr uint32_t kCmdNavPrev = 1004u;
constexpr uint32_t kCmdExit = 2016u;

std::string_view ExtractFileName(std::string_view p) noexcept {
    const size_t pos = p.find_last_of("\\/");
    return (pos == std::string_view::npos) ? p : p.substr(pos + 1);
}

} // namespace

void ViewerInputRouter::RegisterCommands(ViewerSession& session, ViewerUiBridge&) {
    if (!session.cmd_bus_) return;
    auto& bus = *session.cmd_bus_;
    cmd_ctx_ = {&session, &last_click_x_dip_, &last_click_vp_w_dip_};

    auto reg = [&](uint32_t id, std::string_view key, qv::core::CommandGroup grp,
                   uint32_t req_mask, qv::core::CommandInvokeFn fn, void* ctx,
                   qv::core::CommandBadgeFn badge_fn = nullptr) {
        qv::core::CommandDesc d{};
        d.id = id;
        d.key = key;
        d.group = grp;
        d.required_mask = req_mask;
        d.invoke = fn;
        d.query_badge = badge_fn;
        d.user_ctx = ctx;
        (void)bus.RegisterCommand(d);
    };

    reg(kCmdSingleClickLeft, "nav.split_click", qv::core::CommandGroup::Navigate,
        qv::core::WHEN_HAS_IMAGE,
        [](void* c, const qv::core::CommandContext&) {
            auto* rc = static_cast<RouterCmdCtx*>(c);
            if (!rc || !rc->session || !rc->session->window_) return false;
            const auto& cfg = rc->session->services_.config_store.Config();
            if (!cfg.edge_nav_click) return false;
            const float vw = rc->click_vp_w_dip ? *rc->click_vp_w_dip : 0.0f;
            const float cx = rc->click_x_dip ? *rc->click_x_dip : 0.0f;
            if (vw <= 0.0f) return false;
            if (cfg.click_nav_zone == 0) {
                if (cx <= vw * 0.25f) return rc->session->NavigateStep(-1);
                if (cx >= vw * 0.75f) return rc->session->NavigateStep(+1);
                return false;
            }
            return rc->session->NavigateStep((cx < vw * 0.5f) ? -1 : +1);
        },
        &cmd_ctx_);

    reg(2114u, "transform.flip_v", qv::core::CommandGroup::Transform,
        qv::core::WHEN_HAS_IMAGE,
        [](void* c, const qv::core::CommandContext&) {
            auto* s = static_cast<ViewerSession*>(c);
            qv::core::ApplyVisualFlipV(s->view_.transform);
            ViewerToolbarCommands::RedrawAfterViewMutate(*s);
            return true;
        },
        &session,
        [](void* c, uint32_t) {
            auto* s = static_cast<ViewerSession*>(c);
            return qv::core::CommandBadge{0u, false, s && s->view_.transform.user_flip_v};
        });

    reg(2115u, "view.fullscreen", qv::core::CommandGroup::View,
        qv::core::WHEN_NONE,
        [](void* c, const qv::core::CommandContext&) {
            auto* s = static_cast<ViewerSession*>(c);
            if (!s->window_) return false;
            s->window_->SetFullscreen(!s->window_->IsFullscreen());
            return true;
        },
        &session,
        [](void* c, uint32_t) {
            auto* s = static_cast<ViewerSession*>(c);
            return qv::core::CommandBadge{0u, false, s && s->window_ && s->window_->IsFullscreen()};
        });

    reg(2116u, "nav.first", qv::core::CommandGroup::Navigate,
        qv::core::WHEN_HAS_IMAGE,
        [](void* c, const qv::core::CommandContext&) {
            auto* s = static_cast<ViewerSession*>(c);
            if (!s->navigator_) return false;
            if (s->navigator_->IsSeedOnly()) {
                (void)s->navigator_->HydrateDirectory();
            }
            if (s->navigator_->Count() == 0u) return false;
            return s->JumpToIndexAndDecode(0u);
        },
        &session);

    reg(2117u, "nav.last", qv::core::CommandGroup::Navigate,
        qv::core::WHEN_HAS_IMAGE,
        [](void* c, const qv::core::CommandContext&) {
            auto* s = static_cast<ViewerSession*>(c);
            if (!s->navigator_) return false;
            if (s->navigator_->IsSeedOnly()) {
                (void)s->navigator_->HydrateDirectory();
            }
            if (s->navigator_->Count() == 0u) return false;
            return s->JumpToIndexAndDecode(s->navigator_->Count() - 1u);
        },
        &session);
}

uint32_t ViewerInputRouter::ComputeWhenMask(const ViewerSession& session,
                                            const ViewerUiBridge& ui_bridge) const noexcept {
    uint32_t mask = ViewerToolbarCommands::ComputeWhenMask(session);
    const auto& gal = ui_bridge.Root().Gallery();
    if (gal.IsFullGrid() || (gal.IsFilmstrip() && !gal.IsPinned())) {
        mask |= qv::core::WHEN_IS_GALLERY_OPEN;
    }
    return mask;
}

void ViewerInputRouter::HandleMouseWheelZoom(ViewerSession& session,
                                             ViewerUiBridge& ui_bridge,
                                             const qv::core::InputEvent& ev,
                                             uint64_t now_ms) noexcept {
    if (!session.window_) return;
    const auto& cfg = session.services_.config_store.Config();
    const float delta = cfg.invert_wheel ? -ev.wheel_delta : ev.wheel_delta;
    if (!cfg.wheel_zoom_mode && (ev.mods & qv::core::MOD_CTRL) == 0) {
        (void)session.NavigateStep(delta > 0.0f ? -1 : +1);
        return;
    }
    if (session.img_logical_w_ == 0) return;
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
    const float next_s = qv::core::ComputeNextZoomScale(session.view_.scale, factor, min_s, max_s, true);
    const float raw_dpi = session.window_->DpiScale();
    const qv::core::PointF anchor{ev.x_dip * raw_dpi, ev.y_dip * raw_dpi};
    const auto zres = qv::core::ApplyViewportAnchorZoom(
        static_cast<float>(vis.width), static_cast<float>(vis.height),
        static_cast<float>(session.client_w_), static_cast<float>(session.client_h_),
        session.view_.scale, session.view_.pan_x, session.view_.pan_y, next_s, anchor, false);
    session.view_.scale = zres.scale;
    session.view_.pan_x = zres.pan_x;
    session.view_.pan_y = zres.pan_y;
    session.svg_roi_valid_ = false;
    session.RenderCanvasGpu(false);
    if (session.titan_bridge_ && session.titan_bridge_->IsActive()) {
        session.window_->SetTimerMs(ViewerSession::kTimerTitanDebounce, ViewerTitanBridge::kTitanDebounceMs);
    }
    if (session.media_bridge_) {
        session.window_->SetTimerMs(ViewerSession::kTimerSvgRoi, ViewerMediaBridge::kSvgRoiDebounceMs);
    }
    if (std::fabs(session.view_.scale - prev_scale) > 0.002f) {
        ViewerToolbarCommands::ShowZoomOsd(session, ui_bridge, now_ms);
    }
}

void ViewerInputRouter::HandleViewerKeyDown(ViewerSession& session,
                                            ViewerUiBridge& ui_bridge,
                                            const qv::core::InputEvent& ev,
                                            const qv::core::CommandContext& cctx) noexcept {
    if (!session.window_ || !session.cmd_bus_) return;
    const bool ctrl = (ev.mods & qv::core::MOD_CTRL) != 0;
    const bool shift = (ev.mods & qv::core::MOD_SHIFT) != 0;
    const bool alt = (ev.mods & qv::core::MOD_ALT) != 0;

    if (ev.vk_code == VK_APPS || (shift && ev.vk_code == VK_F10)) {
        const float d = session.window_->DpiScale();
        ui_bridge.OpenContextMenuAtClientDip(session.client_w_ * 0.5f / d, session.client_h_ * 0.5f / d, qv::pal::SteadyClockMs());
        return;
    }
    if (ev.vk_code == VK_F12 && !ev.is_auto_repeat) {
        ui_bridge.Root().Hud().ToggleVisible();
        session.RenderCanvasGpu(false);
        return;
    }
    if (ev.vk_code == VK_ESCAPE && !ctrl && !alt) {
        if (session.window_->IsFullscreen()) {
            if (!session.services_.config_store.Config().esc_exit_in_fullscreen) {
                session.window_->SetFullscreen(false);
            } else {
                session.window_->Close();
            }
            return;
        }
        (void)session.cmd_bus_->Dispatch(kCmdExit, cctx);
        return;
    }
    const bool in_full_grid = ui_bridge.Root().Gallery().IsFullGrid();
    if (!in_full_grid && ev.vk_code == VK_HOME && !ctrl && !alt) {
        (void)session.cmd_bus_->DispatchByKey("nav.first", cctx);
        return;
    }
    if (!in_full_grid && ev.vk_code == VK_END && !ctrl && !alt) {
        (void)session.cmd_bus_->DispatchByKey("nav.last", cctx);
        return;
    }
    if (ev.is_auto_repeat) return;

    if (!ctrl && !alt) {
        switch (ev.vk_code) {
            case 'R':
                if (in_full_grid) return;
                (void)session.cmd_bus_->DispatchByKey(
                    shift ? "transform.rotate_left" : "transform.rotate_right", cctx);
                return;
            case 'H':
                if (in_full_grid) return;
                (void)session.cmd_bus_->DispatchByKey("transform.flip_h", cctx);
                return;
            case 'V':
                if (in_full_grid) return;
                (void)session.cmd_bus_->DispatchByKey("transform.flip_v", cctx);
                return;
            case 'Z':
                if (in_full_grid) return;
                (void)session.cmd_bus_->DispatchByKey("view.zoom_100", cctx);
                return;
            case 'F':
                if (in_full_grid) return;
                (void)session.cmd_bus_->DispatchByKey("view.fit", cctx);
                return;
            case VK_F11:
                (void)session.cmd_bus_->DispatchByKey("view.fullscreen", cctx);
                return;
            default:
                break;
        }
    }
    if (ctrl && !alt && !shift && ev.vk_code == 'T') {
        session.window_->SetAlwaysOnTop(!session.window_->IsAlwaysOnTop());
        return;
    }
    if (ctrl && shift && !alt && ev.vk_code == 'O') {
        session.overlay_transparent_ = !session.overlay_transparent_;
        (void)session.window_->SetBackdropStyle(session.overlay_transparent_
                                                    ? qv::pal::BackdropStyle::TransparentOverlay
                                                    : qv::pal::BackdropStyle::Opaque);
        if (session.services_.rhi) {
            session.services_.rhi->SetTransparentBackdrop(
                session.window_->NativeHandle(), session.overlay_transparent_);
        }
        session.RenderCanvasGpu(false);
    }
}

void ViewerInputRouter::NavigateWithWarp(ViewerSession& session,
                                         int32_t delta,
                                         bool warp_active) noexcept {
    if (delta == 0 || !session.window_ || !session.navigator_) return;
    if (!warp_active) {
        warp_decode_pending_ = false;
        session.window_->KillTimerId(ViewerSession::kTimerRapidFlip);
        (void)session.NavigateStep(delta);
        return;
    }
    // Warp mode: advance navigator index, cancel in-flight decode, update title immediately,
    // and suppress intermediate decodes until Warp exits.
    session.TeardownActiveMediaAndJobs();
    if (!((delta > 0) ? session.navigator_->Next() : session.navigator_->Prev())) return;
    const int64_t idx = session.navigator_->CurrentIndex();
    const auto* item = session.navigator_->CurrentItem();
    if (!item) return;
    if (session.frame_cache_) {
        session.frame_cache_->SetCurrentIndex(idx);
        (void)session.frame_cache_->EvictFarFrom(idx, 1);
    }
    if (session.services_.scheduler) {
        session.services_.scheduler->CancelLane(qv::core::JobLane::InteractiveDecode);
    }
    session.pending_coalesce_delta_ = (delta > 0) ? 1 : -1;
    session.last_nav_tick_ms_ = qv::pal::SteadyClockMs();
    const std::string_view fname = ExtractFileName(item->full_path_utf8);
    session.window_->SetTitle(fname);
    if (session.ui_bridge_) {
        char wbuf[160]{};
        std::snprintf(wbuf, sizeof(wbuf), "[%lld/%zu] %.*s",
                      static_cast<long long>(idx + 1), session.navigator_->Count(),
                      static_cast<int>(std::min<size_t>(fname.size(), 112u)), fname.data());
        session.ui_bridge_->ShowTransientOsd(wbuf, session.last_nav_tick_ms_, 800u);
    }
    warp_decode_pending_ = true;
}

void ViewerInputRouter::FlushWarpFinalDecode(ViewerSession& session) noexcept {
    if (!warp_decode_pending_ || !session.window_ || !session.navigator_) return;
    warp_decode_pending_ = false;
    session.window_->KillTimerId(ViewerSession::kTimerRapidFlip);
    const auto* item = session.navigator_->CurrentItem();
    if (!item) return;
    const bool allow_yuv = session.services_.rhi &&
                           session.services_.rhi->IsTakeoverCommitted(session.window_->NativeHandle());
    session.SubmitActiveDecode(session.navigator_->CurrentIndex(), item->full_path_utf8, allow_yuv);
}

void ViewerInputRouter::ApplyRightDragZoom(ViewerSession& session,
                                           ViewerUiBridge& ui_bridge,
                                           float zoom_factor,
                                           uint64_t now_ms) noexcept {
    if (!session.window_ || session.img_logical_w_ == 0 || zoom_factor <= 0.0f) return;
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

    const float speed = session.services_.config_store.Config().right_drag_zoom_speed;
    const float scaled_factor = std::pow(zoom_factor, speed);
    const float next_s = qv::core::ComputeNextZoomScale(
        session.view_.scale, scaled_factor, min_s, max_s, false);
    const auto zres = qv::core::ApplyViewportAnchorZoom(
        static_cast<float>(vis.width), static_cast<float>(vis.height),
        static_cast<float>(session.client_w_), static_cast<float>(session.client_h_),
        session.view_.scale, session.view_.pan_x, session.view_.pan_y,
        next_s, right_zoom_anchor_px_, false);
    session.view_.scale = zres.scale;
    session.view_.pan_x = zres.pan_x;
    session.view_.pan_y = zres.pan_y;
    session.svg_roi_valid_ = false;
    session.RenderCanvasGpu(false);
    if (session.titan_bridge_ && session.titan_bridge_->IsActive()) {
        session.window_->SetTimerMs(ViewerSession::kTimerTitanDebounce, ViewerTitanBridge::kTitanDebounceMs);
    }
    if (session.media_bridge_) {
        session.window_->SetTimerMs(ViewerSession::kTimerSvgRoi, ViewerMediaBridge::kSvgRoiDebounceMs);
    }
    ViewerToolbarCommands::ShowZoomOsd(session, ui_bridge, now_ms);
}

void ViewerInputRouter::CommitGestureSector(ViewerSession& session,
                                            int32_t sector,
                                            const qv::core::CommandContext& cctx) noexcept {
    if (sector < 0 || !session.cmd_bus_) return;
    const auto& cfg = session.services_.config_store.Config();
    const std::string_view action_key = ViewerModalBridge::LookupGestureAction(cfg, sector);
    if (!action_key.empty()) {
        (void)session.cmd_bus_->DispatchByKey(action_key, cctx);
    }
}

void ViewerInputRouter::HandleInput(ViewerSession& session,
                                    ViewerUiBridge& ui_bridge,
                                    const qv::core::InputEvent& raw_ev,
                                    uint64_t now_ms) noexcept {
    if (!session.window_ || !session.input_arbiter_) return;

    const float raw_dpi = session.window_->DpiScale();
    const uint32_t when_mask = ComputeWhenMask(session, ui_bridge);
    const qv::core::CommandContext cctx{0u, when_mask, {}, {}};

    if (raw_ev.type == qv::core::InputEventType::FocusLost ||
        raw_ev.type == qv::core::InputEventType::CaptureLost) {
        session.window_->KillTimerId(ViewerSession::kTimerInputArbiter);
        (void)session.input_arbiter_->Process(raw_ev, when_mask);
        session.dragging_window_ = false;
        right_zoom_active_ = false;
        if (auto* mb = ui_bridge.ModalBridge()) mb->HideGestureWheel(session, ui_bridge);
        FlushWarpFinalDecode(session);
        return;
    }

    if (raw_ev.type == qv::core::InputEventType::MouseWheel) {
        HandleMouseWheelZoom(session, ui_bridge, raw_ev, now_ms);
        return;
    }
    if (raw_ev.type == qv::core::InputEventType::MouseDown &&
        (raw_ev.button == qv::core::MouseButton::X1 || raw_ev.button == qv::core::MouseButton::X2)) {
        const bool inv = session.services_.config_store.Config().invert_xbutton;
        const int32_t step = (raw_ev.button == qv::core::MouseButton::X1) ? (inv ? +1 : -1) : (inv ? -1 : +1);
        (void)session.NavigateStep(step);
        return;
    }
    if (ui_bridge.Root().Gallery().IsFullGrid() &&
        raw_ev.button == qv::core::MouseButton::Right &&
        (raw_ev.type == qv::core::InputEventType::MouseDown ||
         raw_ev.type == qv::core::InputEventType::MouseMove ||
         raw_ev.type == qv::core::InputEventType::MouseUp)) {
        return;
    }

    qv::core::InputEvent ev = raw_ev;
    ev.timestamp_ms = now_ms;
    ev.viewport_w_dip = static_cast<float>(session.client_w_) / raw_dpi;
    ev.viewport_h_dip = static_cast<float>(session.client_h_) / raw_dpi;
    if (auto* mb = ui_bridge.ModalBridge()) ev.text_input_focused = mb->IsTextInputFocused();

    const auto res = session.input_arbiter_->Process(ev, when_mask);
    if (res.arm_timer_ms > 0u) {
        session.window_->SetTimerMs(ViewerSession::kTimerInputArbiter, res.arm_timer_ms);
    }

    switch (res.outcome) {
        case qv::core::InputOutcome::ConsumedOnly:
            if (res.warp_exited) {
                session.window_->KillTimerId(ViewerSession::kTimerInputArbiter);
                FlushWarpFinalDecode(session);
            }
            if (ev.type == qv::core::InputEventType::MouseUp &&
                ev.button == qv::core::MouseButton::Right) {
                right_zoom_active_ = false;
            }
            break;
        case qv::core::InputOutcome::ExecuteCommand:
            if (res.command_id == kCmdNavNext || res.command_id == kCmdNavPrev) {
                NavigateWithWarp(session, (res.command_id == kCmdNavNext) ? +1 : -1, res.warp_active);
            } else {
                if (res.command_id == kCmdSingleClickLeft) {
                    last_click_x_dip_ = res.click_x_dip;
                    last_click_vp_w_dip_ = res.click_viewport_w_dip;
                }
                if (session.cmd_bus_) {
                    (void)session.cmd_bus_->Dispatch(res.command_id, cctx);
                }
            }
            break;
        case qv::core::InputOutcome::BeginWindowDrag:
            if (!session.window_->IsFullscreen() && !session.window_->IsMaximized()) {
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
            break;
        case qv::core::InputOutcome::BeginCanvasPan:
            session.drag_last_x_dip_ = ev.x_dip;
            session.drag_last_y_dip_ = ev.y_dip;
            break;
        case qv::core::InputOutcome::UpdateCanvasPan: {
            const float dx = (ev.x_dip - session.drag_last_x_dip_) * raw_dpi;
            const float dy = (ev.y_dip - session.drag_last_y_dip_) * raw_dpi;
            session.drag_last_x_dip_ = ev.x_dip;
            session.drag_last_y_dip_ = ev.y_dip;
            const auto vis = qv::core::ComputeVisualDimensions(
                session.img_logical_w_, session.img_logical_h_, session.view_.transform);
            const auto clamped = qv::core::ClampPan(
                static_cast<float>(vis.width), static_cast<float>(vis.height),
                session.view_.scale, static_cast<float>(session.client_w_), static_cast<float>(session.client_h_),
                session.view_.pan_x + dx, session.view_.pan_y + dy, false);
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
            break;
        }
        case qv::core::InputOutcome::BeginRightDragZoom:
            right_zoom_active_ = true;
            right_zoom_anchor_px_ = {ev.x_dip * raw_dpi, ev.y_dip * raw_dpi};
            break;
        case qv::core::InputOutcome::UpdateRightDragZoom:
            if (right_zoom_active_) {
                ApplyRightDragZoom(session, ui_bridge, res.zoom_factor, now_ms);
            }
            break;
        case qv::core::InputOutcome::UpdateGestureWheel:
            if (auto* mb = ui_bridge.ModalBridge()) mb->UpdateGestureWheel(session, ui_bridge, res, raw_dpi);
            break;
        case qv::core::InputOutcome::CommitGestureWheel:
            if (auto* mb = ui_bridge.ModalBridge()) mb->HideGestureWheel(session, ui_bridge);
            CommitGestureSector(session, res.gesture_sector, cctx);
            break;
        case qv::core::InputOutcome::ShowContextMenu:
            ui_bridge.OpenContextMenuAtClientDip(ev.x_dip, ev.y_dip, now_ms);
            break;
        case qv::core::InputOutcome::Ignored:
            if (ev.type == qv::core::InputEventType::KeyDown) {
                if (auto* gb = ui_bridge.GalleryBridge();
                    gb && gb->HandleKeyDown(session, ui_bridge, ev, now_ms)) {
                    ui_bridge.RequestUiAnimTick();
                    return;
                }
                HandleViewerKeyDown(session, ui_bridge, ev, cctx);
            }
            break;
        default:
            break;
    }

    if (session.dragging_window_) {
        if (ev.type == qv::core::InputEventType::MouseMove) {
            POINT pt{};
            ::GetCursorPos(&pt);
            int32_t cur_r[4]{};
            session.window_->GetWindowRectPx(cur_r);
            session.window_->SetWindowRectPx(
                session.win_drag_start_pos_[0] + (pt.x - session.win_drag_start_cursor_[0]),
                session.win_drag_start_pos_[1] + (pt.y - session.win_drag_start_cursor_[1]),
                cur_r[2], cur_r[3], false);
        } else if (ev.type == qv::core::InputEventType::MouseUp) {
            session.dragging_window_ = false;
        }
    }
}

void ViewerInputRouter::HandleArbiterTimer(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept {
    if (!session.window_ || !session.input_arbiter_) return;
    session.window_->KillTimerId(ViewerSession::kTimerInputArbiter);
    qv::core::InputEvent tev{};
    tev.type = qv::core::InputEventType::TimerTick;
    tev.timestamp_ms = qv::pal::SteadyClockMs();
    const uint32_t when_mask = ComputeWhenMask(session, ui_bridge);
    const auto res = session.input_arbiter_->Process(tev, when_mask);
    if (res.arm_timer_ms > 0u) {
        session.window_->SetTimerMs(ViewerSession::kTimerInputArbiter, res.arm_timer_ms);
    }
    if (res.outcome == qv::core::InputOutcome::ExecuteCommand && session.cmd_bus_) {
        if (res.command_id == kCmdSingleClickLeft) {
            last_click_x_dip_ = res.click_x_dip;
            last_click_vp_w_dip_ = res.click_viewport_w_dip;
        }
        const qv::core::CommandContext cctx{0u, when_mask, {}, {}};
        (void)session.cmd_bus_->Dispatch(res.command_id, cctx);
    } else if (res.warp_exited) {
        FlushWarpFinalDecode(session);
    }
}

} // namespace qv::app
