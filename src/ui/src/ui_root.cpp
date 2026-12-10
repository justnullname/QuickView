#include "qv_ui/ui_root.h"
#include "qv_ui/widgets.h"

namespace qv::ui {

uint32_t GetUiLayerVersion() noexcept {
    return 70001u;
}

void UiRoot::SetExclusiveOverlayOpen(bool open, uint64_t now_ms, qv::core::InputArbiter* arbiter) noexcept {
    const bool was_open = exclusive_overlay_open_;
    exclusive_overlay_open_ = open;
    if (open) {
        toolbar_.ForceHide();
    } else if (was_open) {
        NotifyOverlayClosed(now_ms, arbiter);
    }
}

void UiRoot::NotifyOverlayClosed(uint64_t now_ms, qv::core::InputArbiter* arbiter) noexcept {
    if (arbiter) {
        arbiter->NotifyOverlayClosed(now_ms);
    }
}

bool UiRoot::Update(uint64_t now_ms,
                    float viewport_w_px,
                    float viewport_h_px,
                    float dpi_scale,
                    const ToolbarRuntimeState& tb_state,
                    const qv::core::CommandBus* cmd_bus) noexcept {
    ToolbarRuntimeState st = tb_state;
    if (exclusive_overlay_open_) st.exclusive_overlay_open = true;
    const bool tb_anim = toolbar_.Update(now_ms, viewport_w_px, viewport_h_px, dpi_scale, st, cmd_bus);
    const bool osd_active = osd_.Update(now_ms);
    return tb_anim || (osd_active && osd_.IsShowingTransient());
}

UiPointerOutcome UiRoot::HandlePointerMove(float x_px, float y_px, uint64_t now_ms,
                                           float viewport_w_px, float viewport_h_px, float dpi_scale,
                                           const ToolbarRuntimeState& tb_state,
                                           const qv::core::CommandBus* cmd_bus) noexcept {
    UiPointerOutcome out{};
    if (debug_hud_.IsVisible()) {
        const bool over_grid = debug_hud_.HitTestGridButton(x_px, y_px);
        if (over_grid != prev_grid_hovered_) {
            prev_grid_hovered_ = over_grid;
            debug_hud_.SetGridButtonHovered(over_grid);
            out.needs_redraw = true;
        }
        if (debug_hud_.HitTestCard(x_px, y_px)) {
            out.consumed = true;
        }
    }

    ToolbarRuntimeState st = tb_state;
    if (exclusive_overlay_open_) st.exclusive_overlay_open = true;
    const ToolbarAction ta = toolbar_.OnPointerMove(
        x_px, y_px, now_ms, viewport_w_px, viewport_h_px, dpi_scale, st, cmd_bus);
    out.consumed = out.consumed || ta.consumed;
    out.needs_redraw = out.needs_redraw || ta.needs_redraw;
    out.scrub_changed = ta.scrub_changed;
    out.scrub_ratio_01 = ta.scrub_ratio_01;
    return out;
}

UiPointerOutcome UiRoot::HandlePointerDown(float x_px, float y_px, uint64_t now_ms,
                                           float viewport_w_px, float viewport_h_px, float dpi_scale,
                                           const ToolbarRuntimeState& tb_state,
                                           qv::core::CommandBus* cmd_bus,
                                           const qv::core::CommandContext& cmd_ctx) noexcept {
    UiPointerOutcome out{};
    if (debug_hud_.IsVisible()) {
        if (debug_hud_.HitTestGridButton(x_px, y_px)) {
            debug_hud_.ToggleTileGrid();
            out.consumed = true;
            out.needs_redraw = true;
            out.toggled_tile_grid = true;
            return out;
        }
        if (debug_hud_.HitTestCard(x_px, y_px)) {
            out.consumed = true;
            return out;
        }
    }

    ToolbarRuntimeState st = tb_state;
    if (exclusive_overlay_open_) st.exclusive_overlay_open = true;
    const ToolbarAction ta = toolbar_.OnPointerDown(
        x_px, y_px, now_ms, viewport_w_px, viewport_h_px, dpi_scale, st, cmd_bus, cmd_ctx);
    out.consumed = ta.consumed;
    out.needs_redraw = ta.needs_redraw;
    out.scrub_changed = ta.scrub_changed;
    out.scrub_ratio_01 = ta.scrub_ratio_01;
    out.speed_changed = ta.speed_changed;
    out.new_speed = ta.new_speed;
    return out;
}

UiPointerOutcome UiRoot::HandlePointerUp(float x_px, float y_px, uint64_t now_ms,
                                         float viewport_w_px, float viewport_h_px, float dpi_scale,
                                         const ToolbarRuntimeState& tb_state,
                                         qv::core::CommandBus* cmd_bus,
                                         const qv::core::CommandContext& cmd_ctx) noexcept {
    UiPointerOutcome out{};
    ToolbarRuntimeState st = tb_state;
    if (exclusive_overlay_open_) st.exclusive_overlay_open = true;
    const ToolbarAction ta = toolbar_.OnPointerUp(
        x_px, y_px, now_ms, viewport_w_px, viewport_h_px, dpi_scale, st, cmd_bus, cmd_ctx);
    out.consumed = ta.consumed;
    out.needs_redraw = ta.needs_redraw;
    return out;
}

void UiRoot::HandlePointerLeave(uint64_t now_ms) noexcept {
    toolbar_.OnPointerLeave(now_ms);
    if (prev_grid_hovered_) {
        prev_grid_hovered_ = false;
        debug_hud_.SetGridButtonHovered(false);
    }
}

void UiRoot::HandleFocusLost(uint64_t now_ms, qv::core::InputArbiter* arbiter) noexcept {
    toolbar_.OnPointerLeave(now_ms);
    if (toolbar_.IsSpeedPopupOpen()) {
        toolbar_.SetSpeedPopupOpen(false);
        NotifyOverlayClosed(now_ms, arbiter);
    }
}

bool UiRoot::HasVisibleUi() const noexcept {
    return toolbar_.IsVisible() || osd_.IsVisible() || debug_hud_.IsVisible();
}

void UiRoot::Emit(qv::rhi::ISdfUiBatcher& batcher,
                  const qv::core::ThemePalette& palette,
                  float viewport_w_px,
                  float viewport_h_px,
                  float dpi_scale,
                  std::string_view locale_bcp47,
                  bool glass_enabled,
                  const ToolbarRuntimeState& tb_state,
                  const qv::core::CommandBus* cmd_bus,
                  const DebugHudSnapshot* hud_snap,
                  float surface_opacity_scale) noexcept {
    if (!HasVisibleUi() || viewport_w_px <= 1.0f || viewport_h_px <= 1.0f) {
        return; // Strictly 0 primitives / 0.00 ms GPU cost when hidden!
    }

    const UiTokens tokens = ResolveUiTokens(
        palette, dpi_scale, locale_bcp47, glass_enabled, surface_opacity_scale);
    ToolbarRuntimeState st = tb_state;
    if (exclusive_overlay_open_) st.exclusive_overlay_open = true;

    // Z-order 1: Bottom floating liquid-glass toolbar
    if (toolbar_.IsVisible()) {
        toolbar_.Emit(batcher, tokens, viewport_w_px, viewport_h_px, st, cmd_bus);
    }

    // Z-order 2: Liquid-glass OSD capsule
    Rect osd_rect{};
    if (osd_.IsVisible()) {
        osd_.Emit(batcher, tokens, viewport_w_px, viewport_h_px, toolbar_.IsVisible());
        osd_rect = osd_.LastPillRect();
    }

    // Z-order 3: F12 SolidUtility diagnostic HUD
    if (debug_hud_.IsVisible() && hud_snap) {
        debug_hud_.Emit(batcher, viewport_w_px, viewport_h_px, dpi_scale, *hud_snap);
    }

    // Z-order 4: Hover tooltip above all controls (with vertical OSD avoidance)
    Rect anchor{};
    std::string_view tip{};
    if (toolbar_.GetHoveredTooltip(anchor, tip)) {
        const Rect vp{0.0f, 0.0f, viewport_w_px, viewport_h_px};
        const Rect* avoid = osd_rect.Empty() ? nullptr : &osd_rect;
        widgets::DrawTooltip(batcher, tokens, anchor, vp, tip, toolbar_.Opacity(), avoid);
    }
}

} // namespace qv::ui
