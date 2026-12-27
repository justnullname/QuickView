#pragma once
#include "qv_core/input_arbiter.h"
#include "qv_ui/settings_view.h"
#include <cstdint>

namespace qv::app {

class ViewerSession;
class ViewerUiBridge;

// Bridges SettingsView modal island with ConfigStore hot-reload, dynamic Win32 IME,
// ConfirmDialogView reset confirmation, and dynamic comdlg32 portable JSON import/export.
class ViewerSettingsBridge {
public:
    static constexpr std::string_view kGithubUrl = "https://github.com/justnullname/QuickView";

    void RegisterCommands(ViewerSession& session, ViewerUiBridge& ui_bridge);
    void ToggleSettings(ViewerSession& session, ViewerUiBridge& ui_bridge, uint64_t now_ms) noexcept;
    void OpenSettings(ViewerSession& session, ViewerUiBridge& ui_bridge, uint64_t now_ms,
                      qv::ui::SettingsSection sec = qv::ui::SettingsSection::General) noexcept;
    void CloseSettings(ViewerSession& session, ViewerUiBridge& ui_bridge, uint64_t now_ms) noexcept;

    // Intercepts pointer/wheel/key/char events while SettingsView is open (and Ctrl+, toggle).
    // Returns true when event was consumed and must not fall through to canvas/arbiter.
    bool HandleInput(ViewerSession& session, ViewerUiBridge& ui_bridge,
                     const qv::core::InputEvent& ev, uint64_t now_ms) noexcept;

    void ApplyAction(ViewerSession& session, ViewerUiBridge& ui_bridge,
                     qv::ui::SettingsActionId action_id, uint64_t now_ms) noexcept;

    void RefreshAffectedSubsystems(ViewerSession& session, ViewerUiBridge& ui_bridge,
                                   uint32_t domain_mask) noexcept;

private:
    struct ResetConfirmCtx {
        ViewerSession*  session = nullptr;
        ViewerUiBridge* ui = nullptr;
    };

    void SyncActiveTextField(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;
    void HandleExportConfig(ViewerSession& session, ViewerUiBridge& ui_bridge, uint64_t now_ms) noexcept;
    void HandleImportConfig(ViewerSession& session, ViewerUiBridge& ui_bridge, uint64_t now_ms) noexcept;
    void HandleResetAllPrompt(ViewerSession& session, ViewerUiBridge& ui_bridge, uint64_t now_ms) noexcept;

    ResetConfirmCtx reset_ctx_{};
};

} // namespace qv::app
