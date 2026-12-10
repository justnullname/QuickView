#pragma once
#include "qv_core/command_bus.h"
#include "qv_core/input_arbiter.h"
#include "qv_core/theme_system.h"
#include "qv_core/types.h"
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/debug_hud.h"
#include "qv_ui/hud_osd.h"
#include "qv_ui/toolbar_view.h"
#include "qv_ui/ui_tokens.h"
#include <cstdint>
#include <string_view>

namespace qv::ui {

uint32_t GetUiLayerVersion() noexcept;

struct UiPointerOutcome {
    bool  consumed = false;
    bool  needs_redraw = false;
    bool  toggled_tile_grid = false;
    bool  scrub_changed = false;
    float scrub_ratio_01 = 0.0f;
    bool  speed_changed = false;
    float new_speed = 1.0f;
};

// Unified top-level pure C++23 UI root:
// - Owns visual draw order (Toolbar -> HudOsd -> DebugHud -> Tooltip)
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

    // Tracks modal/exclusive overlay open/close transitions and triggers 350ms guard on close.
    void SetExclusiveOverlayOpen(bool open, uint64_t now_ms, qv::core::InputArbiter* arbiter) noexcept;
    bool IsExclusiveOverlayOpen() const noexcept { return exclusive_overlay_open_; }

    // Explicitly notifies arbiter of any transient overlay/dialog dismissal (350ms guard).
    void NotifyOverlayClosed(uint64_t now_ms, qv::core::InputArbiter* arbiter) noexcept;

    // Steps toolbar & OSD animations; returns true if another frame tick is needed.
    bool Update(uint64_t now_ms,
                float viewport_w_px,
                float viewport_h_px,
                float dpi_scale,
                const ToolbarRuntimeState& tb_state,
                const qv::core::CommandBus* cmd_bus) noexcept;

    UiPointerOutcome HandlePointerMove(float x_px, float y_px, uint64_t now_ms,
                                       float viewport_w_px, float viewport_h_px, float dpi_scale,
                                       const ToolbarRuntimeState& tb_state,
                                       const qv::core::CommandBus* cmd_bus) noexcept;

    UiPointerOutcome HandlePointerDown(float x_px, float y_px, uint64_t now_ms,
                                       float viewport_w_px, float viewport_h_px, float dpi_scale,
                                       const ToolbarRuntimeState& tb_state,
                                       qv::core::CommandBus* cmd_bus,
                                       const qv::core::CommandContext& cmd_ctx) noexcept;

    UiPointerOutcome HandlePointerUp(float x_px, float y_px, uint64_t now_ms,
                                     float viewport_w_px, float viewport_h_px, float dpi_scale,
                                     const ToolbarRuntimeState& tb_state,
                                     qv::core::CommandBus* cmd_bus,
                                     const qv::core::CommandContext& cmd_ctx) noexcept;

    void HandlePointerLeave(uint64_t now_ms) noexcept;
    void HandleFocusLost(uint64_t now_ms, qv::core::InputArbiter* arbiter) noexcept;

    // Returns true if any UI element will emit primitives/text this frame.
    bool HasVisibleUi() const noexcept;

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
              float surface_opacity_scale = 1.0f) noexcept;

private:
    ToolbarView toolbar_{};
    HudOsd      osd_{};
    DebugHud    debug_hud_{};
    bool        exclusive_overlay_open_ = false;
    bool        prev_grid_hovered_ = false;
};

} // namespace qv::ui
