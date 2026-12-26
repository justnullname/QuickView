#include "viewer_modal_bridge.h"
#include "viewer_session.h"
#include "viewer_ui_bridge.h"
#include "qv_ui/text_field.h"
#include <windows.h>
#undef MOD_ALT
#undef MOD_CONTROL
#undef MOD_SHIFT
#undef MOD_WIN
#include <array>
#include <cmath>

namespace qv::app {

namespace {

std::string_view NormalizeActionKey(std::string_view key) noexcept {
    if (key.starts_with("core.")) return key.substr(5u);
    return key;
}

bool SameImeAnchor(const qv::pal::ImeAnchor& a, const qv::pal::ImeAnchor& b) noexcept {
    if (a.active != b.active) return false;
    if (!a.active) return true;
    return std::fabs(a.caret_x_px - b.caret_x_px) < 0.5f &&
           std::fabs(a.caret_y_px - b.caret_y_px) < 0.5f &&
           std::fabs(a.line_h_px - b.line_h_px) < 0.5f;
}

} // namespace

void ViewerModalBridge::RegisterCommands(ViewerSession& session, ViewerUiBridge& ui_bridge) {
    if (!session.cmd_bus_) return;
    qv::core::CommandDesc d{};
    d.id = 0u;
    d.key = "core.sys.help";
    d.icon_id = "view.info";
    d.group = qv::core::CommandGroup::System;
    d.required_mask = qv::core::WHEN_NONE;
    d.user_ctx = &ui_bridge.ToolbarCmdCtx();
    d.invoke = [](void* c, const qv::core::CommandContext&) {
        auto* b = static_cast<ToolbarCmdBindCtx*>(c);
        if (!b || !b->session || !b->ui || !b->ui->ModalBridge()) return false;
        b->ui->ModalBridge()->OpenOnlineHelp(*b->session, *b->ui, qv::pal::SteadyClockMs());
        return true;
    };
    (void)session.cmd_bus_->RegisterCommand(d);
}

bool ViewerModalBridge::IsTextInputFocused() const noexcept {
    return active_text_field_ != nullptr && active_text_field_->IsFocused();
}

void ViewerModalBridge::OpenOnlineHelp(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                       uint64_t now_ms) noexcept {
    if (ui_bridge.IsContextMenuOpen()) {
        ui_bridge.DismissContextMenu(now_ms, false);
    }
    HideGestureWheel(session, ui_bridge);
    (void)qv::pal::OpenExternalUrlUtf8(kOnlineHelpUrl);
}

void ViewerModalBridge::HandleImeComposition(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                             std::string_view comp_utf8,
                                             uint32_t cursor_utf8_bytes) noexcept {
    if (!active_text_field_ || !active_text_field_->IsFocused()) return;
    if (comp_utf8.empty()) {
        active_text_field_->ClearComposition();
    } else {
        active_text_field_->SetComposition(comp_utf8, cursor_utf8_bytes);
    }
    SyncImeAnchor(session, ui_bridge);
    ui_bridge.RequestUiAnimTick();
    session.RenderCanvasGpu(false);
}

bool ViewerModalBridge::HandleInput(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                    const qv::core::InputEvent& ev, uint64_t now_ms) noexcept {
    const bool ctrl = (ev.mods & qv::core::MOD_CTRL) != 0;
    const bool shift = (ev.mods & qv::core::MOD_SHIFT) != 0;
    const bool alt = (ev.mods & qv::core::MOD_ALT) != 0;

    // 1. Forward IME & character events to active TextField (if any).
    if (ev.type == qv::core::InputEventType::CharInput) {
        if (active_text_field_ && active_text_field_->IsFocused()) {
            if (active_text_field_->InsertCodepoint(ev.utf32_char)) {
                SyncImeAnchor(session, ui_bridge);
                session.RenderCanvasGpu(false);
            }
        }
        return true;
    }

    if (ev.type == qv::core::InputEventType::KeyDown &&
        active_text_field_ && active_text_field_->IsFocused()) {
        const auto kr = active_text_field_->OnKeyDown(ev.vk_code, ev.mods);
        if (kr.consumed) {
            SyncImeAnchor(session, ui_bridge);
            if (kr.needs_redraw || kr.submitted || kr.cancelled) {
                session.RenderCanvasGpu(false);
            }
            return true;
        }
    }

    // 2. Esc cancels active gesture wheel cleanly (never exits the app!).
    if (ev.type == qv::core::InputEventType::KeyDown && ev.vk_code == VK_ESCAPE &&
        ui_bridge.Root().GestureWheel().IsActive()) {
        if (session.input_arbiter_) session.input_arbiter_->ResetCaptureState();
        HideGestureWheel(session, ui_bridge);
        return true;
    }

    // 3. Intercept keyboard events while ConfirmDialog is open.
    if (ui_bridge.Root().ConfirmDialog().IsOpen()) {
        if (ev.type == qv::core::InputEventType::KeyDown) {
            const auto out = ui_bridge.Root().HandleKeyDown(
                ev.vk_code, now_ms, static_cast<float>(session.client_w_),
                static_cast<float>(session.client_h_), ui_bridge.EffectiveUiScale(),
                nullptr, session.input_arbiter_.get());
            if (out.needs_redraw) {
                ui_bridge.RequestUiAnimTick();
                session.RenderCanvasGpu(false);
            }
            return true;
        }
        if (ev.type == qv::core::InputEventType::KeyUp) {
            return true;
        }
    }

    // 4. F1 launches online documentation in default browser (no modifiers, non-repeat).
    if (ev.type == qv::core::InputEventType::KeyDown &&
        ev.vk_code == VK_F1 && !ctrl && !shift && !alt && !ev.is_auto_repeat) {
        OpenOnlineHelp(session, ui_bridge, now_ms);
        return true;
    }

    return false;
}

std::string_view ViewerModalBridge::LookupGestureAction(const qv::core::AppConfig& cfg,
                                                        int32_t sector) noexcept {
    if (sector < 0) return {};
    if (cfg.gesture_wheel_mode == 1) {
        return (sector < 8) ? std::string_view(cfg.gesture_wheel_actions8[static_cast<size_t>(sector)])
                            : std::string_view{};
    }
    return (sector < 4) ? std::string_view(cfg.gesture_wheel_actions4[static_cast<size_t>(sector)])
                        : std::string_view{};
}

std::string_view ViewerModalBridge::ResolveGestureLabel(qv::ui::Language lang,
                                                        std::string_view action_key) noexcept {
    using qv::ui::StringId;
    const std::string_view k = NormalizeActionKey(action_key);
    if (k.empty()) return {};
    if (k == "nav.prev") return qv::ui::GetString(lang, StringId::Gesture_Action_NavPrev);
    if (k == "nav.next") return qv::ui::GetString(lang, StringId::Gesture_Action_NavNext);
    if (k == "nav.first") return qv::ui::GetString(lang, StringId::Gesture_Action_NavFirst);
    if (k == "nav.last") return qv::ui::GetString(lang, StringId::Gesture_Action_NavLast);
    if (k == "view.zoom_100") return qv::ui::GetString(lang, StringId::Context_ActualSize);
    if (k == "view.fit" || k == "view.smart_zoom") return qv::ui::GetString(lang, StringId::Context_FitWindow);
    if (k == "transform.rotate_right") return qv::ui::GetString(lang, StringId::Context_RotateCW);
    if (k == "transform.rotate_left") return qv::ui::GetString(lang, StringId::Context_RotateCCW);
    if (k == "transform.flip_h") return qv::ui::GetString(lang, StringId::Context_FlipH);
    if (k == "transform.flip_v") return qv::ui::GetString(lang, StringId::Context_FlipV);
    if (k == "view.gallery") return qv::ui::GetString(lang, StringId::Context_HUDGallery);
    if (k == "view.filmstrip") return qv::ui::GetString(lang, StringId::Context_Filmstrip);
    if (k == "view.info" || k == "view.info_full") return qv::ui::GetString(lang, StringId::Context_FullInfoPanel);
    if (k == "view.info_lite") return qv::ui::GetString(lang, StringId::Context_LiteInfoPanel);
    if (k == "view.minimap") return qv::ui::GetString(lang, StringId::Context_Minimap);
    if (k == "view.fullscreen") return qv::ui::GetString(lang, StringId::Context_Fullscreen);
    if (k == "view.always_on_top") return qv::ui::GetString(lang, StringId::Context_AlwaysOnTop);
    if (k == "file.open") return qv::ui::GetString(lang, StringId::Context_Open);
    if (k == "file.copy_path") return qv::ui::GetString(lang, StringId::Context_CopyPath);
    if (k == "file.delete") return qv::ui::GetString(lang, StringId::Context_Delete);
    if (k == "sys.settings") return qv::ui::GetString(lang, StringId::Context_Settings);
    if (k == "sys.help") return qv::ui::GetString(lang, StringId::Gesture_Action_Help);
    return {};
}

std::string_view ViewerModalBridge::ResolveGestureIcon(std::string_view action_key) noexcept {
    const std::string_view k = NormalizeActionKey(action_key);
    if (k == "nav.prev" || k == "nav.first") return "anim.step_prev";
    if (k == "nav.next" || k == "nav.last") return "anim.step_next";
    if (k == "view.zoom_100") return "view.zoom_100";
    if (k == "view.fit" || k == "view.smart_zoom") return "view.fit";
    if (k == "transform.rotate_right") return "transform.rotate_right";
    if (k == "transform.rotate_left") return "transform.rotate_left";
    if (k == "transform.flip_h") return "transform.flip_h";
    if (k == "transform.flip_v") return "transform.flip_v";
    if (k == "view.gallery" || k == "view.filmstrip") return "view.gallery";
    if (k == "view.info" || k == "view.info_full" || k == "view.info_lite" || k == "sys.help") return "view.info";
    if (k == "view.minimap") return "view.minimap";
    if (k == "view.fullscreen") return "view.fullscreen";
    if (k == "view.always_on_top") return "view.pin";
    if (k == "file.open") return "file.open";
    if (k == "file.copy_path") return "file.copy";
    if (k == "file.delete") return "file.delete";
    if (k == "sys.settings") return "ui.settings";
    return {};
}

void ViewerModalBridge::UpdateGestureWheel(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                           const qv::core::InputResult& res,
                                           float raw_dpi_scale) noexcept {
    const auto& cfg = session.services_.config_store.Config();
    const uint32_t sector_count = (cfg.gesture_wheel_mode == 1) ? 8u : 4u;
    const auto lang = ui_bridge.ActiveLanguage();

    std::array<std::string_view, 8> labels{};
    std::array<std::string_view, 8> icons{};
    for (uint32_t i = 0u; i < sector_count; ++i) {
        const std::string_view act = LookupGestureAction(cfg, static_cast<int32_t>(i));
        labels[i] = ResolveGestureLabel(lang, act);
        icons[i] = ResolveGestureIcon(act);
    }

    const float cx_px = res.gesture_visual_center_x * raw_dpi_scale;
    const float cy_px = res.gesture_visual_center_y * raw_dpi_scale;
    const float dx_px = res.delta_x_dip * raw_dpi_scale;
    const float dy_px = res.delta_y_dip * raw_dpi_scale;
    ui_bridge.Root().GestureWheel().ShowOrUpdate(
        cx_px, cy_px, sector_count, res.gesture_sector,
        std::span<const std::string_view>(labels.data(), sector_count),
        std::span<const std::string_view>(icons.data(), sector_count),
        dx_px, dy_px);
    session.RenderCanvasGpu(false);
}

void ViewerModalBridge::HideGestureWheel(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept {
    if (ui_bridge.Root().GestureWheel().IsActive()) {
        ui_bridge.Root().GestureWheel().Hide();
        session.RenderCanvasGpu(false);
    }
}

void ViewerModalBridge::SyncImeAnchor(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept {
    if (!session.window_ || !session.services_.platform) return;
    qv::pal::ImeAnchor anchor{};
    if (active_text_field_ && active_text_field_->IsFocused()) {
        if (const auto* tok = ui_bridge.ActiveTokens()) {
            const auto ta = active_text_field_->ComputeImeAnchor(*tok);
            anchor.active = ta.active;
            anchor.caret_x_px = ta.caret_x_px;
            anchor.caret_y_px = ta.caret_y_px;
            anchor.line_h_px = ta.line_h_px;
        }
    }
    if (!has_sent_ime_anchor_ || !SameImeAnchor(anchor, last_ime_anchor_)) {
        has_sent_ime_anchor_ = true;
        last_ime_anchor_ = anchor;
        session.services_.platform->UpdateImeAnchor(session.window_->NativeHandle(), anchor);
    }
}

} // namespace qv::app
