#include "viewer_ui_bridge.h"
#include "viewer_color_bridge.h"
#include "viewer_config_bridge.h"
#include "viewer_context_menu.h"
#include "viewer_gallery_bridge.h"
#include "viewer_input_router.h"
#include "viewer_media_bridge.h"
#include "viewer_modal_bridge.h"
#include "viewer_plugin_bridge.h"
#include "viewer_settings_bridge.h"
#include "viewer_panel_sync.h"
#include "viewer_session.h"
#include "viewer_titan_bridge.h"
#include "viewer_toolbar_commands.h"
#include <windows.h>
#undef MOD_ALT
#undef MOD_SHIFT
#undef MOD_WIN
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <vector>

namespace qv::app {

namespace {

bool ReadEnvUtf8(const wchar_t* name, std::string& out) {
    wchar_t buf[512]{};
    const DWORD n = ::GetEnvironmentVariableW(name, buf, 512);
    if (n == 0 || n >= 512) return false;
    out = qv::pal::Utf16ToUtf8(std::u16string_view(reinterpret_cast<const char16_t*>(buf), n));
    return !out.empty();
}

struct BridgeBinding { void* session_ctx = nullptr; ViewerUiBridge* bridge = nullptr; };
std::mutex g_bindings_mtx;
std::vector<BridgeBinding> g_bindings;

void RegisterBinding(void* session_ctx, ViewerUiBridge* bridge) noexcept {
    if (!session_ctx || !bridge) return;
    std::lock_guard<std::mutex> lk(g_bindings_mtx);
    for (auto& b : g_bindings) {
        if (b.session_ctx == session_ctx || b.bridge == bridge) {
            b = {session_ctx, bridge};
            return;
        }
    }
    g_bindings.push_back(BridgeBinding{session_ctx, bridge});
}
void UnregisterBinding(ViewerUiBridge* bridge) noexcept {
    std::lock_guard<std::mutex> lk(g_bindings_mtx);
    std::erase_if(g_bindings, [bridge](const BridgeBinding& b) { return b.bridge == bridge; });
}
ViewerUiBridge* FindBridge(void* session_ctx) noexcept {
    std::lock_guard<std::mutex> lk(g_bindings_mtx);
    for (const auto& b : g_bindings) {
        if (b.session_ctx == session_ctx) return b.bridge;
    }
    return nullptr;
}

} // namespace

ViewerUiBridge::ViewerUiBridge()
    : config_bridge_(std::make_unique<ViewerConfigBridge>()),
      panel_sync_(std::make_unique<ViewerPanelSync>()), gallery_bridge_(std::make_unique<ViewerGalleryBridge>()),
      input_router_(std::make_unique<ViewerInputRouter>()), context_menu_(std::make_unique<ViewerContextMenu>()),
      modal_bridge_(std::make_unique<ViewerModalBridge>()), settings_bridge_(std::make_unique<ViewerSettingsBridge>()), plugin_bridge_(std::make_unique<ViewerPluginBridge>()) {
    config_bridge_->LoadRuntimeEnvOverrides();
    std::string val;
    if (ReadEnvUtf8(L"QV7_HUD_OPEN", val) && val == "1") ui_root_.Hud().SetVisible(true);
    if ((ReadEnvUtf8(L"QV7_TOOLBAR_PIN", val) && val == "1") ||
        (ReadEnvUtf8(L"QV7_GLASS_DEMO", val) && val == "1") ||
        gallery_bridge_->IsAllOpenDemoActive()) {
        env_toolbar_pin_ = true;
        toolbar_pinned_ = true;
        ui_root_.Toolbar().ForceShowNow();
    }
    if (ReadEnvUtf8(L"QV7_OSD_TEXT", env_osd_text_) && !env_osd_text_.empty()) {
        ui_root_.Osd().SetPersistentTask(env_osd_text_, 0.65f);
    }
    if (ReadEnvUtf8(L"QV7_BACKDROP", val)) {
        if (val == "mica") { env_backdrop_override_ = qv::pal::BackdropStyle::Mica; has_env_backdrop_ = true; }
        else if (val == "mica_alt") { env_backdrop_override_ = qv::pal::BackdropStyle::MicaAlt; has_env_backdrop_ = true; }
        else if (val == "acrylic") { env_backdrop_override_ = qv::pal::BackdropStyle::Acrylic; has_env_backdrop_ = true; }
    }
    (void)ReadEnvUtf8(L"QV7_TELEMETRY_OUT", telemetry_out_path_);
}

ViewerUiBridge::~ViewerUiBridge() {
    if (config_bridge_) (void)config_bridge_->FlushOnShutdown(nullptr);
    if (providers_.services && providers_.services->rhi) {
        WriteTelemetryIfRequested(providers_.services->rhi->GetLastGpuFrameTimings());
    }
    DetachFromRhi();
}

void ViewerUiBridge::WrapWindowCallbacks(qv::pal::WindowCallbacks& io_cb) noexcept {
    orig_cb_ctx_ = io_cb.user_ctx; orig_on_timer_ = io_cb.on_timer; orig_on_app_message_ = io_cb.on_app_message; orig_on_close_requested_ = io_cb.on_close_requested;
    io_cb.on_input = &ViewerUiBridge::OnInputThunk; io_cb.on_ime_composition = &ViewerUiBridge::OnImeCompositionThunk; io_cb.on_timer = &ViewerUiBridge::OnTimerThunk; io_cb.on_app_message = &ViewerUiBridge::OnAppMessageThunk;
    io_cb.on_theme_changed = &ViewerUiBridge::OnThemeChangedThunk; io_cb.on_close_requested = &ViewerUiBridge::OnCloseRequestedThunk;
}

void ViewerUiBridge::AttachProviders(const UiTelemetryProviders& providers) noexcept {
    providers_ = providers;
    ui_hydrated_ = false;
    last_synced_cfg_epoch_ = ~uint64_t{0};
    last_overlay_raw_dpi_ = -1.0f;
    if (orig_cb_ctx_) {
        RegisterBinding(orig_cb_ctx_, this);
    }
}

void ViewerUiBridge::OnPostFrame0Hydrated() noexcept {
    if (!providers_.services) return;
    if (providers_.services->bench.mode == BenchMode::FirstFrame) return;
    EnsureHydrated(true);
    if (plugin_bridge_ && providers_.services->bench.mode == BenchMode::None) { if (auto* s = static_cast<ViewerSession*>(orig_cb_ctx_)) plugin_bridge_->HydratePostFrame0(*s, *this); }
    RefreshSystemTheme();
    if (!providers_.window) return;
    const auto& cfg = providers_.services->config_store.Config();
    if (has_env_backdrop_) {
        if (providers_.window->SetBackdropStyle(env_backdrop_override_) && providers_.services->rhi) {
            providers_.services->rhi->SetTransparentBackdrop(providers_.window->NativeHandle(), true);
        }
    } else if (cfg.bg_mode == static_cast<uint32_t>(qv::rhi::CanvasBgMode::TransparentMica)) {
        if (providers_.window->SetBackdropStyle(qv::pal::BackdropStyle::Mica) && providers_.services->rhi) {
            providers_.services->rhi->SetTransparentBackdrop(providers_.window->NativeHandle(), true);
        }
    }
}

void ViewerUiBridge::OnGpuReady() noexcept {
    if (!providers_.services || !providers_.services->rhi) return;
    void* hwnd = providers_.window ? providers_.window->NativeHandle() : nullptr;
    registered_hwnd_ = hwnd;
    if (hwnd) {
        providers_.services->rhi->SetUiOverlayCallback(hwnd, &ViewerUiBridge::OnUiOverlayThunk, this);
    }
}

void ViewerUiBridge::OnActiveCodecChanged(std::string_view loader_name) noexcept {
    if (!loader_name.empty()) {
        active_codec_name_.assign(loader_name);
    }
    if (auto* session = static_cast<ViewerSession*>(orig_cb_ctx_)) {
        last_observed_scale_ = session->view_.scale;
        if (gallery_bridge_) gallery_bridge_->OnImageActivated(*session, *this, loader_name);
        if (session->boot_slot_ && session->boot_slot_->ram_guard_skipped) {
            ShowTransientOsd("[Skipped: RAM Guard]", qv::pal::SteadyClockMs(), 2500u, -1.0f, true);
        }
    }
}

float ViewerUiBridge::EffectiveUiScale() const noexcept {
    const float raw_dpi = providers_.window ? providers_.window->DpiScale() : 1.0f;
    if (providers_.services) {
        return qv::ui::ResolveEffectiveUiScale(
            raw_dpi, providers_.services->config_store.Config().ui_scale_preset);
    }
    if (config_bridge_) {
        return config_bridge_->Tokens().dpi_scale;
    }
    return std::clamp(raw_dpi, 0.75f, 4.0f);
}

void ViewerUiBridge::RefreshSystemTheme() noexcept {
    if (!providers_.services || !providers_.window || !config_bridge_) return;
    const float dpi = providers_.window->DpiScale();
    (void)config_bridge_->SyncHotUpdates(qv::pal::SteadyClockMs(), dpi, true);
    palette_ = config_bridge_->Palette();
    providers_.window->SetRoundedCorners(config_bridge_->Tokens().rounded_corners); providers_.window->ApplyThemeChrome(palette_.is_dark, palette_.window_border);
    if (providers_.services->rhi) {
        if (auto* batcher = providers_.services->rhi->UiBatcher()) {
            const auto& tok = config_bridge_->Tokens();
            batcher->SetDpiScale(tok.dpi_scale);
            batcher->SetGlassBlurEnabled(tok.glass_enabled, tok.glass_blur_radius_px);
        }
    }
}

void ViewerUiBridge::DetachFromRhi() noexcept {
    if (plugin_bridge_ && providers_.services) { plugin_bridge_->SrBridge().Detach(providers_.services->rhi.get()); plugin_bridge_->DetachCallbacks(providers_.services->plugin_host.get()); }
    SyncUiAnimTimer(false);
    UnregisterBinding(this);
    ui_gpu_resources_bound_ = false;
    if (context_menu_) context_menu_->DetachFromRhi(providers_.services ? providers_.services->rhi.get() : nullptr);
    if (gallery_bridge_) {
        gallery_bridge_->MetadataBridge().DetachWindow();
        gallery_bridge_->ReleaseGpuResources(providers_.services ? providers_.services->rhi.get() : nullptr);
    }
    void* hwnd = registered_hwnd_ ? registered_hwnd_
                                  : (providers_.window ? providers_.window->NativeHandle() : nullptr);
    if (providers_.services && providers_.services->rhi && hwnd) {
        providers_.services->rhi->SetUiOverlayCallback(hwnd, nullptr, nullptr);
    }
    registered_hwnd_ = nullptr;
}

void ViewerUiBridge::ShowTransientOsd(std::string_view text_utf8, uint64_t now_ms,
                                      uint64_t duration_ms, float progress_01, bool critical) {
    ui_root_.Osd().ShowTransient(text_utf8, now_ms, duration_ms, progress_01, critical);
    SyncUiAnimTimer(true);
    if (providers_.request_redraw) providers_.request_redraw(providers_.redraw_ctx);
}

void ViewerUiBridge::SetPersistentOsd(std::string_view text_utf8, float progress_01) {
    ui_root_.Osd().SetPersistentTask(text_utf8, progress_01);
    if (providers_.request_redraw) providers_.request_redraw(providers_.redraw_ctx);
}

void ViewerUiBridge::ClearPersistentOsd() noexcept {
    ui_root_.Osd().ClearPersistentTask();
    if (providers_.request_redraw) providers_.request_redraw(providers_.redraw_ctx);
}

void ViewerUiBridge::ToggleToolbarPinned() noexcept {
    toolbar_pinned_ = !toolbar_pinned_;
    if (panel_sync_ && providers_.services) {
        panel_sync_->WriteToolbarPinned(providers_.services->config_store, toolbar_pinned_);
    }
    if (toolbar_pinned_) ui_root_.Toolbar().ForceShowNow();
    else SyncUiAnimTimer(true);
    if (providers_.request_redraw) providers_.request_redraw(providers_.redraw_ctx);
}

bool ViewerUiBridge::ToggleAnimPlaying() noexcept {
    anim_playing_ = !anim_playing_;
    if (providers_.request_redraw) providers_.request_redraw(providers_.redraw_ctx);
    return anim_playing_;
}

bool ViewerUiBridge::IsContextMenuOpen() const noexcept { return context_menu_ && context_menu_->IsOpen(); }
void ViewerUiBridge::OpenContextMenuAtClientDip(float x, float y, uint64_t t) noexcept { if (auto* s = static_cast<ViewerSession*>(orig_cb_ctx_); s && context_menu_) context_menu_->OpenAtClientDip(*s, *this, x, y, t); }
void ViewerUiBridge::DismissContextMenu(uint64_t t, bool g) noexcept { if (context_menu_) context_menu_->Dismiss(static_cast<ViewerSession*>(orig_cb_ctx_), this, t, g); }
void ViewerUiBridge::OnInputThunk(void* ctx, const qv::core::InputEvent& ev) { if (auto* s = FindBridge(ctx)) s->HandleInput(ev); }
void ViewerUiBridge::OnImeCompositionThunk(void* ctx, std::string_view c, uint32_t cur) { if (auto* s = FindBridge(ctx); s && s->modal_bridge_) s->modal_bridge_->HandleImeComposition(*static_cast<ViewerSession*>(ctx), *s, c, cur); }
void ViewerUiBridge::OnTimerThunk(void* ctx, uint32_t id) { if (auto* s = FindBridge(ctx)) s->HandleTimer(id); }
void ViewerUiBridge::OnAppMessageThunk(void* ctx, uint32_t msg, uint64_t wp, int64_t lp) {
    auto* s = FindBridge(ctx); if (!s) return; auto* sess = static_cast<ViewerSession*>(ctx);
    if (s->plugin_bridge_ && sess && s->plugin_bridge_->HandleAppMessage(*sess, *s, msg, wp, lp)) return;
    if (msg == ViewerGalleryBridge::kMsgMetadataReady) { if (s->gallery_bridge_ && s->gallery_bridge_->OnMetadataReadyMessage(wp) && s->providers_.request_redraw) s->providers_.request_redraw(s->providers_.redraw_ctx); return; }
    if (msg == ViewerSession::kMsgDecodeReady && s->plugin_bridge_ && sess) { s->plugin_bridge_->SyncBookModeFromDecodeReady(*sess, s->orig_on_app_message_, s->orig_cb_ctx_, msg, wp, lp); return; }
    if (s->orig_on_app_message_) s->orig_on_app_message_(s->orig_cb_ctx_, msg, wp, lp);
}
void ViewerUiBridge::OnThemeChangedThunk(void* ctx, void*) { if (auto* s = FindBridge(ctx)) { s->RefreshSystemTheme(); if (s->providers_.request_redraw) s->providers_.request_redraw(s->providers_.redraw_ctx); } }
bool ViewerUiBridge::OnCloseRequestedThunk(void* ctx, void* hwnd) { if (auto* s = FindBridge(ctx)) { if (s->config_bridge_) (void)s->config_bridge_->FlushOnShutdown(s->providers_.window); if (s->orig_on_close_requested_) return s->orig_on_close_requested_(s->orig_cb_ctx_, hwnd); } return true; }
void ViewerUiBridge::OnUiOverlayThunk(void* ctx, void* hwnd, qv::rhi::ISdfUiBatcher& b) { if (auto* s = static_cast<ViewerUiBridge*>(ctx)) s->EmitUiOverlay(hwnd, b); }

void ViewerUiBridge::SyncUiAnimTimer(bool need_ticks) noexcept {
    if (!providers_.window) return;
    if (need_ticks && !ui_timer_active_) {
        providers_.window->SetTimerMs(kTimerUiAnim, 16u);
        ui_timer_active_ = true;
    } else if (!need_ticks && ui_timer_active_) {
        providers_.window->KillTimerId(kTimerUiAnim);
        ui_timer_active_ = false;
    }
}

void ViewerUiBridge::HandleTimer(uint32_t timer_id) noexcept {
    EnsureHydrated(true);
    if (timer_id == ViewerContextMenu::kTimerDwell) {
        if (auto* s = static_cast<ViewerSession*>(orig_cb_ctx_); s && context_menu_) context_menu_->HandleDwellTimer(*s, *this, qv::pal::SteadyClockMs());
        return;
    }
    if (timer_id == kTimerConfigSave) {
        if (config_bridge_) (void)config_bridge_->PollDebouncedSave(qv::pal::SteadyClockMs(), true);
        if (providers_.window && (!config_bridge_ || !config_bridge_->HasPendingSave())) {
            providers_.window->KillTimerId(kTimerConfigSave);
        }
        return;
    }
    if (timer_id == kTimerUiAnim) {
        if (!providers_.window) return;
        auto* session = static_cast<ViewerSession*>(orig_cb_ctx_);
        if (!session) return;
        uint32_t cw = 0, ch = 0;
        providers_.window->GetClientSizePx(cw, ch);
        const float dpi = EffectiveUiScale();
        const auto tb_state = ViewerToolbarCommands::BuildRuntimeState(*session, *this);
        const auto panels = gallery_bridge_->PreparePanelsContext(*session, *this, true);
        const bool keep = ui_root_.Update(qv::pal::SteadyClockMs(),
                                          static_cast<float>(cw), static_cast<float>(ch), dpi,
                                          tb_state, session->cmd_bus_.get(), &panels) ||
                          gallery_bridge_->HasActiveThumbWork();
        gallery_bridge_->SyncGalleryVisibilityCache(*session, *this);
        SyncUiAnimTimer(keep);
        if (providers_.request_redraw) providers_.request_redraw(providers_.redraw_ctx);
        return;
    }
    if (timer_id == ViewerSession::kTimerInputArbiter) {
        if (auto* session = static_cast<ViewerSession*>(orig_cb_ctx_); session && input_router_) {
            input_router_->HandleArbiterTimer(*session, *this);
        }
        return;
    }
    if (auto* s = static_cast<ViewerSession*>(orig_cb_ctx_); s && plugin_bridge_ && plugin_bridge_->HandleTimer(*s, *this, timer_id)) return;
    if (orig_on_timer_) orig_on_timer_(orig_cb_ctx_, timer_id);
}

void ViewerUiBridge::HandleInput(const qv::core::InputEvent& ev) noexcept {
    auto* session = static_cast<ViewerSession*>(orig_cb_ctx_);
    const uint64_t now_ms = (ev.timestamp_ms > 0) ? ev.timestamp_ms : qv::pal::SteadyClockMs();
    if (!session) return;
    EnsureHydrated(true);

    if (context_menu_ && context_menu_->IsOpen()) {
        if (ev.type == qv::core::InputEventType::KeyDown) { (void)context_menu_->HandleKeyDown(*session, *this, ev.vk_code, now_ms); return; }
        if (ev.type == qv::core::InputEventType::MouseDown || ev.type == qv::core::InputEventType::MouseDblClick) { context_menu_->Dismiss(session, this, now_ms, true); return; }
        if (ev.type == qv::core::InputEventType::MouseWheel || ev.type == qv::core::InputEventType::MouseHWheel) { context_menu_->Dismiss(session, this, now_ms, false); return; }
    }

    if (settings_bridge_ && settings_bridge_->HandleInput(*session, *this, ev, now_ms)) return;
    if (modal_bridge_ && modal_bridge_->HandleInput(*session, *this, ev, now_ms)) return;
    if (ev.type == qv::core::InputEventType::KeyDown && plugin_bridge_ && plugin_bridge_->HandleKeyInput(*session, *this, ev, now_ms)) return;
    if (ev.type == qv::core::InputEventType::KeyDown || ev.type == qv::core::InputEventType::KeyUp || ev.type == qv::core::InputEventType::ImeStart || ev.type == qv::core::InputEventType::ImeEnd) {
        if (input_router_) input_router_->HandleInput(*session, *this, ev, now_ms);
        return;
    }

    if (providers_.window) {
        if (ev.type == qv::core::InputEventType::MouseLeave) {
            ui_root_.HandlePointerLeave(now_ms);
            providers_.window->SetCursorShape(qv::core::CursorShape::Default);
            SyncUiAnimTimer(true);
            if (providers_.request_redraw) providers_.request_redraw(providers_.redraw_ctx);
            return;
        }
        if (ev.type == qv::core::InputEventType::FocusLost ||
            ev.type == qv::core::InputEventType::CaptureLost) {
            if (context_menu_) context_menu_->Dismiss(session, this, now_ms, false);
            providers_.window->KillTimerId(ViewerSession::kTimerInputArbiter);
            ui_root_.HandleFocusLost(now_ms, session->input_arbiter_.get());
            providers_.window->SetCursorShape(qv::core::CursorShape::Default);
            SyncUiAnimTimer(true);
            if (input_router_) input_router_->HandleInput(*session, *this, ev, now_ms);
            return;
        }

        uint32_t cw = 0, ch = 0;
        providers_.window->GetClientSizePx(cw, ch);
        const float raw_dpi = providers_.window->DpiScale();
        const float ui_scale = EffectiveUiScale();
        const float px = ev.x_dip * raw_dpi;
        const float py = ev.y_dip * raw_dpi;
        const auto tb_state = ViewerToolbarCommands::BuildRuntimeState(*session, *this);
        const auto panels = gallery_bridge_->PreparePanelsContext(*session, *this, false);
        qv::core::CommandContext cctx{0u, tb_state.active_when_mask, {}, {}};
        const bool is_grid = ui_root_.Gallery().IsFullGrid();
        if (is_grid && ev.button == qv::core::MouseButton::Right &&
            (ev.type == qv::core::InputEventType::MouseDown || ev.type == qv::core::InputEventType::MouseMove || ev.type == qv::core::InputEventType::MouseUp)) return;
        if (ev.type == qv::core::InputEventType::MouseMove && !session->dragging_window_) {
            const auto res = ui_root_.HandlePointerMove(px, py, now_ms, static_cast<float>(cw), static_cast<float>(ch), ui_scale, tb_state, session->cmd_bus_.get(), &panels, session->input_arbiter_.get(), raw_dpi);
            if (res.consumed || is_grid || !plugin_bridge_) providers_.window->SetCursorShape(res.cursor);
            gallery_bridge_->ApplyUiOutcome(*session, *this, res, now_ms);
            if (ui_root_.Toolbar().IsAnimating() || ui_root_.WindowControls().NeedsAnimTick() || ui_root_.Gallery().NeedsAnimTick() || gallery_bridge_->HasPendingUploads()) SyncUiAnimTimer(true);
            if (res.needs_redraw && providers_.request_redraw) providers_.request_redraw(providers_.redraw_ctx);
            if (res.consumed) return;
        } else if ((ev.type == qv::core::InputEventType::MouseDown || ev.type == qv::core::InputEventType::MouseDblClick) && ev.button == qv::core::MouseButton::Left) {
            const bool dbl = (ev.type == qv::core::InputEventType::MouseDblClick);
            const auto res = ui_root_.HandlePointerDown(px, py, now_ms, static_cast<float>(cw), static_cast<float>(ch), ui_scale, tb_state, session->cmd_bus_.get(), cctx, &panels, session->input_arbiter_.get(), (ev.mods & qv::core::MOD_CTRL) != 0, (ev.mods & qv::core::MOD_SHIFT) != 0, dbl, raw_dpi);
            if (res.consumed) providers_.window->SetCursorShape(res.cursor);
            gallery_bridge_->ApplyUiOutcome(*session, *this, res, now_ms);
            if (res.toggled_tile_grid && providers_.services && providers_.services->rhi) providers_.services->rhi->SetDebugTileBordersOverride(ui_root_.Hud().IsTileGridEnabled());
            if (res.speed_changed) { anim_speed_ = res.new_speed; char sbuf[48]{}; const auto sp = qv::ui::GetString(ActiveLanguage(), qv::ui::StringId::Toolbar_Tooltip_AnimSpeed); std::snprintf(sbuf, sizeof(sbuf), "%.*s %.2gx", static_cast<int>(sp.size()), sp.data(), static_cast<double>(anim_speed_)); ShowTransientOsd(sbuf, now_ms); }
            if (ui_root_.Toolbar().IsAnimating() || ui_root_.WindowControls().NeedsAnimTick() || ui_root_.Gallery().NeedsAnimTick() || gallery_bridge_->HasPendingUploads()) SyncUiAnimTimer(true);
            if (res.needs_redraw && providers_.request_redraw) providers_.request_redraw(providers_.redraw_ctx);
            if (res.allow_window_drag) {
                if (!providers_.window->IsFullscreen() && !providers_.window->IsMaximized()) { POINT pt{}; ::GetCursorPos(&pt); session->win_drag_start_cursor_[0] = pt.x; session->win_drag_start_cursor_[1] = pt.y; int32_t wr[4]{}; providers_.window->GetWindowRectPx(wr); session->win_drag_start_pos_[0] = wr[0]; session->win_drag_start_pos_[1] = wr[1]; session->dragging_window_ = true; }
                return;
            }
            if (res.consumed || (is_grid && dbl)) return;
        } else if (ev.type == qv::core::InputEventType::MouseUp && ev.button == qv::core::MouseButton::Left && !session->dragging_window_) {
            const auto res = ui_root_.HandlePointerUp(px, py, now_ms, static_cast<float>(cw), static_cast<float>(ch), ui_scale, tb_state, session->cmd_bus_.get(), cctx, &panels, raw_dpi, session->input_arbiter_.get());
            gallery_bridge_->ApplyUiOutcome(*session, *this, res, now_ms);
            if (ui_root_.Toolbar().IsAnimating() || ui_root_.WindowControls().NeedsAnimTick() || ui_root_.Gallery().NeedsAnimTick()) SyncUiAnimTimer(true);
            if (res.needs_redraw && providers_.request_redraw) providers_.request_redraw(providers_.redraw_ctx);
            if (res.consumed || is_grid) return;
        } else if (ev.type == qv::core::InputEventType::MouseWheel || ev.type == qv::core::InputEventType::MouseHWheel) {
            const auto res = ui_root_.HandleWheel(px, py, (ev.type == qv::core::InputEventType::MouseHWheel) ? ev.wheel_delta : 0.0f, (ev.type == qv::core::InputEventType::MouseWheel) ? ev.wheel_delta : 0.0f, now_ms, static_cast<float>(cw), static_cast<float>(ch), ui_scale, &panels, ev.mods);
            gallery_bridge_->ApplyUiOutcome(*session, *this, res, now_ms);
            if (ui_root_.Gallery().NeedsAnimTick()) SyncUiAnimTimer(true);
            if (res.needs_redraw && providers_.request_redraw) providers_.request_redraw(providers_.redraw_ctx);
            if (res.consumed) return;
        }
    }

    if (plugin_bridge_ && plugin_bridge_->HandlePointerInput(*session, *this, ev, now_ms)) return;
    if (input_router_) {
        input_router_->HandleInput(*session, *this, ev, now_ms);
    }
}

void ViewerUiBridge::SyncTitanOsdProgress() noexcept {
    if (!providers_.titan || !env_osd_text_.empty()) return;
    const auto* titan = providers_.titan;
    const auto lang = ActiveLanguage();
    auto clear_loading = [&]() noexcept {
        if (was_titan_loading_) { ui_root_.Osd().ClearPersistentTask(); was_titan_loading_ = false; }
    };
    if (titan->IsMasterRamGuardTripped()) {
        clear_loading();
        if (!announced_titan_ram_guard_) {
            announced_titan_ram_guard_ = true;
            ui_root_.Osd().ShowTransient(qv::ui::GetString(lang, qv::ui::StringId::OSD_TitanRamGuard),
                                         qv::pal::SteadyClockMs(), 2800u, -1.0f, true);
        }
        return;
    }
    announced_titan_ram_guard_ = false;
    if (titan->IsMasterFailed()) { clear_loading(); return; }
    if (titan->IsMasterBuilding()) {
        char buf[96]{};
        const auto lbl = qv::ui::GetString(lang, qv::ui::StringId::OSD_TitanMaster);
        const double sec = static_cast<double>(titan->MasterElapsedMs()) / 1000.0;
        const float prog = titan->MasterProgress01();
        if (prog >= 0.0f) {
            std::snprintf(buf, sizeof(buf), "%.*s %d%% \xC2\xB7 %.1fs", static_cast<int>(lbl.size()), lbl.data(),
                          std::clamp(static_cast<int>(std::lround(prog * 100.0f)), 0, 100), sec);
        } else {
            std::snprintf(buf, sizeof(buf), "%.*s... %.1fs", static_cast<int>(lbl.size()), lbl.data(), sec);
        }
        ui_root_.Osd().SetPersistentTask(buf, prog);
        was_titan_loading_ = true;
        return;
    }
    const uint32_t vis = titan->VisibleTotalTiles(), rdy = titan->VisibleReadyTiles();
    if (titan->IsActive() && vis > 0u && rdy < vis) {
        char buf[96]{};
        const auto lbl = qv::ui::GetString(lang, qv::ui::StringId::OSD_TitanTiles);
        std::snprintf(buf, sizeof(buf), "%.*s %u/%u", static_cast<int>(lbl.size()), lbl.data(),
                      static_cast<unsigned>(rdy), static_cast<unsigned>(vis));
        ui_root_.Osd().SetPersistentTask(buf, static_cast<float>(rdy) / static_cast<float>(vis));
        was_titan_loading_ = true;
    } else {
        clear_loading();
    }
}

void ViewerUiBridge::EmitUiOverlay(void* native_hwnd, qv::rhi::ISdfUiBatcher& batcher) noexcept {
    if (!providers_.services || !providers_.window) return;
    if (providers_.services->bench.mode != BenchMode::None) return;
    EnsureHydrated(true);
    auto* session = static_cast<ViewerSession*>(orig_cb_ctx_);

    const uint64_t cfg_epoch = providers_.services->config_store.Epoch();
    const float raw_dpi = providers_.window->DpiScale();
    const bool cfg_dirty = (cfg_epoch != last_synced_cfg_epoch_) ||
                           (std::fabs(raw_dpi - last_overlay_raw_dpi_) > 0.001f);
    const bool has_pending_save = config_bridge_ && config_bridge_->HasPendingSave();
    const bool titan_active = providers_.titan &&
                              (providers_.titan->IsActive() || providers_.titan->IsMasterBuilding() ||
                               providers_.titan->IsMasterRamGuardTripped() || was_titan_loading_);
    const bool ctx_open = context_menu_ && context_menu_->IsOpen();
    const bool thumb_work = gallery_bridge_ && gallery_bridge_->HasActiveThumbWork();

    // Clean-canvas zero-work fast path: skip FPS, Registry/GetDoubleClickTime, gallery rebuild & UI update
    // when nothing is visible or pending (zero GPU primitives and zero dwrite.dll load).
    if (ShouldSkipCleanCanvasOverlay(cfg_dirty, has_pending_save, titan_active, ctx_open, thumb_work)) {
        return;
    }

    const uint64_t now_ms = qv::pal::SteadyClockMs();
    qv::rhi::GpuFrameTimings timings{};
    if (!telemetry_out_path_.empty() || ui_root_.Hud().IsVisible()) {
        if (last_frame_ms_ > 0 && now_ms > last_frame_ms_) {
            const float dt = static_cast<float>(now_ms - last_frame_ms_);
            const float inst_fps = std::clamp(1000.0f / dt, 0.1f, 500.0f);
            smoothed_fps_ = (smoothed_fps_ <= 0.1f) ? inst_fps : (smoothed_fps_ * 0.85f + inst_fps * 0.15f);
        }
        last_frame_ms_ = now_ms;
        ++overlay_frame_count_;
        timings = providers_.services->rhi->GetLastGpuFrameTimings();
        if (!telemetry_out_path_.empty() && timings.valid && overlay_frame_count_ >= 4u) {
            WriteTelemetryIfRequested(timings);
        }
    }

    if (titan_active) SyncTitanOsdProgress();

    uint32_t cw = 0, ch = 0;
    providers_.window->GetClientSizePx(cw, ch);
    if (config_bridge_ && (cfg_dirty || has_pending_save)) {
        const auto hot = config_bridge_->SyncHotUpdates(now_ms, raw_dpi, false);
        if (hot.tokens_changed) {
            palette_ = config_bridge_->Palette();
            if (hot.theme_changed) { providers_.window->SetRoundedCorners(config_bridge_->Tokens().rounded_corners); providers_.window->ApplyThemeChrome(palette_.is_dark, palette_.window_border); }
        }
        if (hot.save_scheduled) {
            providers_.window->SetTimerMs(kTimerConfigSave, static_cast<uint32_t>(ViewerConfigBridge::kSaveDebounceMs));
        }
        if (config_bridge_->HasPendingSave()) {
            (void)config_bridge_->PollDebouncedSave(now_ms, true);
        }
    }
    const auto& tokens = config_bridge_->Tokens();
    if (panel_sync_ && cfg_dirty) {
        panel_sync_->SyncFromConfigStore(providers_.services->config_store, ui_root_, tokens.resolved_language,
                                         toolbar_pinned_, env_toolbar_pin_, gallery_bridge_->IsAllOpenDemoActive(),
                                         session ? session->input_arbiter_.get() : nullptr,
                                         cached_sys_dblclick_ms_);
        last_synced_cfg_epoch_ = cfg_epoch;
        last_overlay_raw_dpi_ = raw_dpi;
    }
    const float dpi = tokens.dpi_scale;

    qv::ui::ToolbarRuntimeState tb_state{};
    const qv::core::CommandBus* cmd_bus = nullptr;
    if (session) {
        if (plugin_bridge_) plugin_bridge_->SyncOverlayTransform(*session, *this);
        tb_state = ViewerToolbarCommands::BuildRuntimeState(*session, *this);
        cmd_bus = session->cmd_bus_.get();
    } else {
        tb_state.pinned = toolbar_pinned_;
    }

    auto panels = (session && gallery_bridge_) ? gallery_bridge_->PreparePanelsContext(*session, *this, true) : qv::ui::UiPanelsContext{};
    panels.settings_cfg = &providers_.services->config_store.Config();
    const qv::ui::UiPanelsContext* panels_ptr = (session && gallery_bridge_) ? &panels : (ui_root_.Settings().IsOpen() ? &panels : nullptr);

    const bool keep_anim = ui_root_.Update(now_ms, static_cast<float>(cw), static_cast<float>(ch),
                                           dpi, tb_state, cmd_bus, panels_ptr) ||
                           ui_root_.Gallery().NeedsAnimTick() ||
                           (gallery_bridge_ && gallery_bridge_->HasPendingUploads()) ||
                           (providers_.titan && providers_.titan->IsMasterBuilding());
    if (session && gallery_bridge_) {
        gallery_bridge_->SyncGalleryVisibilityCache(*session, *this);
    }
    FlushPanelWritebacks(nullptr);
    SyncUiAnimTimer(keep_anim);

    if (ctx_open) context_menu_->CheckMainWindowBoundsChanged(*session, *this, now_ms);
    if (!ui_root_.HasVisibleUi(panels_ptr, dpi)) {
        return; // Strictly 0 primitives / 0.00 ms UI GPU cost when hidden!
    }
    BindUiGpuResourcesIfNeeded(batcher, tokens);
    batcher.SetDpiScale(dpi);
    batcher.SetGlassBlurEnabled(tokens.glass_enabled, tokens.glass_blur_radius_px);

    qv::ui::DebugHudSnapshot snap{};
    const qv::ui::DebugHudSnapshot* snap_ptr = nullptr;
    if (ui_root_.Hud().IsVisible()) {
        snap.fps = smoothed_fps_;
        snap.gpu_canvas_ms = timings.canvas_ms; snap.gpu_blur_ms = timings.blur_ms; snap.gpu_ui_ms = timings.ui_ms;
        snap.adapter_name = (timings.adapter_name[0] != '\0') ? std::string_view(timings.adapter_name) : "D3D11";
        snap.codec_name = active_codec_name_;
        char titan_state_buf[32]{};
        if (providers_.titan) {
            snap.titan_tier = static_cast<uint8_t>(providers_.titan->ActiveTier());
            snap.titan_lod = providers_.titan->ActiveLod();
            snap.tiles_ready = providers_.titan->VisibleReadyTiles(); snap.tiles_visible = providers_.titan->VisibleTotalTiles();
            if (providers_.titan->IsMasterBuilding()) {
                std::snprintf(titan_state_buf, sizeof(titan_state_buf), "Mstr %.1fs",
                              static_cast<double>(providers_.titan->MasterElapsedMs()) / 1000.0);
                snap.titan_state = titan_state_buf;
            } else if (providers_.titan->IsMasterReady()) {
                std::snprintf(titan_state_buf, sizeof(titan_state_buf), "Mstr %.1fs",
                              static_cast<double>(providers_.titan->MasterElapsedMs()) / 1000.0);
                snap.titan_state = titan_state_buf;
            } else if (providers_.titan->IsMasterRamGuardTripped()) {
                snap.titan_state = "RAMGuard";
            }
        }
        if (providers_.media) snap.webview2_active = providers_.media->IsWebViewSvgActive();
        snap.swapchain_fp16 = providers_.services->rhi->IsSwapChainHdrScRgb(native_hwnd);
        if (providers_.color) {
            snap.peak_nits = providers_.color->EffectivePeakNits();
            snap.tonemap_mode = providers_.color->IsHdrOutputActive() ? "scRGB" : "OKLab";
            snap.lut3d_active = providers_.color->HasLut3D();
        }
        if (providers_.services->scheduler) {
            const auto js = providers_.services->scheduler->GetStats();
            snap.fast_q = js.fast_queue_depth; snap.heavy_busy = js.heavy_busy_count;
            snap.dropped_jobs = js.dropped_stale_jobs; snap.cancelled_jobs = js.atomic_cancels;
        }
        if (providers_.services->governor) {
            constexpr float kToMb = 1.0f / (1024.0f * 1024.0f);
            auto mb = [&](qv::core::BudgetDomain d) { return static_cast<float>(providers_.services->governor->GetStats(d).current_bytes) * kToMb; };
            snap.ram_frame_mb = mb(qv::core::BudgetDomain::CpuFrameCache); snap.ram_tile_mb = mb(qv::core::BudgetDomain::CpuTilePool);
            snap.ram_scratch_mb = mb(qv::core::BudgetDomain::ScratchArena); snap.vram_mb = mb(qv::core::BudgetDomain::GpuVramPool);
        }
        snap_ptr = &snap;
    }

    if (session && modal_bridge_) modal_bridge_->SyncImeAnchor(*session, *this);
    ui_root_.EmitWithTokens(batcher, tokens, static_cast<float>(cw), static_cast<float>(ch),
                            tb_state, cmd_bus, snap_ptr, panels_ptr);
    if (gallery_bridge_ && gallery_bridge_->HasActiveThumbWork()) SyncUiAnimTimer(true);
}

} // namespace qv::app
