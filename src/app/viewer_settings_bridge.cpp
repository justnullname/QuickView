#include "viewer_settings_bridge.h"
#include "viewer_plugin_bridge.h"
#include "qv_core/hotkey_table.h"
#include "viewer_modal_bridge.h"
#include "viewer_session.h"
#include "viewer_ui_bridge.h"
#include "qv_pal/platform.h"
#include <windows.h>
#undef MOD_ALT
#undef MOD_CONTROL
#undef MOD_SHIFT
#undef MOD_WIN
#include <span>
#include <string>
#include <vector>

namespace qv::app {

void ViewerSettingsBridge::RegisterCommands(ViewerSession& session, ViewerUiBridge& ui_bridge) {
    reset_ctx_ = {&session, &ui_bridge};
    if (!session.cmd_bus_) return;
    qv::core::CommandDesc d{};
    d.id = 0u;
    d.key = "core.sys.settings";
    d.icon_id = "ui.settings";
    d.group = qv::core::CommandGroup::System;
    d.required_mask = qv::core::WHEN_NONE;
    d.user_ctx = &ui_bridge.ToolbarCmdCtx();
    d.invoke = [](void* c, const qv::core::CommandContext&) {
        auto* b = static_cast<ToolbarCmdBindCtx*>(c);
        if (!b || !b->session || !b->ui || !b->ui->SettingsBridge()) return false;
        b->ui->SettingsBridge()->ToggleSettings(*b->session, *b->ui, qv::pal::SteadyClockMs());
        return true;
    };
    (void)session.cmd_bus_->RegisterCommand(d);
}

void ViewerSettingsBridge::SyncActiveTextField(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept {
    if (auto* mb = ui_bridge.ModalBridge()) {
        mb->SetActiveTextField(ui_bridge.Root().Settings().ActiveTextField());
        mb->SyncImeAnchor(session, ui_bridge);
    }
}

void ViewerSettingsBridge::OpenSettings(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                        uint64_t now_ms, qv::ui::SettingsSection sec) noexcept {
    if (ui_bridge.IsContextMenuOpen()) ui_bridge.DismissContextMenu(now_ms, false);
    if (auto* mb = ui_bridge.ModalBridge()) mb->HideGestureWheel(session, ui_bridge);
    ui_bridge.Root().Settings().Open(sec);
    ui_bridge.Root().SyncModalOverlayState(now_ms, session.input_arbiter_.get());
    SyncActiveTextField(session, ui_bridge);
    ui_bridge.RequestUiAnimTick();
    session.RenderCanvasGpu(false);
}

void ViewerSettingsBridge::CloseSettings(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                         uint64_t now_ms) noexcept {
    ui_bridge.Root().Settings().Close();
    ui_bridge.Root().SyncModalOverlayState(now_ms, session.input_arbiter_.get());
    SyncActiveTextField(session, ui_bridge);
    ui_bridge.RequestUiAnimTick();
    session.RenderCanvasGpu(false);
}

void ViewerSettingsBridge::ToggleSettings(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                          uint64_t now_ms) noexcept {
    if (ui_bridge.Root().Settings().IsOpen()) CloseSettings(session, ui_bridge, now_ms);
    else OpenSettings(session, ui_bridge, now_ms);
}

void ViewerSettingsBridge::RefreshAffectedSubsystems(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                                     uint32_t domain_mask) noexcept {
    if ((domain_mask & qv::core::kDomUiTokens) != 0u) {
        ui_bridge.RefreshSystemTheme();
        if (session.services_.plugin_host) {
            if (const auto* tok = ui_bridge.ActiveTokens()) session.services_.plugin_host->SetLanguage(tok->locale_bcp47);
        }
    }
    if ((domain_mask & (qv::core::kDomGeneral | qv::core::kDomGallery)) != 0u && session.navigator_) {
        const auto& cfg = session.services_.config_store.Config();
        qv::core::NavigatorConfig nc = session.navigator_->GetConfig();
        nc.sort_order = static_cast<qv::core::SortOrder>(cfg.sort_mode);
        nc.descending = !cfg.sort_ascending;
        nc.loop_navigation = cfg.nav_loop;
        session.navigator_->SetConfig(nc);
    }
    if ((domain_mask & qv::core::kDomView) != 0u) {
        const auto& cfg = session.services_.config_store.Config();
        session.window_locked_ = !cfg.auto_fit_window;
        if (session.window_) {
            session.window_->SetAlwaysOnTop(cfg.always_on_top);
            if (cfg.bg_mode == static_cast<uint32_t>(qv::rhi::CanvasBgMode::TransparentMica)) {
                if (session.window_->SetBackdropStyle(qv::pal::BackdropStyle::Mica) && session.services_.rhi) {
                    session.services_.rhi->SetTransparentBackdrop(session.window_->NativeHandle(), true);
                }
            } else if (!session.overlay_transparent_) {
                (void)session.window_->SetBackdropStyle(qv::pal::BackdropStyle::Opaque);
                if (session.services_.rhi) {
                    session.services_.rhi->SetTransparentBackdrop(session.window_->NativeHandle(), false);
                }
            }
        }
    }
    if ((domain_mask & qv::core::kDomPlugins) != 0u && ui_bridge.PluginBridge()) {
        ui_bridge.PluginBridge()->BookMode().InvalidateForPluginParamChange(session, {});
    }
    session.RenderCanvasGpu(false);
}

void ViewerSettingsBridge::HandleExportConfig(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                              uint64_t now_ms) noexcept {
    if (!session.window_) return;
    std::string path_utf8;
    if (!qv::pal::ShowSaveJsonFileDialogUtf8(session.window_->NativeHandle(),
                                             "quickview_settings.json", path_utf8)) {
        return;
    }
    const std::string json = session.services_.config_store.ExportPortableJsonUtf8();
    const bool ok = !json.empty() && qv::pal::WriteFileAtomic(
        path_utf8, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(json.data()), json.size()));
    ui_bridge.ShowTransientOsd(
        qv::ui::GetString(ui_bridge.ActiveLanguage(),
                          ok ? qv::ui::StringId::Settings_OSD_ConfigExported
                             : qv::ui::StringId::Settings_OSD_ConfigExportFailed),
        now_ms);
}

void ViewerSettingsBridge::HandleImportConfig(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                              uint64_t now_ms) noexcept {
    if (!session.window_) return;
    std::string path_utf8;
    if (!qv::pal::ShowOpenJsonFileDialogUtf8(session.window_->NativeHandle(), path_utf8)) return;
    std::vector<uint8_t> bytes;
    const bool ok = qv::pal::ReadWholeFileBytes(path_utf8, bytes) &&
                    session.services_.config_store.ImportPortableJson(bytes);
    if (ok) RefreshAffectedSubsystems(session, ui_bridge, qv::core::kDomAll);
    ui_bridge.ShowTransientOsd(
        qv::ui::GetString(ui_bridge.ActiveLanguage(),
                          ok ? qv::ui::StringId::Settings_OSD_ConfigImported
                             : qv::ui::StringId::Settings_OSD_ConfigImportFailed),
        now_ms);
}

void ViewerSettingsBridge::HandleResetAllPrompt(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                                uint64_t now_ms) noexcept {
    reset_ctx_ = {&session, &ui_bridge};
    const auto lang = ui_bridge.ActiveLanguage();
    qv::ui::ConfirmDialogView::OpenDesc desc{};
    desc.title_utf8 = qv::ui::GetString(lang, qv::ui::StringId::Settings_Confirm_ResetTitle);
    desc.message_utf8 = qv::ui::GetString(lang, qv::ui::StringId::Settings_Confirm_ResetMsg);
    desc.confirm_label_utf8 = qv::ui::GetString(lang, qv::ui::StringId::Settings_Action_Restore);
    desc.cancel_label_utf8 = qv::ui::GetString(lang, qv::ui::StringId::Common_Cancel);
    desc.danger = true;
    desc.user_ctx = &reset_ctx_;
    desc.on_result = [](void* ctx, bool confirmed) {
        auto* rc = static_cast<ResetConfirmCtx*>(ctx);
        if (!confirmed || !rc || !rc->session || !rc->ui) return;
        rc->session->services_.config_store.ResetToDefaults();
        if (auto* sb = rc->ui->SettingsBridge()) {
            sb->RefreshAffectedSubsystems(*rc->session, *rc->ui, qv::core::kDomAll);
        }
        rc->ui->ShowTransientOsd(
            qv::ui::GetString(rc->ui->ActiveLanguage(), qv::ui::StringId::Settings_OSD_ConfigReset),
            qv::pal::SteadyClockMs());
    };
    ui_bridge.Root().OpenConfirmDialog(desc, now_ms, session.input_arbiter_.get());
    SyncActiveTextField(session, ui_bridge);
    ui_bridge.RequestUiAnimTick();
    session.RenderCanvasGpu(false);
}

void ViewerSettingsBridge::ApplyAction(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                       qv::ui::SettingsActionId action_id, uint64_t now_ms) noexcept {
    switch (action_id) {
        case qv::ui::SettingsActionId::ResetGestureWheel: {
            const auto& d4 = qv::core::ConfigStore::DefaultGestureWheelActions4();
            const auto& d8 = qv::core::ConfigStore::DefaultGestureWheelActions8();
            session.services_.config_store.Mutate(qv::core::kDomControls, [&](qv::core::AppConfig& cfg) {
                for (size_t i = 0; i < 4u; ++i) cfg.gesture_wheel_actions4[i].assign(d4[i]);
                for (size_t i = 0; i < 8u; ++i) cfg.gesture_wheel_actions8[i].assign(d8[i]);
            });
            RefreshAffectedSubsystems(session, ui_bridge, qv::core::kDomControls);
            break;
        }
        case qv::ui::SettingsActionId::ResetHotkeys:
            session.services_.config_store.Mutate(qv::core::kDomControls, [](qv::core::AppConfig& cfg) {
                qv::core::PopulateDefaultHotkeyRules(cfg.hotkey_rules);
            });
            ui_bridge.ShowTransientOsd(
                qv::ui::GetString(ui_bridge.ActiveLanguage(), qv::ui::StringId::Settings_Hotkey_Restored),
                now_ms);
            RefreshAffectedSubsystems(session, ui_bridge, qv::core::kDomControls);
            break;
        case qv::ui::SettingsActionId::ExportConfig:
            HandleExportConfig(session, ui_bridge, now_ms);
            break;
        case qv::ui::SettingsActionId::ImportConfig:
            HandleImportConfig(session, ui_bridge, now_ms);
            break;
        case qv::ui::SettingsActionId::ResetAll:
            HandleResetAllPrompt(session, ui_bridge, now_ms);
            break;
        case qv::ui::SettingsActionId::OpenDocs:
            (void)qv::pal::OpenExternalUrlUtf8(ViewerModalBridge::kOnlineHelpUrl);
            break;
        case qv::ui::SettingsActionId::OpenGithub:
            (void)qv::pal::OpenExternalUrlUtf8(kGithubUrl);
            break;
        case qv::ui::SettingsActionId::OpenPluginsDir:
            if (auto* pb = ui_bridge.PluginBridge()) pb->OpenPluginsDirectory(session);
            break;
        case qv::ui::SettingsActionId::RescanPlugins:
            if (auto* pb = ui_bridge.PluginBridge()) pb->RescanPlugins(session, ui_bridge);
            ui_bridge.RequestUiAnimTick();
            session.RenderCanvasGpu(false);
            break;
        default: break;
    }
}

bool ViewerSettingsBridge::HandleInput(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                       const qv::core::InputEvent& ev, uint64_t now_ms) noexcept {
    const bool ctrl = (ev.mods & qv::core::MOD_CTRL) != 0;
    const bool shift = (ev.mods & qv::core::MOD_SHIFT) != 0;
    const bool alt = (ev.mods & qv::core::MOD_ALT) != 0;

    auto& settings = ui_bridge.Root().Settings();
    const bool block_toggle_hk = settings.IsOpen() &&
                                 (settings.IsCapturingHotkey() || settings.ActiveTextField() != nullptr);
    // Data-driven Settings toggle shortcut (bypassed while capturing or typing in search/numeric TextField).
    if (!block_toggle_hk && ev.type == qv::core::InputEventType::KeyDown && !ev.is_auto_repeat) {
        const auto& cfg_ro = session.services_.config_store.Config();
        const uint8_t mods = static_cast<uint8_t>((ctrl ? qv::core::kHkModCtrl : 0u) |
                                                  (shift ? qv::core::kHkModShift : 0u) |
                                                  (alt ? qv::core::kHkModAlt : 0u));
        if (qv::core::ResolveHotkeyAction(cfg_ro.hotkey_rules, static_cast<uint16_t>(ev.vk_code), mods) ==
            "core.sys.settings") {
            ToggleSettings(session, ui_bridge, now_ms);
            return true;
        }
    }

    if (!settings.IsOpen()) return false;
    // ConfirmDialog sits above SettingsView in Z-order.
    if (ui_bridge.Root().ConfirmDialog().IsOpen()) return false;

    const auto* tok = ui_bridge.ActiveTokens();
    if (!tok || !session.window_) return false;
    const float raw_dpi = session.window_->DpiScale();
    const float px = ev.x_dip * raw_dpi;
    const float py = ev.y_dip * raw_dpi;
    const float vw = static_cast<float>(session.client_w_);
    const float vh = static_cast<float>(session.client_h_);
    auto& cfg = session.services_.config_store.Config();

    qv::ui::SettingsActionResult sr{};
    switch (ev.type) {
        case qv::core::InputEventType::MouseMove:
            sr = settings.OnPointerMove(px, py, vw, vh, *tok, cfg);
            break;
        case qv::core::InputEventType::MouseDown:
        case qv::core::InputEventType::MouseDblClick:
            if (ev.button == qv::core::MouseButton::Left || ev.button == qv::core::MouseButton::Right) {
                sr = settings.OnPointerDown(px, py, vw, vh, *tok, cfg,
                                            ev.type == qv::core::InputEventType::MouseDblClick,
                                            ev.button == qv::core::MouseButton::Right);
            } else {
                return true;
            }
            break;
        case qv::core::InputEventType::MouseUp:
            if (ev.button == qv::core::MouseButton::Left) sr = settings.OnPointerUp(&cfg);
            else return true;
            break;
        case qv::core::InputEventType::MouseWheel:
            sr = settings.OnWheel(px, py, ev.wheel_delta, vw, vh, *tok, cfg);
            break;
        case qv::core::InputEventType::MouseLeave:
            settings.OnPointerLeave();
            return true;
        case qv::core::InputEventType::KeyDown:
            sr = settings.OnKeyDown(ev.vk_code, ev.mods, *tok, cfg);
            break;
        case qv::core::InputEventType::KeyUp:
            return true;
        case qv::core::InputEventType::CharInput:
            sr = settings.OnCharInput(ev.utf32_char, cfg);
            break;
        default:
            return false;
    }

    if (sr.config_changed) {
        session.services_.config_store.CommitMutation(sr.dirty_domain_mask);
        RefreshAffectedSubsystems(session, ui_bridge, sr.dirty_domain_mask);
    }
    if (sr.closed) {
        ui_bridge.Root().SyncModalOverlayState(now_ms, session.input_arbiter_.get());
    }
    if (sr.focus_changed || sr.closed) {
        SyncActiveTextField(session, ui_bridge);
    } else if (ev.type == qv::core::InputEventType::CharInput || ev.type == qv::core::InputEventType::KeyDown) {
        if (auto* mb = ui_bridge.ModalBridge()) mb->SyncImeAnchor(session, ui_bridge);
    }
    if (sr.action_id != qv::ui::SettingsActionId::None) {
        ApplyAction(session, ui_bridge, sr.action_id, now_ms);
    }
    if (sr.needs_redraw) {
        ui_bridge.RequestUiAnimTick();
        session.RenderCanvasGpu(false);
    }
    return true;
}

} // namespace qv::app
