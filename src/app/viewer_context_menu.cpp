#include "viewer_context_menu.h"
#include "viewer_gallery_bridge.h"
#include "viewer_session.h"
#include "viewer_toolbar_commands.h"
#include "viewer_ui_bridge.h"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace qv::app {

namespace {

double QpcNowMs() noexcept {
    LARGE_INTEGER f{}, c{};
    ::QueryPerformanceFrequency(&f);
    ::QueryPerformanceCounter(&c);
    return (f.QuadPart > 0) ? (static_cast<double>(c.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart)) : 0.0;
}

bool IsWin11SystemBackdropSupported() noexcept {
    using PFN_RtlGetVersion = LONG(WINAPI*)(OSVERSIONINFOW*);
    HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) return false;
    auto fn = reinterpret_cast<PFN_RtlGetVersion>(
        reinterpret_cast<void*>(::GetProcAddress(ntdll, "RtlGetVersion")));
    if (!fn) return false;
    OSVERSIONINFOW vi{};
    vi.dwOSVersionInfoSize = sizeof(vi);
    return fn(&vi) == 0 && vi.dwBuildNumber >= 22000u;
}

qv::ui::UiTokens ResolveMenuTokens(const ViewerUiBridge& ui_bridge, float dpi_scale) noexcept {
    if (const auto* cached = ui_bridge.ActiveTokens()) {
        qv::ui::UiTokens tok = *cached;
        tok.dpi_scale = dpi_scale;
        return tok;
    }
    qv::ui::UiTokens tok = qv::ui::ResolveUiTokens(ui_bridge.Palette(), dpi_scale);
    tok.dpi_scale = dpi_scale;
    return tok;
}

} // namespace

ViewerContextMenu::ViewerContextMenu()
    : os_acrylic_supported_(IsWin11SystemBackdropSupported()) {}

ViewerContextMenu::~ViewerContextMenu() {
    DetachFromRhi(bound_rhi_);
}

void ViewerContextMenu::DetachFromRhi(qv::rhi::IRhiDevice* rhi) noexcept {
    controller_.CloseAll();
    if (active_session_ && active_session_->window_) {
        active_session_->window_->KillTimerId(kTimerDwell);
    }
    if (rhi) {
        if (root_hwnd_) {
            rhi->SetUiOverlayCallback(root_hwnd_, nullptr, nullptr);
            rhi->OnWindowDestroyed(root_hwnd_);
        }
        if (sub_hwnd_) {
            rhi->SetUiOverlayCallback(sub_hwnd_, nullptr, nullptr);
            rhi->OnWindowDestroyed(sub_hwnd_);
        }
    }
    root_popup_.reset();
    sub_popup_.reset();
    root_hwnd_ = nullptr;
    sub_hwnd_ = nullptr;
    root_taken_over_ = false;
    sub_taken_over_ = false;
    bound_rhi_ = nullptr;
    active_session_ = nullptr;
    active_ui_ = nullptr;
}

void ViewerContextMenu::EnsurePopupsCreated(ViewerSession& session, ViewerUiBridge&) noexcept {
    if (!session.window_ || !session.services_.rhi) return;
    auto* rhi = session.services_.rhi.get();
    void* owner = session.window_->NativeHandle();
    bound_rhi_ = rhi;

    if (!root_popup_) {
        qv::pal::PopupCallbacks cb{};
        cb.user_ctx = &root_ctx_;
        cb.on_mouse_move = &ViewerContextMenu::OnMouseMoveThunk;
        cb.on_mouse_leave = &ViewerContextMenu::OnMouseLeaveThunk;
        cb.on_mouse_button = &ViewerContextMenu::OnMouseButtonThunk;
        cb.on_mouse_wheel = &ViewerContextMenu::OnMouseWheelThunk;
        cb.on_paint = &ViewerContextMenu::OnPaintThunk;
        root_popup_ = qv::pal::CreateWin32PopupWindow(owner, cb);
        root_hwnd_ = root_popup_ ? root_popup_->NativeHandle() : nullptr;
        if (root_hwnd_) {
            rhi->SetUiOverlayCallback(root_hwnd_, &ViewerContextMenu::OnOverlayThunk, &root_ctx_);
        }
    }
    if (!sub_popup_) {
        qv::pal::PopupCallbacks cb{};
        cb.user_ctx = &sub_ctx_;
        cb.on_mouse_move = &ViewerContextMenu::OnMouseMoveThunk;
        cb.on_mouse_leave = &ViewerContextMenu::OnMouseLeaveThunk;
        cb.on_mouse_button = &ViewerContextMenu::OnMouseButtonThunk;
        cb.on_mouse_wheel = &ViewerContextMenu::OnMouseWheelThunk;
        cb.on_paint = &ViewerContextMenu::OnPaintThunk;
        sub_popup_ = qv::pal::CreateWin32PopupWindow(owner, cb);
        sub_hwnd_ = sub_popup_ ? sub_popup_->NativeHandle() : nullptr;
        if (sub_hwnd_) {
            rhi->SetUiOverlayCallback(sub_hwnd_, &ViewerContextMenu::OnOverlayThunk, &sub_ctx_);
        }
    }
}

void ViewerContextMenu::OpenAtClientDip(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                        float client_x_dip, float client_y_dip, uint64_t) noexcept {
    if (!session.window_ || !session.services_.rhi || !session.services_.rhi->IsGpuReady()) return;

    const double t0_ms = QpcNowMs();
    const bool is_first_open = (root_popup_ == nullptr);

    active_session_ = &session;
    active_ui_ = &ui_bridge;
    EnsurePopupsCreated(session, ui_bridge);
    if (!root_popup_ || !root_hwnd_) return;

    HideSubmenu();

    const float raw_dpi = session.window_->DpiScale();
    POINT anchor{
        static_cast<LONG>(std::lround(client_x_dip * raw_dpi)),
        static_cast<LONG>(std::lround(client_y_dip * raw_dpi))
    };
    ::ClientToScreen(static_cast<HWND>(session.window_->NativeHandle()), &anchor);

    int32_t work_area[4]{};
    float mon_dpi = raw_dpi;
    (void)qv::pal::QueryMonitorWorkAreaAtPointPx(anchor.x, anchor.y, work_area, &mon_dpi);
    (void)qv::pal::GetWindowClientScreenRectPx(session.window_->NativeHandle(), open_main_rect_);
    open_dpi_scale_ = ui_bridge.EffectiveUiScale();

    std::vector<qv::ui::ContextMenuActionTile> top_actions;
    std::vector<qv::ui::ContextMenuItem> items;
    BuildMenuModel(session, ui_bridge, top_actions, items);
    controller_.OpenRoot(std::move(top_actions), std::move(items));

    ui_bridge.EnsureHydrated(true);
    const qv::ui::UiTokens tok = ResolveMenuTokens(ui_bridge, open_dpi_scale_);
    if (auto* batcher = session.services_.rhi->UiBatcher()) {
        ui_bridge.BindUiGpuResourcesIfNeeded(*batcher, tok);
    }

    int32_t mw = 0, mh = 0;
    controller_.Root().MeasureAndLayout(tok, session.services_.rhi->UiBatcher(),
                                        static_cast<float>(std::max(120, work_area[3] - 16)), mw, mh);
    root_place_ = qv::ui::ComputePopupPlacement(anchor.x, anchor.y, mw, mh, work_area, open_main_rect_, open_dpi_scale_);
    if (root_place_.needs_scroll) {
        controller_.Root().MeasureAndLayout(tok, session.services_.rhi->UiBatcher(),
                                            static_cast<float>(root_place_.h_px), mw, mh);
    }

    const auto* cfg = ui_bridge.ActiveConfig();
    const int32_t backdrop_style = cfg ? std::clamp(cfg->menu_backdrop_style, 0, 2) : 0;
    root_popup_->ConfigureBackdrop(backdrop_style, tok.glass_enabled, tok.is_dark, tok.rounded_corners);
    // Size hidden popup, render frame 0 + commit DComp takeover BEFORE unveiling so Win11 DWM
    // composes Acrylic/Mica immediately on the very first open with zero flash.
    in_open_ = true;
    root_popup_->PrepareBoundsPx(root_place_.x_px, root_place_.y_px, root_place_.w_px, root_place_.h_px);
    RenderPopup(false);
    root_popup_->ShowAtPx(root_place_.x_px, root_place_.y_px, root_place_.w_px, root_place_.h_px);
    in_open_ = false;
    ::ValidateRect(static_cast<HWND>(root_hwnd_), nullptr);

    perf_.last_backdrop_style = backdrop_style;
    ++perf_.open_count;
    const float elapsed_ms = static_cast<float>(QpcNowMs() - t0_ms);
    if (is_first_open) perf_.last_open_first_ms = elapsed_ms;
    else {
        perf_.last_open_warm_ms = elapsed_ms;
        ++perf_.warm_open_count;
    }
}

void ViewerContextMenu::RenderPopup(bool is_submenu) noexcept {
    if (!active_session_ || !active_session_->services_.rhi) return;
    auto* rhi = active_session_->services_.rhi.get();
    void* hwnd = is_submenu ? sub_hwnd_ : root_hwnd_;
    bool& taken_over = is_submenu ? sub_taken_over_ : root_taken_over_;
    if (!hwnd) return;

    const double t0 = QpcNowMs();
    rhi->BeginFrame(hwnd, 0x00000000u);
    rhi->EndFrameAndPresent(hwnd, false);
    if (!taken_over) {
        taken_over = rhi->CommitAtomicTakeover(hwnd);
    }
    perf_.last_hover_redraw_ms = static_cast<float>(QpcNowMs() - t0);
}

void ViewerContextMenu::EmitPopupOverlay(bool is_submenu, void* native_hwnd,
                                         qv::rhi::ISdfUiBatcher& batcher) noexcept {
    if (!active_session_ || !active_ui_ || !controller_.IsOpen()) return;
    if (is_submenu && !controller_.IsSubmenuOpen()) return;

    const auto& place = is_submenu ? sub_place_ : root_place_;
    const qv::ui::UiTokens tok = ResolveMenuTokens(*active_ui_, open_dpi_scale_);
    const auto* cfg = active_ui_->ActiveConfig();
    const int32_t backdrop_style = cfg ? std::clamp(cfg->menu_backdrop_style, 0, 2) : 0;

    batcher.SetDpiScale(tok.dpi_scale);
    // Pure DWM system backdrop on popup: strictly 0 Kawase blur passes.
    batcher.SetGlassBlurEnabled(false, 0.0f);

    uint32_t pw = static_cast<uint32_t>(std::max(1, place.w_px));
    uint32_t ph = static_cast<uint32_t>(std::max(1, place.h_px));
    auto* popup = is_submenu ? sub_popup_.get() : root_popup_.get();
    if (popup && popup->NativeHandle() == native_hwnd) {
        popup->GetClientSizePx(pw, ph);
    }
    const auto& panel = is_submenu ? controller_.Submenu() : controller_.Root();
    panel.Emit(batcher, tok, static_cast<float>(pw), static_cast<float>(ph),
               backdrop_style, true, os_acrylic_supported_);
}

void ViewerContextMenu::OpenSubmenuAtRow(int32_t row_idx, int32_t row_y_local_px) noexcept {
    if (!active_session_ || !active_ui_ || !sub_popup_ || !sub_hwnd_) return;
    controller_.ActivateSubmenu(row_idx);

    const qv::ui::UiTokens tok = ResolveMenuTokens(*active_ui_, open_dpi_scale_);

    int32_t parent_rect[4]{root_place_.x_px, root_place_.y_px, root_place_.w_px, root_place_.h_px};
    int32_t work_area[4]{};
    (void)qv::pal::QueryMonitorWorkAreaAtPointPx(root_place_.x_px, root_place_.y_px, work_area, nullptr);

    int32_t sw = 0, sh = 0;
    controller_.Submenu().MeasureAndLayout(tok, active_session_->services_.rhi->UiBatcher(),
                                           static_cast<float>(std::max(120, work_area[3] - 16)), sw, sh);
    sub_place_ = qv::ui::ComputeSubmenuPlacement(parent_rect, row_y_local_px, sw, sh,
                                                 work_area, open_main_rect_, open_dpi_scale_);
    if (sub_place_.needs_scroll) {
        controller_.Submenu().MeasureAndLayout(tok, active_session_->services_.rhi->UiBatcher(),
                                               static_cast<float>(sub_place_.h_px), sw, sh);
    }

    const auto* cfg = active_ui_->ActiveConfig();
    const int32_t backdrop_style = cfg ? std::clamp(cfg->menu_backdrop_style, 0, 2) : 0;
    sub_popup_->ConfigureBackdrop(backdrop_style, tok.glass_enabled, tok.is_dark, tok.rounded_corners);
    in_open_ = true;
    sub_popup_->PrepareBoundsPx(sub_place_.x_px, sub_place_.y_px, sub_place_.w_px, sub_place_.h_px);
    perf_.last_backdrop_style = backdrop_style;
    RenderPopup(false);
    RenderPopup(true);
    sub_popup_->ShowAtPx(sub_place_.x_px, sub_place_.y_px, sub_place_.w_px, sub_place_.h_px);
    in_open_ = false;
    ::ValidateRect(static_cast<HWND>(sub_hwnd_), nullptr);
}

void ViewerContextMenu::HideSubmenu() noexcept {
    controller_.CloseSubmenuState();
    if (sub_popup_) sub_popup_->Hide();
}

void ViewerContextMenu::Dismiss(ViewerSession* session, ViewerUiBridge* ui_bridge,
                                uint64_t now_ms, bool arm_click_guard) noexcept {
    if (!controller_.IsOpen()) return;
    if (auto* s = session ? session : active_session_) {
        if (s->window_) s->window_->KillTimerId(kTimerDwell);
        if (arm_click_guard && s->input_arbiter_) {
            s->input_arbiter_->NotifyOverlayClosed(now_ms);
        }
    }
    HideSubmenu();
    controller_.CloseAll();
    if (root_popup_) root_popup_->Hide();
    (void)ui_bridge;
}

void ViewerContextMenu::ApplyEventResult(const qv::ui::ContextMenuEventResult& res, uint64_t now_ms) noexcept {
    auto* session = active_session_;
    auto* ui = active_ui_;
    if (res.close_all) {
        std::string cmd_key(res.execute_command_key);
        Dismiss(session, ui, now_ms, true);
        if (!cmd_key.empty() && session && session->cmd_bus_) {
            const uint32_t mask = ui ? ViewerToolbarCommands::ComputeWhenMask(*session) : 0u;
            qv::core::CommandContext cctx{0u, mask, {}, {}};
            if (!session->cmd_bus_->DispatchByKey(cmd_key, cctx) && cmd_key == "core.sys.exit" && session->window_) {
                session->window_->Close();
            }
        }
        return;
    }
    if (res.close_submenu) {
        HideSubmenu();
        RenderPopup(false);
    }
    if (res.open_submenu) {
        OpenSubmenuAtRow(res.submenu_row_idx, res.submenu_row_y_px);
    } else {
        if (res.root_dirty) RenderPopup(false);
        if (res.submenu_dirty && controller_.IsSubmenuOpen()) RenderPopup(true);
    }
    if (session && session->window_) {
        if (controller_.HasPendingDwell()) {
            const uint64_t remain = (controller_.DwellDeadlineMs() > now_ms)
                                        ? (controller_.DwellDeadlineMs() - now_ms)
                                        : 16u;
            session->window_->SetTimerMs(kTimerDwell, static_cast<uint32_t>(std::max<uint64_t>(16u, remain)));
        } else {
            session->window_->KillTimerId(kTimerDwell);
        }
    }
}

bool ViewerContextMenu::HandleKeyDown(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                      uint32_t vk_code, uint64_t now_ms) noexcept {
    if (!controller_.IsOpen()) return false;
    active_session_ = &session;
    active_ui_ = &ui_bridge;
    const auto res = controller_.OnKeyDown(vk_code, now_ms);
    ApplyEventResult(res, now_ms);
    return res.consumed;
}

void ViewerContextMenu::HandleDwellTimer(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                         uint64_t now_ms) noexcept {
    if (session.window_) session.window_->KillTimerId(kTimerDwell);
    if (!controller_.IsOpen()) return;
    active_session_ = &session;
    active_ui_ = &ui_bridge;
    const auto res = controller_.PollDwell(now_ms);
    ApplyEventResult(res, now_ms);
}

void ViewerContextMenu::CheckMainWindowBoundsChanged(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                                    uint64_t now_ms) noexcept {
    if (!controller_.IsOpen() || !session.window_) return;
    int32_t cur_rect[4]{};
    if (qv::pal::GetWindowClientScreenRectPx(session.window_->NativeHandle(), cur_rect)) {
        if (std::memcmp(cur_rect, open_main_rect_, sizeof(cur_rect)) != 0 ||
            ui_bridge.Root().Gallery().IsFullGrid()) {
            Dismiss(&session, &ui_bridge, now_ms, false);
        }
    }
}

void ViewerContextMenu::OnMouseMoveThunk(void* ctx, float lx, float ly) {
    auto* p = static_cast<PopupCtx*>(ctx);
    if (!p || !p->self || !p->self->controller_.IsOpen()) return;
    const uint64_t now_ms = qv::pal::SteadyClockMs();
    const auto res = p->self->controller_.OnPointerMove(p->is_submenu, lx, ly, now_ms);
    auto* popup = p->is_submenu ? p->self->sub_popup_.get() : p->self->root_popup_.get();
    if (popup) popup->SetCursorShape(res.cursor);
    p->self->ApplyEventResult(res, now_ms);
}

void ViewerContextMenu::OnMouseLeaveThunk(void* ctx) {
    auto* p = static_cast<PopupCtx*>(ctx);
    if (!p || !p->self || !p->self->controller_.IsOpen()) return;
    const auto res = p->self->controller_.OnPointerLeave(p->is_submenu);
    p->self->ApplyEventResult(res, qv::pal::SteadyClockMs());
}

void ViewerContextMenu::OnMouseButtonThunk(void* ctx, qv::core::MouseButton btn, bool down, float lx, float ly) {
    auto* p = static_cast<PopupCtx*>(ctx);
    if (!p || !p->self || !p->self->controller_.IsOpen()) return;
    if (btn == qv::core::MouseButton::Left && !down) {
        const uint64_t now_ms = qv::pal::SteadyClockMs();
        const auto res = p->self->controller_.OnPointerClick(p->is_submenu, lx, ly, now_ms);
        p->self->ApplyEventResult(res, now_ms);
    }
}

void ViewerContextMenu::OnMouseWheelThunk(void* ctx, float delta, float, float) {
    auto* p = static_cast<PopupCtx*>(ctx);
    if (!p || !p->self || !p->self->controller_.IsOpen()) return;
    const auto res = p->self->controller_.OnWheel(p->is_submenu, delta, p->self->open_dpi_scale_);
    p->self->ApplyEventResult(res, qv::pal::SteadyClockMs());
}

void ViewerContextMenu::OnPaintThunk(void* ctx, void*) {
    auto* p = static_cast<PopupCtx*>(ctx);
    if (!p || !p->self || p->self->in_open_ || !p->self->controller_.IsOpen()) return;
    p->self->RenderPopup(p->is_submenu);
}

void ViewerContextMenu::OnOverlayThunk(void* ctx, void* native_hwnd, qv::rhi::ISdfUiBatcher& batcher) {
    auto* p = static_cast<PopupCtx*>(ctx);
    if (!p || !p->self) return;
    p->self->EmitPopupOverlay(p->is_submenu, native_hwnd, batcher);
}

} // namespace qv::app
