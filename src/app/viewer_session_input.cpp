#include "viewer_session.h"
#include <windows.h>
#include <algorithm>
#include <cmath>

#ifdef MOD_ALT
#undef MOD_ALT
#endif
#ifdef MOD_CONTROL
#undef MOD_CONTROL
#endif
#ifdef MOD_SHIFT
#undef MOD_SHIFT
#endif
#ifdef MOD_WIN
#undef MOD_WIN
#endif
#ifdef IsMinimized
#undef IsMinimized
#endif
#ifdef IsMaximized
#undef IsMaximized
#endif

namespace qv::app {

namespace {

enum BuiltInCmd : uint32_t {
    CMD_TOGGLE_FIT_100 = 1002,
    CMD_NAV_NEXT = 1003,
    CMD_NAV_PREV = 1004,
    CMD_EXIT = 2016,
};

} // namespace

void ViewerSession::RegisterBuiltInCommands() {
    auto reg = [this](uint32_t id, std::string_view key, qv::core::CommandInvokeFn fn) {
        qv::core::CommandDesc d{};
        d.id = id;
        d.key = key;
        d.invoke = fn;
        d.user_ctx = this;
        (void)cmd_bus_->RegisterCommand(d);
    };

    reg(CMD_NAV_NEXT, "nav.next", [](void* c, const qv::core::CommandContext&) {
        return static_cast<ViewerSession*>(c)->NavigateStep(+1);
    });
    reg(CMD_NAV_PREV, "nav.prev", [](void* c, const qv::core::CommandContext&) {
        return static_cast<ViewerSession*>(c)->NavigateStep(-1);
    });
    reg(CMD_TOGGLE_FIT_100, "view.smart_zoom", [](void* c, const qv::core::CommandContext&) {
        auto* s = static_cast<ViewerSession*>(c);
        if (!s->window_ || s->img_raw_w_ == 0) return false;
        const auto vd = qv::core::ComputeVisualDimensions(s->img_raw_w_, s->img_raw_h_, s->view_.transform);
        const float fit = qv::core::ComputeFitScale(
            static_cast<float>(vd.width), static_cast<float>(vd.height),
            static_cast<float>(s->client_w_), static_cast<float>(s->client_h_));
        s->view_.scale = (std::fabs(s->view_.scale - 1.0f) < 0.01f) ? fit : 1.0f;
        s->view_.pan_x = 0.0f;
        s->view_.pan_y = 0.0f;
        s->RenderCanvasGpu(false);
        return true;
    });
    reg(CMD_EXIT, "sys.exit", [](void* c, const qv::core::CommandContext&) {
        auto* s = static_cast<ViewerSession*>(c);
        if (s->window_) {
            if (s->window_->IsFullscreen()) {
                s->window_->SetFullscreen(false);
                return true;
            }
            s->window_->Close();
        }
        return true;
    });
}

void ViewerSession::BindWindowCallbacks(qv::pal::WindowCallbacks& out_cb) noexcept {
    out_cb = qv::pal::WindowCallbacks{};
    out_cb.user_ctx = this;
    out_cb.on_paint = [](void* ctx, void* h) {
        static_cast<ViewerSession*>(ctx)->OnPaint(h);
    };
    out_cb.on_resize = [](void* ctx, void*, uint32_t w, uint32_t h, bool is_min, bool is_max) {
        static_cast<ViewerSession*>(ctx)->OnResize(w, h, is_min, is_max);
    };
    out_cb.on_input = [](void* ctx, const qv::core::InputEvent& ev) {
        static_cast<ViewerSession*>(ctx)->OnInput(ev);
    };
    out_cb.on_timer = [](void* ctx, uint32_t tid) {
        static_cast<ViewerSession*>(ctx)->OnTimer(tid);
    };
    out_cb.on_drop_file = [](void* ctx, std::string_view p) {
        static_cast<ViewerSession*>(ctx)->OpenPathInSession(p, true);
    };
    out_cb.on_app_message = [](void* ctx, uint32_t off, uint64_t wp, int64_t lp) {
        static_cast<ViewerSession*>(ctx)->OnAppMessage(off, wp, lp);
    };
    out_cb.on_destroyed = [](void* ctx, void*) {
        auto* self = static_cast<ViewerSession*>(ctx);
        self->alive_ = false;
        if (self->services_.on_last_window_closed) {
            self->services_.on_last_window_closed(self->services_.app_ctx);
        }
    };
}

void ViewerSession::RenderCanvasGpu(bool vsync) {
    if (!window_ || !services_.rhi->IsGpuReady()) return;
    void* hwnd = window_->NativeHandle();

    const auto& cfg = services_.config_store.Config();
    const auto vt = qv::core::ComputeVisualTransform(view_.transform);

    qv::rhi::UberCanvasUniforms u{};
    u.viewport_size[0] = static_cast<float>(client_w_);
    u.viewport_size[1] = static_cast<float>(client_h_);
    u.image_size[0] = static_cast<float>(img_raw_w_);
    u.image_size[1] = static_cast<float>(img_raw_h_);
    u.pan_offset[0] = view_.pan_x;
    u.pan_offset[1] = view_.pan_y;
    u.zoom_scale = view_.scale;
    u.ortho_rot_flip = qv::rhi::PackOrthoRotFlipD4(vt.total_rot_steps, vt.phys_flip_h);

    const bool auto_nearest = (view_.scale >= 1.0f) &&
                              ((img_raw_w_ <= 256u && img_raw_h_ <= 256u) ||
                               view_.scale >= 3.0f ||
                               (shannon_entropy_ <= 5.8f && view_.scale >= 1.25f));
    u.filter_mode = static_cast<uint32_t>(
        auto_nearest ? qv::rhi::SampleFilterMode::Point : qv::rhi::SampleFilterMode::Bilinear);
    u.input_pix_fmt = static_cast<uint32_t>(img_pix_fmt_);
    u.yuv_matrix = qv::rhi::PackYuvMatrixUniform(img_yuv_mat_, img_yuv_full_);
    u.bg_mode = overlay_transparent_
                    ? static_cast<uint32_t>(qv::rhi::CanvasBgMode::TransparentMica)
                    : cfg.bg_mode;
    u.bg_color_rgba8 = cfg.bg_color_rgba8;

    const uint32_t clear_c = overlay_transparent_ ? 0x00000000u : cfg.bg_color_rgba8;
    services_.rhi->BeginFrame(hwnd, clear_c);
    services_.rhi->DrawCanvas(
        primary_tex_, qv::rhi::kInvalidTexture, qv::rhi::kInvalidTexture, nullptr, u);
    services_.rhi->EndFrameAndPresent(hwnd, vsync);
}

void ViewerSession::OnPaint(void* native_hwnd) noexcept {
    services_.rhi->OnWindowPaint(native_hwnd);
}

void ViewerSession::OnResize(uint32_t client_w, uint32_t client_h, bool is_min, bool) noexcept {
    if (is_min || client_w == 0 || client_h == 0) return;
    client_w_ = client_w;
    client_h_ = client_h;
    if (in_programmatic_resize_) return;

    if (window_ && services_.rhi->IsTakeoverCommitted(window_->NativeHandle())) {
        services_.rhi->ResizeWindow(window_->NativeHandle(), client_w, client_h, false);
        RenderCanvasGpu(false);
    }
}

void ViewerSession::OnInput(const qv::core::InputEvent& raw_ev) noexcept {
    if (!window_) return;

    if (raw_ev.type == qv::core::InputEventType::KeyDown) {
        const bool ctrl = (raw_ev.mods & qv::core::MOD_CTRL) != 0;
        const bool shift = (raw_ev.mods & qv::core::MOD_SHIFT) != 0;
        switch (raw_ev.vk_code) {
            case VK_ESCAPE:
                (void)cmd_bus_->Dispatch(CMD_EXIT, {});
                return;
            case VK_RIGHT:
            case VK_SPACE:
                if (!ctrl) { (void)NavigateStep(+1); return; }
                break;
            case VK_LEFT:
                if (!ctrl) { (void)NavigateStep(-1); return; }
                break;
            case VK_HOME:
                if (navigator_->First() && navigator_->CurrentItem()) {
                    SubmitActiveDecode(navigator_->CurrentIndex(),
                                       navigator_->CurrentItem()->full_path_utf8, true);
                }
                return;
            case VK_END:
                if (navigator_->Last() && navigator_->CurrentItem()) {
                    SubmitActiveDecode(navigator_->CurrentIndex(),
                                       navigator_->CurrentItem()->full_path_utf8, true);
                }
                return;
            case 'R':
                qv::core::ApplyVisualRotateCW(view_.transform, shift ? -1 : 1);
                RenderCanvasGpu(false);
                return;
            case 'H':
                qv::core::ApplyVisualFlipH(view_.transform);
                RenderCanvasGpu(false);
                return;
            case 'V':
                qv::core::ApplyVisualFlipV(view_.transform);
                RenderCanvasGpu(false);
                return;
            case 'F':
            case 'Z':
                (void)cmd_bus_->Dispatch(CMD_TOGGLE_FIT_100, {});
                return;
            case VK_F11:
                window_->SetFullscreen(!window_->IsFullscreen());
                return;
            case 'T':
                if (ctrl) { window_->SetAlwaysOnTop(!window_->IsAlwaysOnTop()); return; }
                break;
            case 'O':
                if (ctrl && shift) {
                    overlay_transparent_ = !overlay_transparent_;
                    (void)window_->SetBackdropStyle(overlay_transparent_
                                                        ? qv::pal::BackdropStyle::TransparentOverlay
                                                        : qv::pal::BackdropStyle::Opaque);
                    services_.rhi->SetTransparentBackdrop(window_->NativeHandle(), overlay_transparent_);
                    RenderCanvasGpu(false);
                    return;
                }
                break;
            default:
                break;
        }
    }

    if (raw_ev.type == qv::core::InputEventType::MouseWheel && img_raw_w_ > 0) {
        const auto vis = qv::core::ComputeVisualDimensions(img_raw_w_, img_raw_h_, view_.transform);
        const float fit = qv::core::ComputeFitScale(
            static_cast<float>(vis.width), static_cast<float>(vis.height),
            static_cast<float>(client_w_), static_cast<float>(client_h_));
        qv::core::ViewportConstraints vc{};
        vc.viewport_w = static_cast<float>(client_w_);
        vc.viewport_h = static_cast<float>(client_h_);
        float min_s = 0.05f, max_s = 50.0f;
        qv::core::ComputeZoomLimits(fit, vc, min_s, max_s);

        const float step = services_.config_store.Config().zoom_step;
        const float factor = (raw_ev.wheel_delta >= 0.0f)
                                 ? (1.0f + (step - 1.0f) * raw_ev.wheel_delta)
                                 : (1.0f / (1.0f + (step - 1.0f) * (-raw_ev.wheel_delta)));
        const float next_s = qv::core::ComputeNextZoomScale(view_.scale, factor, min_s, max_s, true);
        const float dpi_s = window_->DpiScale();
        const qv::core::PointF anchor{raw_ev.x_dip * dpi_s, raw_ev.y_dip * dpi_s};
        const auto zres = qv::core::ApplyViewportAnchorZoom(
            static_cast<float>(vis.width), static_cast<float>(vis.height),
            static_cast<float>(client_w_), static_cast<float>(client_h_),
            view_.scale, view_.pan_x, view_.pan_y, next_s, anchor, false);
        view_.scale = zres.scale;
        view_.pan_x = zres.pan_x;
        view_.pan_y = zres.pan_y;
        RenderCanvasGpu(false);
        return;
    }

    qv::core::InputEvent ev = raw_ev;
    const float dpi_s = window_->DpiScale();
    ev.viewport_w_dip = static_cast<float>(client_w_) / dpi_s;
    ev.viewport_h_dip = static_cast<float>(client_h_) / dpi_s;

    const uint32_t mask = (img_raw_w_ > 0) ? qv::core::WHEN_HAS_IMAGE : qv::core::WHEN_NONE;
    const auto res = input_arbiter_->Process(ev, mask);
    if (res.arm_timer_ms > 0) {
        window_->SetTimerMs(kTimerInputArbiter, res.arm_timer_ms);
    }

    switch (res.outcome) {
        case qv::core::InputOutcome::ExecuteCommand:
            (void)cmd_bus_->Dispatch(res.command_id, {});
            break;
        case qv::core::InputOutcome::BeginWindowDrag:
            if (!window_->IsFullscreen() && !window_->IsMaximized()) {
                POINT pt{};
                ::GetCursorPos(&pt);
                win_drag_start_cursor_[0] = pt.x;
                win_drag_start_cursor_[1] = pt.y;
                window_->GetWindowRectPx(win_drag_start_pos_);
                dragging_window_ = true;
            }
            break;
        case qv::core::InputOutcome::BeginCanvasPan:
            drag_last_x_dip_ = ev.x_dip;
            drag_last_y_dip_ = ev.y_dip;
            break;
        case qv::core::InputOutcome::UpdateCanvasPan: {
            const float dx = (ev.x_dip - drag_last_x_dip_) * dpi_s;
            const float dy = (ev.y_dip - drag_last_y_dip_) * dpi_s;
            drag_last_x_dip_ = ev.x_dip;
            drag_last_y_dip_ = ev.y_dip;
            const auto vis = qv::core::ComputeVisualDimensions(img_raw_w_, img_raw_h_, view_.transform);
            const auto clamped = qv::core::ClampPan(
                static_cast<float>(vis.width), static_cast<float>(vis.height),
                view_.scale, static_cast<float>(client_w_), static_cast<float>(client_h_),
                view_.pan_x + dx, view_.pan_y + dy, false);
            view_.pan_x = clamped.x;
            view_.pan_y = clamped.y;
            RenderCanvasGpu(false);
            break;
        }
        default:
            break;
    }

    if (dragging_window_) {
        if (ev.type == qv::core::InputEventType::MouseMove) {
            POINT pt{};
            ::GetCursorPos(&pt);
            int32_t cur_r[4]{};
            window_->GetWindowRectPx(cur_r);
            window_->SetWindowRectPx(
                win_drag_start_pos_[0] + (pt.x - win_drag_start_cursor_[0]),
                win_drag_start_pos_[1] + (pt.y - win_drag_start_cursor_[1]),
                cur_r[2], cur_r[3], false);
        } else if (ev.type == qv::core::InputEventType::MouseUp ||
                   ev.type == qv::core::InputEventType::FocusLost ||
                   ev.type == qv::core::InputEventType::CaptureLost) {
            dragging_window_ = false;
        }
    }
}

void ViewerSession::OnTimer(uint32_t timer_id) noexcept {
    if (!window_) return;
    if (timer_id == kTimerFrame0Fallback) {
        window_->KillTimerId(kTimerFrame0Fallback);
        PresentFallbackBackgroundIfNeeded();
    } else if (timer_id == kTimerInputArbiter) {
        window_->KillTimerId(kTimerInputArbiter);
        qv::core::InputEvent tev{};
        tev.type = qv::core::InputEventType::TimerTick;
        tev.timestamp_ms = qv::pal::SteadyClockMs();
        const auto res = input_arbiter_->Process(
            tev, (img_raw_w_ > 0) ? qv::core::WHEN_HAS_IMAGE : qv::core::WHEN_NONE);
        if (res.outcome == qv::core::InputOutcome::ExecuteCommand) {
            (void)cmd_bus_->Dispatch(res.command_id, {});
        }
    } else if (timer_id == kTimerRapidFlip) {
        window_->KillTimerId(kTimerRapidFlip);
        if (const auto* item = navigator_->CurrentItem()) {
            SubmitActiveDecode(navigator_->CurrentIndex(), item->full_path_utf8,
                               services_.rhi->IsTakeoverCommitted(window_->NativeHandle()));
        }
    } else if (timer_id == kTimerBenchSettle) {
        window_->KillTimerId(kTimerBenchSettle);
        services_.bench.flip_running = true;
        TriggerNextBenchFlipStep();
    }
}

void ViewerSession::OnAppMessage(uint32_t msg_offset, uint64_t, int64_t) noexcept {
    if (msg_offset == kMsgGpuReady) {
        OnGpuReadyForTakeover();
    } else if (msg_offset == kMsgFrame0Ready) {
        ConsumeBootFrame0IfReady();
    } else if (msg_offset == kMsgDeferredHydrate) {
        RunDeferredHydration();
    } else if (msg_offset == kMsgDirChanged) {
        (void)navigator_->HydrateDirectory();
    } else if (msg_offset == kMsgDecodeReady) {
        std::unique_ptr<AsyncDecodeResult> res;
        {
            std::lock_guard<std::mutex> lk(completed_mtx_);
            res = std::move(latest_decode_);
        }
        if (!res || res->generation != active_decode_gen_) return;

        if (res->ok && res->frame.IsValid()) {
            ApplyFrameToViewAndPresent(
                res->frame, res->path_utf8,
                !window_locked_ && !window_->IsFullscreen() && !window_->IsMaximized());
            if (!services_.rhi->IsGpuReady() || res->frame.total_cpu_bytes <= 8u * 1024u * 1024u) {
                (void)frame_cache_->Insert(res->nav_index, res->key_hash, std::move(res->frame));
            } else {
                res->frame.Release();
            }
            if (services_.bench.mode == BenchMode::Flip && services_.bench.flip_step_in_flight) {
                CompleteBenchFlipStep(false);
            } else {
                ScheduleNeighborsPrefetch(pending_coalesce_delta_ != 0 ? pending_coalesce_delta_ : +1);
            }
        } else if (services_.bench.mode == BenchMode::Flip && services_.bench.flip_step_in_flight) {
            CompleteBenchFlipStep(true);
        }
    }
}

void ViewerSession::CompleteBenchFlipStep(bool error) {
    auto& bench = services_.bench;
    const uint64_t t_commit = QueryQpcNow();
    qv::pal::DwmFlushSync();
    const uint64_t t_present = QueryQpcNow();

    FlipStepMetric step{};
    step.index = bench.flip_completed + 1;
    step.file_utf8 = bench.flip_step_file_utf8;
    step.commit_ms = QpcDeltaToMs(bench.flip_step_start_qpc, t_commit, bench.qpc_freq);
    step.present_ms = QpcDeltaToMs(bench.flip_step_start_qpc, t_present, bench.qpc_freq);
    step.mem = SampleProcessMemory();
    step.error = error;
    bench.flip_steps.push_back(std::move(step));

    bench.flip_step_in_flight = false;
    ++bench.flip_completed;

    if (bench.flip_completed >= bench.flip_target_count) {
        WriteFlipBenchJson(bench, "ok");
        if (window_) window_->Close();
        return;
    }

    ScheduleNeighborsPrefetch(+1);
    TriggerNextBenchFlipStep();
}

void ViewerSession::TriggerNextBenchFlipStep() {
    auto& bench = services_.bench;
    if (!bench.flip_running || bench.flip_completed >= bench.flip_target_count) return;

    bench.flip_step_in_flight = true;
    bench.flip_step_start_qpc = QueryQpcNow();

    const size_t total = navigator_->Count();
    if (total > 0) {
        const size_t next_idx = static_cast<size_t>(
            (navigator_->CurrentIndex() + 1) % static_cast<int64_t>(total));
        if (const auto* next_item = navigator_->ItemAt(next_idx)) {
            bench.flip_step_file_utf8 = next_item->full_path_utf8;
        }
    }

    if (!NavigateStep(+1)) {
        CompleteBenchFlipStep(true);
    }
}

} // namespace qv::app
