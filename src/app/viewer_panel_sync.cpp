#include "viewer_panel_sync.h"
#include "viewer_config_bridge.h"
#include "viewer_context_menu.h"
#include "viewer_gallery_bridge.h"
#include "viewer_input_router.h"
#include "viewer_modal_bridge.h"
#include "viewer_plugin_bridge.h"
#include "viewer_session.h"
#include "viewer_settings_bridge.h"
#include "viewer_toolbar_commands.h"
#include "viewer_ui_bridge.h"
#include "qv_core/mouse_gesture_table.h"
#include "qv_ui/icon_library.h"
#include <windows.h>
#undef MOD_ALT
#undef MOD_SHIFT
#undef MOD_WIN
#include <algorithm>

namespace qv::app {

void ViewerUiBridge::EnsureHydrated(bool register_commands) noexcept {
    auto* session = static_cast<ViewerSession*>(orig_cb_ctx_);
    if (!ui_hydrated_ && config_bridge_ && providers_.services) {
        cached_sys_dblclick_ms_ = static_cast<uint32_t>(::GetDoubleClickTime());
        const float dpi = providers_.window ? providers_.window->DpiScale() : 1.0f;
        config_bridge_->Initialize(
            providers_.services->config_store, providers_.services->platform.get(),
            providers_.services->scheduler.get(), providers_.services->config_path_utf8,
            dpi, false, qv::core::ThemeMode::System, -1.0f);
        palette_ = config_bridge_->Palette();
        if (panel_sync_) {
            panel_sync_->SyncFromConfigStore(
                providers_.services->config_store, ui_root_, config_bridge_->Tokens().resolved_language,
                toolbar_pinned_, env_toolbar_pin_, gallery_bridge_->IsAllOpenDemoActive(),
                session ? session->input_arbiter_.get() : nullptr, cached_sys_dblclick_ms_);
        }
        last_synced_cfg_epoch_ = providers_.services->config_store.Epoch();
        last_overlay_raw_dpi_ = dpi;
        ui_hydrated_ = true;
    }
    if (register_commands && !commands_registered_ && orig_cb_ctx_ && session) {
        ViewerToolbarCommands::RegisterAll(*session, *this);
        ViewerContextMenu::RegisterCommands(*session, *this);
        if (input_router_) input_router_->RegisterCommands(*session, *this);
        if (modal_bridge_) modal_bridge_->RegisterCommands(*session, *this);
        if (settings_bridge_) settings_bridge_->RegisterCommands(*session, *this);
        commands_registered_ = true;
    }
}

void ViewerUiBridge::BindUiGpuResourcesIfNeeded(qv::rhi::ISdfUiBatcher& batcher,
                                                const qv::ui::UiTokens& tokens) noexcept {
    if (ui_gpu_resources_bound_ || !providers_.services || !providers_.services->rhi ||
        !providers_.services->platform) {
        return;
    }
    providers_.services->rhi->SetGlyphRasterizer(&providers_.services->platform->GlyphRasterizer());
    batcher.SetDpiScale(tokens.dpi_scale);
    batcher.SetGlassBlurEnabled(tokens.glass_enabled, tokens.glass_blur_radius_px);
    (void)qv::ui::RegisterBuiltInIcons(batcher);
    if (plugin_bridge_ && providers_.services) plugin_bridge_->RegisterContributedIcons(batcher, providers_.services->plugin_host.get());
    ui_gpu_resources_bound_ = true;
}

void ViewerUiBridge::HandleWindowControlAction(qv::ui::WindowControlButton action) noexcept {
    if (action == qv::ui::WindowControlButton::None || !providers_.window) return;
    switch (action) {
        case qv::ui::WindowControlButton::Pin: {
            if (!providers_.services) return;
            bool next_top = false;
            providers_.services->config_store.Mutate(qv::core::kDomView, [&](qv::core::AppConfig& c) {
                c.always_on_top = !c.always_on_top;
                next_top = c.always_on_top;
            });
            providers_.window->SetAlwaysOnTop(next_top);
            if (providers_.request_redraw) providers_.request_redraw(providers_.redraw_ctx);
            break;
        }
        case qv::ui::WindowControlButton::Minimize:
            qv::pal::MinimizeWindowHwnd(providers_.window->NativeHandle());
            break;
        case qv::ui::WindowControlButton::MaximizeRestore:
            if (providers_.window->IsFullscreen()) providers_.window->SetFullscreen(false);
            else qv::pal::ToggleMaximizeRestoreHwnd(providers_.window->NativeHandle());
            break;
        case qv::ui::WindowControlButton::Close:
            providers_.window->Close();
            break;
        default:
            break;
    }
}

bool ViewerUiBridge::ShouldSkipCleanCanvasOverlay(bool cfg_dirty, bool has_pending_save,
                                                  bool titan_active, bool ctx_open,
                                                  bool thumb_work) noexcept {
    if (!telemetry_out_path_.empty() || cfg_dirty || has_pending_save || titan_active ||
        ctx_open || thumb_work ||
        ui_root_.Toolbar().IsVisible() || ui_root_.Osd().IsVisible() ||
        ui_root_.Hud().IsVisible() || ui_root_.Info().IsVisible() ||
        ui_root_.WindowControls().IsVisible() || ui_root_.WindowControls().NeedsAnimTick() ||
        ui_root_.Gallery().IsVisible() || ui_root_.Gallery().IsTopHotspotVisualVisible() ||
        ui_root_.Gallery().NeedsAnimTick() || ui_root_.GestureWheel().IsActive() ||
        ui_root_.ConfirmDialog().IsOpen() || ui_root_.Settings().IsOpen() ||
        ui_root_.Overlay().HasVisibleContent(0u) || ui_root_.Overlay().IsOcrScanning() ||
        ui_root_.Overlay().HasActiveInteraction() || !ui_root_.Overlay().OcrDoc().Empty()) {
        return false;
    }
    auto* session = static_cast<ViewerSession*>(orig_cb_ctx_);
    if (!session || !gallery_bridge_) {
        SyncUiAnimTimer(false);
        return true;
    }
    const auto vd = qv::core::ComputeVisualDimensions(
        session->img_logical_w_, session->img_logical_h_, session->view_.transform);
    const bool maybe_overflow =
        (session->primary_tex_ != qv::rhi::kInvalidTexture && vd.width > 0u && vd.height > 0u &&
         (static_cast<float>(vd.width) * session->view_.scale > static_cast<float>(session->client_w_) + 1.0f ||
          static_cast<float>(vd.height) * session->view_.scale > static_cast<float>(session->client_h_) + 1.0f));
    if (!maybe_overflow) {
        SyncUiAnimTimer(false);
        return true;
    }
    return false;
}

qv::ui::Language ViewerUiBridge::ActiveLanguage() const noexcept {
    return (ui_hydrated_ && config_bridge_) ? config_bridge_->Tokens().resolved_language : qv::ui::Language::EnUs;
}

const qv::core::AppConfig* ViewerUiBridge::ActiveConfig() const noexcept {
    return providers_.services ? &providers_.services->config_store.Config() : nullptr;
}

const qv::ui::UiTokens* ViewerUiBridge::ActiveTokens() const noexcept {
    return (ui_hydrated_ && config_bridge_) ? &config_bridge_->Tokens() : nullptr;
}

void ViewerUiBridge::FlushPanelWritebacks(const qv::ui::UiPointerOutcome* outcome) noexcept {
    if (panel_sync_ && providers_.services) {
        panel_sync_->FlushWritebacks(providers_.services->config_store, ui_root_, outcome);
    }
}

void ViewerPanelSync::SyncFromConfigStore(qv::core::ConfigStore& store,
                                          qv::ui::UiRoot& root,
                                          qv::ui::Language resolved_lang,
                                          bool& io_toolbar_pinned,
                                          bool env_toolbar_pin,
                                          bool env_all_open,
                                          qv::core::InputArbiter* arbiter,
                                          uint32_t sys_dblclick_ms) noexcept {
    const auto& cfg = store.Config();
    const uint32_t tb_ep = store.DomainEpoch(qv::core::kDomToolbar);
    const uint32_t vw_ep = store.DomainEpoch(qv::core::kDomView);
    const uint32_t in_ep = store.DomainEpoch(qv::core::kDomInfoPanel);
    const uint32_t mm_ep = store.DomainEpoch(qv::core::kDomMinimap);
    const uint32_t ga_ep = store.DomainEpoch(qv::core::kDomGallery);
    const uint32_t tk_ep = store.DomainEpoch(qv::core::kDomUiTokens);
    const uint32_t ct_ep = store.DomainEpoch(qv::core::kDomControls);

    if (!initialized_ || tb_ep != last_toolbar_epoch_) {
        last_toolbar_epoch_ = tb_ep;
        root.Toolbar().LayoutConfig().ApplyConfigLayout(cfg.toolbar_layouts);
        root.Osd().SetEnabled(cfg.show_osd);
        io_toolbar_pinned = env_toolbar_pin || env_all_open || cfg.lock_bottom_toolbar;
        if (io_toolbar_pinned) {
            root.Toolbar().ForceShowNow();
        }
    }

    if (!initialized_ || vw_ep != last_view_epoch_) {
        last_view_epoch_ = vw_ep;
        root.WindowControls().SetAutoHide(cfg.auto_hide_window_controls);
    }

    if (!initialized_ || in_ep != last_info_epoch_) {
        last_info_epoch_ = in_ep;
        root.Info().ApplyConfig(cfg, !initialized_ && !env_all_open);
    }

    if (!initialized_ || mm_ep != last_minimap_epoch_) {
        last_minimap_epoch_ = mm_ep;
        root.Minimap().ApplyConfig(cfg);
    }

    if (!initialized_ || ga_ep != last_gallery_epoch_) {
        last_gallery_epoch_ = ga_ep;
        if (!env_all_open) {
            root.Gallery().ApplyConfig(cfg, !initialized_);
        }
    }

    if (!initialized_ || tk_ep != last_tokens_epoch_) {
        last_tokens_epoch_ = tk_ep;
        root.Info().SetLanguage(resolved_lang);
    }

    if (arbiter && (!controls_synced_ || ct_ep != last_controls_epoch_)) {
        controls_synced_ = true;
        last_controls_epoch_ = ct_ep;
        qv::core::InputArbiterConfig acfg{};
        acfg.double_click_delay_ms = static_cast<uint32_t>(
            std::clamp(cfg.split_nav_dblclick_delay_ms, 100, 500));
        acfg.sys_dblclick_ms = (sys_dblclick_ms > 0u) ? sys_dblclick_ms : 500u;
        acfg.gesture_sector_count = (cfg.gesture_wheel_mode == 1) ? 8u : 4u;
        acfg.gesture_cancel_radius_dip = 28.0f;
        acfg.gesture_wheel_radius_dip = (cfg.gesture_wheel_mode == 1) ? 138.0f : 114.0f;
        acfg.enable_gesture_wheel =
            (qv::core::ResolveMouseGesture(cfg.mouse_gestures, 0u,
                static_cast<uint8_t>(qv::core::MouseTrig::RightDrag)) == "core.mouse.gesture_wheel");
        acfg.enable_double_click_toggle =
            !qv::core::ResolveMouseGesture(cfg.mouse_gestures, 0u,
                static_cast<uint8_t>(qv::core::MouseTrig::LeftDblClick)).empty();
        arbiter->SetConfig(acfg);
        root.Gallery().SetDoubleClickWindowMs(acfg.sys_dblclick_ms);
    }

    initialized_ = true;
}

void ViewerPanelSync::FlushWritebacks(qv::core::ConfigStore& store,
                                      qv::ui::UiRoot& root,
                                      const qv::ui::UiPointerOutcome* outcome) noexcept {
    if (outcome && outcome->info_dock_changed) {
        store.Mutate(qv::core::kDomInfoPanel, [&](qv::core::AppConfig& cfg) {
            cfg.info_panel_align_x = static_cast<int32_t>(outcome->info_align_x);
            cfg.info_panel_align_y = static_cast<int32_t>(outcome->info_align_y);
            cfg.info_panel_x = outcome->info_offset_x_dp;
            cfg.info_panel_y = outcome->info_offset_y_dp;
        });
        last_info_epoch_ = store.DomainEpoch(qv::core::kDomInfoPanel);
    }

    if (outcome && (outcome->minimap_dock_changed || outcome->minimap_closed)) {
        store.Mutate(qv::core::kDomMinimap, [&](qv::core::AppConfig& cfg) {
            cfg.navigator_align_x = static_cast<int32_t>(root.Minimap().AlignX());
            cfg.navigator_align_y = static_cast<int32_t>(root.Minimap().AlignY());
            cfg.navigator_offset_x = root.Minimap().OffsetXDp();
            cfg.navigator_offset_y = root.Minimap().OffsetYDp();
        });
        last_minimap_epoch_ = store.DomainEpoch(qv::core::kDomMinimap);
    }

    qv::ui::GalleryPendingWriteback wb{};
    if (root.Gallery().ConsumePendingConfigWriteback(wb)) {
        store.Mutate(qv::core::kDomGallery, [&](qv::core::AppConfig& cfg) {
            if (wb.thumb_size_dirty) cfg.gallery_thumbnail_size = wb.thumb_size_px;
            if (wb.view_style_dirty) cfg.gallery_view_style = wb.view_style;
            if (wb.pin_dirty) cfg.show_filmstrip = wb.always_show_filmstrip;
            if (wb.filmstrip_height_dirty) cfg.gallery_filmstrip_height = wb.filmstrip_height_dp;
        });
        last_gallery_epoch_ = store.DomainEpoch(qv::core::kDomGallery);
    }
}

void ViewerPanelSync::WriteToolbarPinned(qv::core::ConfigStore& store, bool pinned) noexcept {
    store.Mutate(qv::core::kDomToolbar, [&](qv::core::AppConfig& cfg) {
        cfg.lock_bottom_toolbar = pinned;
    });
    last_toolbar_epoch_ = store.DomainEpoch(qv::core::kDomToolbar);
}

} // namespace qv::app
