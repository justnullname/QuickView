#pragma once
#include "qv_core/config_store.h"
#include "qv_core/input_arbiter.h"
#include "qv_pal/platform.h"
#include "qv_ui/i18n_strings.h"
#include <cstdint>
#include <string_view>

namespace qv::ui {
class TextField;
}

namespace qv::app {

class ViewerSession;
class ViewerUiBridge;

// Bridges F1 online web documentation launch, GPU SDF GestureWheelView,
// and dynamic Win32 IME / active TextField focus anchor without bloating
// viewer_ui_bridge.cpp or viewer_input_router.cpp.
class ViewerModalBridge {
public:
    // TODO: update to dedicated web documentation URL once published.
    static constexpr std::string_view kOnlineHelpUrl = "https://justnullname.github.io/QuickView/";

    void RegisterCommands(ViewerSession& session, ViewerUiBridge& ui_bridge);

    // Optional hook for Settings search / inline numeric editors to bind the currently active TextField.
    void SetActiveTextField(qv::ui::TextField* field) noexcept { active_text_field_ = field; }
    qv::ui::TextField* ActiveTextField() const noexcept { return active_text_field_; }
    bool IsTextInputFocused() const noexcept;

    // Forwards live IME pre-edit string from Win32 WM_IME_COMPOSITION to active TextField.
    void HandleImeComposition(ViewerSession& session, ViewerUiBridge& ui_bridge,
                              std::string_view comp_utf8, uint32_t cursor_utf8_bytes) noexcept;

    // Handles Esc gesture cancel, F1 online help, modal keyboard interception, and TextField input.
    // Returns true if the event was consumed and should not reach canvas/input_arbiter.
    bool HandleInput(ViewerSession& session, ViewerUiBridge& ui_bridge,
                     const qv::core::InputEvent& ev, uint64_t now_ms) noexcept;

    // Updates or hides the GPU SDF radial gesture wheel from InputArbiter outcome.
    void UpdateGestureWheel(ViewerSession& session, ViewerUiBridge& ui_bridge,
                            const qv::core::InputResult& res, float raw_dpi_scale) noexcept;
    void HideGestureWheel(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;

    // Syncs active TextField caret coordinates to dynamic imm32.dll (deduplicated).
    void SyncImeAnchor(ViewerSession& session, ViewerUiBridge& ui_bridge) noexcept;

    // Shared helpers used by both GestureWheelView and ViewerInputRouter::CommitGestureSector.
    static std::string_view LookupGestureAction(const qv::core::AppConfig& cfg, int32_t sector) noexcept;
    static std::string_view ResolveGestureLabel(qv::ui::Language lang, std::string_view action_key) noexcept;
    static std::string_view ResolveGestureIcon(std::string_view action_key) noexcept;

    void OpenOnlineHelp(ViewerSession& session, ViewerUiBridge& ui_bridge, uint64_t now_ms) noexcept;

private:
    qv::ui::TextField* active_text_field_ = nullptr;
    qv::pal::ImeAnchor last_ime_anchor_{};
    bool               has_sent_ime_anchor_ = false;
};

} // namespace qv::app
