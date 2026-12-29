#pragma once
#include "qv_core/command_bus.h"
#include "qv_core/input_arbiter.h"
#include "qv_core/theme_system.h"
#include "qv_core/types.h"
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/canvas_overlay.h"
#include "qv_ui/debug_hud.h"
#include "qv_ui/gallery_view.h"
#include "qv_ui/gesture_wheel_view.h"
#include "qv_ui/hud_osd.h"
#include "qv_ui/info_panel.h"
#include "qv_ui/minimap_view.h"
#include "qv_ui/modal_views.h"
#include "qv_ui/settings_view.h"
#include "qv_ui/toolbar_view.h"
#include "qv_ui/ui_tokens.h"
#include "qv_ui/window_controls_view.h"
#include <cstdint>
#include <string>
#include <string_view>

namespace qv::ui {

uint32_t GetUiLayerVersion() noexcept;

struct UiPanelsContext {
    const InfoPanelData*       info = nullptr;
    const MinimapInput*        minimap = nullptr;
    const GalleryDataSource*   gallery = nullptr;
    const qv::core::AppConfig* settings_cfg = nullptr;
};

struct UiPointerOutcome {
    bool        consumed = false;
    bool        needs_redraw = false;
    bool        toggled_tile_grid = false;
    bool        scrub_changed = false;
    float       scrub_ratio_01 = 0.0f;
    bool        speed_changed = false;
    float       new_speed = 1.0f;
    bool        pan_changed = false;
    float       new_pan_x_px = 0.0f;
    float       new_pan_y_px = 0.0f;
    bool        allow_window_drag = false;
    int32_t     gallery_open_index = -1;
    bool        info_dock_changed = false;
    uint8_t     info_align_x = 0;
    uint8_t     info_align_y = 0;
    float       info_offset_x_dp = 16.0f;
    float       info_offset_y_dp = 32.0f;
    bool                  minimap_closed = false;
    bool                  minimap_dock_changed = false;
    WindowControlButton   win_ctrl_action = WindowControlButton::None;
    qv::core::CursorShape cursor = qv::core::CursorShape::Default;
    std::string           copy_text_utf8;
    std::string           copy_osd_utf8;
    std::string           open_url_utf8;
};

// Unified top-level pure C++23 UI root:
// - Owns visual draw order (Gallery -> Minimap -> InfoPanel -> Toolbar -> HudOsd -> DebugHud -> Tooltip)
// - Routes hit-testing, hover/press/capture state, and tooltips
// - Enforces the 350ms post-overlay click-through guard via InputArbiter::NotifyOverlayClosed
class UiRoot {
public:
    ToolbarView& Toolbar() noexcept { return toolbar_; }
    const ToolbarView& Toolbar() const noexcept { return toolbar_; }

    HudOsd& Osd() noexcept { return osd_; }
    const HudOsd& Osd() const noexcept { return osd_; }

    DebugHud& Hud() noexcept { return debug_hud_; }
    const DebugHud& Hud() const noexcept { return debug_hud_; }

    InfoPanel& Info() noexcept { return info_panel_; }
    const InfoPanel& Info() const noexcept { return info_panel_; }

    MinimapView& Minimap() noexcept { return minimap_; }
    const MinimapView& Minimap() const noexcept { return minimap_; }

    GalleryView& Gallery() noexcept { return gallery_; }
    const GalleryView& Gallery() const noexcept { return gallery_; }

    GestureWheelView& GestureWheel() noexcept { return gesture_wheel_; }
    const GestureWheelView& GestureWheel() const noexcept { return gesture_wheel_; }

    ConfirmDialogView& ConfirmDialog() noexcept { return confirm_dialog_; }
    const ConfirmDialogView& ConfirmDialog() const noexcept { return confirm_dialog_; }

    SettingsView& Settings() noexcept { return settings_; }
    const SettingsView& Settings() const noexcept { return settings_; }

    WindowControlsView& WindowControls() noexcept { return win_controls_; }
    const WindowControlsView& WindowControls() const noexcept { return win_controls_; }

    CanvasOverlayView& Overlay() noexcept { return overlay_; }
    const CanvasOverlayView& Overlay() const noexcept { return overlay_; }

    void OpenConfirmDialog(const ConfirmDialogView::OpenDesc& desc, uint64_t now_ms,
                           qv::core::InputArbiter* arbiter);
    void SyncModalOverlayState(uint64_t now_ms, qv::core::InputArbiter* arbiter) noexcept;

    // Tracks modal/exclusive overlay open/close transitions and triggers 350ms guard on close.
    void SetExclusiveOverlayOpen(bool open, uint64_t now_ms, qv::core::InputArbiter* arbiter) noexcept;
    bool IsExclusiveOverlayOpen() const noexcept { return exclusive_overlay_open_; }

    // Explicitly notifies arbiter of any transient overlay/dialog dismissal (350ms guard).
    void NotifyOverlayClosed(uint64_t now_ms, qv::core::InputArbiter* arbiter) noexcept;

    // Steps toolbar, OSD, and gallery/filmstrip animations; returns true if another frame tick is needed.
    bool Update(uint64_t now_ms,
                float viewport_w_px,
                float viewport_h_px,
                float dpi_scale,
                const ToolbarRuntimeState& tb_state,
                const qv::core::CommandBus* cmd_bus,
                const UiPanelsContext* panels = nullptr) noexcept;

    UiPointerOutcome HandlePointerMove(float x_px, float y_px, uint64_t now_ms,
                                       float viewport_w_px, float viewport_h_px, float dpi_scale,
                                       const ToolbarRuntimeState& tb_state,
                                       const qv::core::CommandBus* cmd_bus,
                                       const UiPanelsContext* panels = nullptr,
                                       qv::core::InputArbiter* arbiter = nullptr,
                                       float raw_dpi_scale = 0.0f) noexcept;

    UiPointerOutcome HandlePointerDown(float x_px, float y_px, uint64_t now_ms,
                                       float viewport_w_px, float viewport_h_px, float dpi_scale,
                                       const ToolbarRuntimeState& tb_state,
                                       qv::core::CommandBus* cmd_bus,
                                       const qv::core::CommandContext& cmd_ctx,
                                       const UiPanelsContext* panels = nullptr,
                                       qv::core::InputArbiter* arbiter = nullptr,
                                       bool ctrl_down = false,
                                       bool shift_down = false,
                                       bool is_double_click = false,
                                       float raw_dpi_scale = 0.0f) noexcept;

    UiPointerOutcome HandlePointerUp(float x_px, float y_px, uint64_t now_ms,
                                     float viewport_w_px, float viewport_h_px, float dpi_scale,
                                     const ToolbarRuntimeState& tb_state,
                                     qv::core::CommandBus* cmd_bus,
                                     const qv::core::CommandContext& cmd_ctx,
                                     const UiPanelsContext* panels = nullptr,
                                     float raw_dpi_scale = 0.0f,
                                     qv::core::InputArbiter* arbiter = nullptr) noexcept;

    UiPointerOutcome HandleWheel(float x_px, float y_px, float delta_x, float delta_y, uint64_t now_ms,
                                 float viewport_w_px, float viewport_h_px, float dpi_scale,
                                 const UiPanelsContext* panels = nullptr,
                                 uint8_t mods = 0u) noexcept;

    UiPointerOutcome HandleKeyDown(uint32_t vk_code, uint64_t now_ms,
                                   float viewport_w_px, float viewport_h_px, float dpi_scale,
                                   const UiPanelsContext* panels = nullptr,
                                   qv::core::InputArbiter* arbiter = nullptr) noexcept;

    void HandlePointerLeave(uint64_t now_ms) noexcept;
    void HandleFocusLost(uint64_t now_ms, qv::core::InputArbiter* arbiter) noexcept;

    // Returns true if any UI element will emit primitives/text this frame.
    bool HasVisibleUi(const UiPanelsContext* panels = nullptr, float dpi_scale = 1.0f) const noexcept;

    // Emits all visible UI layers using pre-resolved config-driven UiTokens.
    void EmitWithTokens(qv::rhi::ISdfUiBatcher& batcher,
                        const UiTokens& tokens,
                        float viewport_w_px,
                        float viewport_h_px,
                        const ToolbarRuntimeState& tb_state,
                        const qv::core::CommandBus* cmd_bus,
                        const DebugHudSnapshot* hud_snap,
                        const UiPanelsContext* panels = nullptr) noexcept;

    // Emits all visible UI layers in strict z-order; emits 0 primitives when everything is hidden.
    void Emit(qv::rhi::ISdfUiBatcher& batcher,
              const qv::core::ThemePalette& palette,
              float viewport_w_px,
              float viewport_h_px,
              float dpi_scale,
              std::string_view locale_bcp47,
              bool glass_enabled,
              const ToolbarRuntimeState& tb_state,
              const qv::core::CommandBus* cmd_bus,
              const DebugHudSnapshot* hud_snap,
              float surface_opacity_scale = 1.0f,
              const UiPanelsContext* panels = nullptr) noexcept;

private:
    float ComputeTopInsetPx(float vp_w, float vp_h, float dpi, const UiPanelsContext* panels) const noexcept;

    ToolbarView       toolbar_{};
    HudOsd            osd_{};
    DebugHud          debug_hud_{};
    InfoPanel         info_panel_{};
    MinimapView       minimap_{};
    GalleryView       gallery_{};
    GestureWheelView  gesture_wheel_{};
    ConfirmDialogView  confirm_dialog_{};
    SettingsView       settings_{};
    WindowControlsView win_controls_{};
    CanvasOverlayView  overlay_{};
    uint64_t           overlay_now_ms_ = 0u;
    bool              exclusive_overlay_open_ = false;
    bool              prev_grid_hovered_ = false;
};

} // namespace qv::ui
