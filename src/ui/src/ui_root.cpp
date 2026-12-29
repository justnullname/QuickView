#include "qv_ui/ui_root.h"
#include "qv_ui/widgets.h"

namespace qv::ui {

uint32_t GetUiLayerVersion() noexcept {
    return 70002u;
}

float UiRoot::ComputeTopInsetPx(float vp_w, float vp_h, float dpi, const UiPanelsContext* panels) const noexcept {
    if (!gallery_.IsFilmstrip()) return 0.0f;
    const uint32_t iw = (panels && panels->gallery) ? panels->gallery->main_img_oriented_w : 0u;
    const uint32_t ih = (panels && panels->gallery) ? panels->gallery->main_img_oriented_h : 0u;
    return gallery_.FilmstripHeightPx(vp_w, vp_h, dpi, iw, ih);
}

void UiRoot::SetExclusiveOverlayOpen(bool open, uint64_t now_ms, qv::core::InputArbiter* arbiter) noexcept {
    const bool was_open = exclusive_overlay_open_;
    exclusive_overlay_open_ = open;
    if (open) {
        toolbar_.ForceHide();
        info_panel_.CancelDrag();
        minimap_.CancelDrag();
        gallery_.CancelDrag();
        gallery_.SetModalSuspended(true, false, -1, now_ms, FilmstripSuspendReason::Overlay);
    } else if (was_open) {
        gallery_.SetModalSuspended(false, gallery_.Config().always_show_filmstrip,
                                   gallery_.SelectedIndex(), now_ms, FilmstripSuspendReason::Overlay);
        NotifyOverlayClosed(now_ms, arbiter);
    }
}

void UiRoot::SyncModalOverlayState(uint64_t now_ms, qv::core::InputArbiter* arbiter) noexcept {
    const bool any_modal = confirm_dialog_.IsOpen() || settings_.IsOpen();
    if (any_modal != exclusive_overlay_open_) {
        SetExclusiveOverlayOpen(any_modal, now_ms, arbiter);
    }
}

void UiRoot::OpenConfirmDialog(const ConfirmDialogView::OpenDesc& desc, uint64_t now_ms,
                               qv::core::InputArbiter* arbiter) {
    confirm_dialog_.Open(desc);
    SyncModalOverlayState(now_ms, arbiter);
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
                    const qv::core::CommandBus* cmd_bus,
                    const UiPanelsContext* panels) noexcept {
    overlay_now_ms_ = now_ms;
    bool gal_tick = false;
    if (panels && panels->gallery) {
        gal_tick = gallery_.Update(now_ms, viewport_w_px, viewport_h_px, dpi_scale, *panels->gallery);
    }
    ToolbarRuntimeState st = tb_state;
    if (exclusive_overlay_open_ || gallery_.IsFullGrid()) st.exclusive_overlay_open = true;
    const bool wc_tick = win_controls_.Update(
        now_ms, viewport_w_px, dpi_scale, st.exclusive_overlay_open, st.ui_animations_enabled);
    const bool tb_anim = toolbar_.Update(now_ms, viewport_w_px, viewport_h_px, dpi_scale, st, cmd_bus);
    const bool settings_anim = settings_.Update(now_ms, dpi_scale, st.ui_animations_enabled);
    const bool osd_active = osd_.Update(now_ms);
    return gal_tick || wc_tick || tb_anim || settings_anim || (osd_active && osd_.IsShowingTransient()) || overlay_.ShouldShowScanStrip(now_ms);
}

UiPointerOutcome UiRoot::HandlePointerMove(float x_px, float y_px, uint64_t now_ms,
                                           float viewport_w_px, float viewport_h_px, float dpi_scale,
                                           const ToolbarRuntimeState& tb_state,
                                           const qv::core::CommandBus* cmd_bus,
                                           const UiPanelsContext* panels,
                                           qv::core::InputArbiter* arbiter,
                                           float raw_dpi_scale) noexcept {
    UiPointerOutcome out{};
    if (confirm_dialog_.IsOpen()) {
        const auto ma = confirm_dialog_.OnPointerMove(x_px, y_px, viewport_w_px, viewport_h_px, dpi_scale);
        out.consumed = ma.consumed;
        out.needs_redraw = ma.needs_redraw;
        return out;
    }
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

    const bool wc_hidden = exclusive_overlay_open_ || gallery_.IsFullGrid();
    const auto wc_act = win_controls_.OnPointerMove(
        x_px, y_px, now_ms, viewport_w_px, dpi_scale, wc_hidden, tb_state.ui_animations_enabled);
    out.needs_redraw = out.needs_redraw || wc_act.needs_redraw;
    if (wc_act.consumed) {
        out.consumed = true;
        out.cursor = qv::core::CursorShape::Default;
        if (win_controls_.PressedButton() != WindowControlButton::None) return out;
    }

    if (panels && panels->gallery) {
        const auto ga = gallery_.OnPointerMove(x_px, y_px, now_ms, viewport_w_px, viewport_h_px, dpi_scale, *panels->gallery);
        if (ga.closed_overlay) NotifyOverlayClosed(now_ms, arbiter);
        out.needs_redraw = out.needs_redraw || ga.needs_redraw;
        if (ga.consumed) {
            out.consumed = true;
            if (!wc_act.consumed) out.cursor = ga.cursor;
            if (gallery_.IsFullGrid()) return out;
        }
    }

    const float top_inset = ComputeTopInsetPx(viewport_w_px, viewport_h_px, dpi_scale, panels);
    if (!exclusive_overlay_open_ && !gallery_.IsFullGrid() && panels && panels->info && !minimap_.IsDragging()) {
        if (info_panel_.UpdateHotspotAvoidance(x_px, y_px, gallery_.IsTopHotspotActive(),
                                               viewport_w_px, viewport_h_px, dpi_scale, top_inset, *panels->info, raw_dpi_scale)) {
            out.needs_redraw = true;
        }
        const auto ia = info_panel_.OnPointerMove(x_px, y_px, viewport_w_px, viewport_h_px, dpi_scale, top_inset, *panels->info, raw_dpi_scale);
        out.needs_redraw = out.needs_redraw || ia.needs_redraw;
        if (ia.consumed) {
            out.consumed = true;
            out.cursor = ia.cursor;
        }
    }

    if (!gallery_.IsFullGrid() && panels && panels->minimap) {
        MinimapInput mi = *panels->minimap;
        mi.top_inset_px = top_inset;
        mi.suppressed_by_overlay = mi.suppressed_by_overlay || exclusive_overlay_open_;
        const auto ma = minimap_.OnPointerMove(x_px, y_px, mi, dpi_scale);
        out.needs_redraw = out.needs_redraw || ma.needs_redraw;
        if (ma.pan_changed) {
            out.pan_changed = true;
            out.new_pan_x_px = ma.new_pan_x_px;
            out.new_pan_y_px = ma.new_pan_y_px;
        }
        if (ma.consumed) {
            if (!out.consumed || minimap_.IsDragging()) {
                out.cursor = ma.cursor;
            }
            out.consumed = true;
        }
    }

    ToolbarRuntimeState st = tb_state;
    if (exclusive_overlay_open_ || gallery_.IsFullGrid()) st.exclusive_overlay_open = true;
    const ToolbarAction ta = toolbar_.OnPointerMove(
        x_px, y_px, now_ms, viewport_w_px, viewport_h_px, dpi_scale, st, cmd_bus);
    out.consumed = out.consumed || ta.consumed;
    out.needs_redraw = out.needs_redraw || ta.needs_redraw;
    if (ta.consumed && !minimap_.IsDragging()) {
        out.cursor = qv::core::CursorShape::Default;
    }
    out.scrub_changed = ta.scrub_changed;
    out.scrub_ratio_01 = ta.scrub_ratio_01;
    return out;
}

UiPointerOutcome UiRoot::HandlePointerDown(float x_px, float y_px, uint64_t now_ms,
                                           float viewport_w_px, float viewport_h_px, float dpi_scale,
                                           const ToolbarRuntimeState& tb_state,
                                           qv::core::CommandBus* cmd_bus,
                                           const qv::core::CommandContext& cmd_ctx,
                                           const UiPanelsContext* panels,
                                           qv::core::InputArbiter* arbiter,
                                           bool ctrl_down,
                                           bool shift_down,
                                           bool is_double_click,
                                           float raw_dpi_scale) noexcept {
    UiPointerOutcome out{};
    if (confirm_dialog_.IsOpen()) {
        const auto ma = confirm_dialog_.OnPointerDown(x_px, y_px, viewport_w_px, viewport_h_px, dpi_scale);
        if (ma.closed) SyncModalOverlayState(now_ms, arbiter);
        out.consumed = ma.consumed;
        out.needs_redraw = ma.needs_redraw;
        return out;
    }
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

    if (gallery_.IsFullGrid() && panels && panels->gallery) {
        const auto ga = gallery_.OnPointerDown(
            x_px, y_px, now_ms, ctrl_down, shift_down, is_double_click,
            viewport_w_px, viewport_h_px, dpi_scale, *panels->gallery);
        if (ga.closed_overlay) NotifyOverlayClosed(now_ms, arbiter);
        out.consumed = ga.consumed;
        out.needs_redraw = ga.needs_redraw;
        out.allow_window_drag = ga.allow_window_drag;
        out.gallery_open_index = ga.open_index;
        return out;
    }

    ToolbarRuntimeState st = tb_state;
    if (exclusive_overlay_open_) st.exclusive_overlay_open = true;
    const auto wc_down = win_controls_.OnPointerDown(
        x_px, y_px, now_ms, viewport_w_px, dpi_scale, exclusive_overlay_open_);
    if (wc_down.consumed) {
        out.consumed = true;
        out.needs_redraw = wc_down.needs_redraw;
        return out;
    }
    const ToolbarAction ta = toolbar_.OnPointerDown(
        x_px, y_px, now_ms, viewport_w_px, viewport_h_px, dpi_scale, st, cmd_bus, cmd_ctx);
    if (ta.consumed) {
        out.consumed = true;
        out.needs_redraw = ta.needs_redraw;
        out.scrub_changed = ta.scrub_changed;
        out.scrub_ratio_01 = ta.scrub_ratio_01;
        out.speed_changed = ta.speed_changed;
        out.new_speed = ta.new_speed;
        return out;
    }

    const float top_inset = ComputeTopInsetPx(viewport_w_px, viewport_h_px, dpi_scale, panels);
    if (!exclusive_overlay_open_ && !gallery_.IsFullGrid() && panels && panels->info) {
        const auto ia = info_panel_.OnPointerDown(
            x_px, y_px, viewport_w_px, viewport_h_px, dpi_scale, top_inset, *panels->info, raw_dpi_scale);
        if (ia.closed_panel) NotifyOverlayClosed(now_ms, arbiter);
        if (ia.consumed) {
            out.consumed = true;
            out.needs_redraw = ia.needs_redraw;
            return out;
        }
    }

    if (panels && panels->minimap) {
        MinimapInput mi = *panels->minimap;
        mi.top_inset_px = top_inset;
        mi.suppressed_by_overlay = mi.suppressed_by_overlay || exclusive_overlay_open_;
        const auto ma = minimap_.OnPointerDown(x_px, y_px, mi, dpi_scale);
        if (ma.closed_minimap) NotifyOverlayClosed(now_ms, arbiter);
        if (ma.consumed) {
            out.consumed = true;
            out.needs_redraw = ma.needs_redraw;
            out.minimap_closed = ma.closed_minimap;
            out.pan_changed = ma.pan_changed;
            out.new_pan_x_px = ma.new_pan_x_px;
            out.new_pan_y_px = ma.new_pan_y_px;
            out.cursor = ma.cursor;
            return out;
        }
    }

    if (panels && panels->gallery) {
        const auto ga = gallery_.OnPointerDown(
            x_px, y_px, now_ms, ctrl_down, shift_down, is_double_click,
            viewport_w_px, viewport_h_px, dpi_scale, *panels->gallery);
        if (ga.closed_overlay) NotifyOverlayClosed(now_ms, arbiter);
        if (ga.consumed) {
            out.consumed = true;
            out.needs_redraw = ga.needs_redraw;
            out.gallery_open_index = ga.open_index;
            return out;
        }
    }

    return out;
}

UiPointerOutcome UiRoot::HandlePointerUp(float x_px, float y_px, uint64_t now_ms,
                                         float viewport_w_px, float viewport_h_px, float dpi_scale,
                                         const ToolbarRuntimeState& tb_state,
                                         qv::core::CommandBus* cmd_bus,
                                         const qv::core::CommandContext& cmd_ctx,
                                         const UiPanelsContext* panels,
                                         float raw_dpi_scale,
                                         qv::core::InputArbiter* arbiter) noexcept {
    UiPointerOutcome out{};
    if (confirm_dialog_.IsOpen()) {
        out.consumed = true;
        return out;
    }
    if (win_controls_.PressedButton() != WindowControlButton::None) {
        const auto wc_up = win_controls_.OnPointerUp(
            x_px, y_px, now_ms, viewport_w_px, dpi_scale, exclusive_overlay_open_ || gallery_.IsFullGrid());
        out.consumed = wc_up.consumed;
        out.needs_redraw = wc_up.needs_redraw;
        out.win_ctrl_action = wc_up.action;
        return out;
    }
    const float top_inset = ComputeTopInsetPx(viewport_w_px, viewport_h_px, dpi_scale, panels);

    const auto ia = info_panel_.OnPointerUp(x_px, y_px, viewport_w_px, viewport_h_px, dpi_scale, top_inset, raw_dpi_scale);
    if (ia.consumed) {
        out.consumed = true;
        out.needs_redraw = ia.needs_redraw;
        out.info_dock_changed = ia.dock_changed;
        out.info_align_x = ia.new_align_x;
        out.info_align_y = ia.new_align_y;
        out.info_offset_x_dp = ia.new_offset_x_dp;
        out.info_offset_y_dp = ia.new_offset_y_dp;
        out.copy_text_utf8 = ia.copy_text_utf8;
        out.copy_osd_utf8 = ia.copy_osd_utf8;
        out.open_url_utf8 = ia.open_url_utf8;
        return out;
    }

    const auto ma = minimap_.OnPointerUp();
    if (ma.consumed) {
        out.consumed = true;
        out.needs_redraw = ma.needs_redraw;
        out.minimap_dock_changed = ma.dock_changed;
        return out;
    }

    if (panels && panels->gallery) {
        const auto ga = gallery_.OnPointerUp(x_px, y_px, now_ms, viewport_w_px, viewport_h_px, dpi_scale, *panels->gallery);
        if (ga.closed_overlay) NotifyOverlayClosed(now_ms, arbiter);
        if (ga.consumed) {
            out.consumed = true;
            out.needs_redraw = ga.needs_redraw;
            out.gallery_open_index = ga.open_index;
            return out;
        }
    }

    ToolbarRuntimeState st = tb_state;
    if (exclusive_overlay_open_ || gallery_.IsFullGrid()) st.exclusive_overlay_open = true;
    const ToolbarAction ta = toolbar_.OnPointerUp(
        x_px, y_px, now_ms, viewport_w_px, viewport_h_px, dpi_scale, st, cmd_bus, cmd_ctx);
    out.consumed = ta.consumed;
    out.needs_redraw = ta.needs_redraw;
    return out;
}

UiPointerOutcome UiRoot::HandleWheel(float x_px, float y_px, float delta_x, float delta_y, uint64_t now_ms,
                                     float viewport_w_px, float viewport_h_px, float dpi_scale,
                                     const UiPanelsContext* panels, uint8_t mods) noexcept {
    UiPointerOutcome out{};
    if (confirm_dialog_.IsOpen()) {
        out.consumed = true;
        return out;
    }
    if (panels && panels->gallery) {
        const auto ga = gallery_.OnWheel(x_px, y_px, delta_y, now_ms, viewport_w_px, viewport_h_px, dpi_scale, *panels->gallery, mods);
        if (ga.consumed) {
            out.consumed = true;
            out.needs_redraw = ga.needs_redraw;
            return out;
        }
    }
    if (!gallery_.IsFullGrid() && panels && panels->minimap) {
        MinimapInput mi = *panels->minimap;
        mi.top_inset_px = ComputeTopInsetPx(viewport_w_px, viewport_h_px, dpi_scale, panels);
        mi.suppressed_by_overlay = mi.suppressed_by_overlay || exclusive_overlay_open_;
        const auto ma = minimap_.OnWheel(x_px, y_px, delta_x, delta_y, mi, dpi_scale, mods);
        if (ma.consumed) {
            out.consumed = true;
            out.needs_redraw = ma.needs_redraw;
            out.pan_changed = ma.pan_changed;
            out.new_pan_x_px = ma.new_pan_x_px;
            out.new_pan_y_px = ma.new_pan_y_px;
            return out;
        }
    }
    return out;
}

UiPointerOutcome UiRoot::HandleKeyDown(uint32_t vk_code, uint64_t now_ms,
                                       float viewport_w_px, float viewport_h_px, float dpi_scale,
                                       const UiPanelsContext* panels,
                                       qv::core::InputArbiter* arbiter) noexcept {
    UiPointerOutcome out{};
    if (confirm_dialog_.IsOpen()) {
        const auto ma = confirm_dialog_.OnKeyDown(vk_code);
        if (ma.closed) SyncModalOverlayState(now_ms, arbiter);
        out.consumed = ma.consumed;
        out.needs_redraw = ma.needs_redraw;
        return out;
    }
    if (panels && panels->gallery) {
        const auto ga = gallery_.OnKeyDown(vk_code, now_ms, viewport_w_px, viewport_h_px, dpi_scale, *panels->gallery);
        if (ga.closed_overlay) NotifyOverlayClosed(now_ms, arbiter);
        out.consumed = ga.consumed;
        out.needs_redraw = ga.needs_redraw;
        out.gallery_open_index = ga.open_index;
    }
    return out;
}

void UiRoot::HandlePointerLeave(uint64_t now_ms) noexcept {
    toolbar_.OnPointerLeave(now_ms);
    win_controls_.OnPointerLeave(now_ms);
    info_panel_.OnPointerLeave();
    minimap_.OnPointerLeave();
    gallery_.OnPointerLeave(now_ms);
    confirm_dialog_.OnPointerLeave();
    (void)overlay_.OnPointerLeave();
    if (prev_grid_hovered_) {
        prev_grid_hovered_ = false;
        debug_hud_.SetGridButtonHovered(false);
    }
}

void UiRoot::HandleFocusLost(uint64_t now_ms, qv::core::InputArbiter* arbiter) noexcept {
    info_panel_.CancelDrag();
    minimap_.CancelDrag();
    gallery_.CancelDrag();
    gesture_wheel_.Hide();
    HandlePointerLeave(now_ms);
    if (toolbar_.IsSpeedPopupOpen()) {
        toolbar_.SetSpeedPopupOpen(false);
        NotifyOverlayClosed(now_ms, arbiter);
    }
}

bool UiRoot::HasVisibleUi(const UiPanelsContext* panels, float dpi_scale) const noexcept {
    const bool info_vis = info_panel_.IsVisible() && !exclusive_overlay_open_ && !gallery_.IsFullGrid();
    const bool wc_vis = !exclusive_overlay_open_ && !gallery_.IsFullGrid() && win_controls_.IsVisible();
    if (toolbar_.IsVisible() || osd_.IsVisible() || debug_hud_.IsVisible() ||
        info_vis || wc_vis || gallery_.IsVisible() || gallery_.IsTopHotspotVisualVisible() ||
        gesture_wheel_.IsActive() || confirm_dialog_.IsOpen() || settings_.IsOpen()) {
        return true;
    }
    if (panels && panels->minimap && minimap_.IsVisible(*panels->minimap, dpi_scale)) {
        return true;
    }
    if (overlay_.HasVisibleContent(overlay_now_ms_) || overlay_.IsOcrScanning()) {
        return true;
    }
    return false;
}

void UiRoot::EmitWithTokens(qv::rhi::ISdfUiBatcher& batcher,
                            const UiTokens& tokens,
                            float viewport_w_px,
                            float viewport_h_px,
                            const ToolbarRuntimeState& tb_state,
                            const qv::core::CommandBus* cmd_bus,
                            const DebugHudSnapshot* hud_snap,
                            const UiPanelsContext* panels) noexcept {
    if (!HasVisibleUi(panels, tokens.dpi_scale) || viewport_w_px <= 1.0f || viewport_h_px <= 1.0f) {
        return; // Strictly 0 primitives / 0.00 ms GPU cost when hidden!
    }

    ToolbarRuntimeState st = tb_state;
    st.language = tokens.resolved_language;
    if (exclusive_overlay_open_ || gallery_.IsFullGrid()) st.exclusive_overlay_open = true;

    const float top_inset = ComputeTopInsetPx(viewport_w_px, viewport_h_px, tokens.dpi_scale, panels);

    // Z-order 0.5: Universal pure-SDF canvas vector overlay (ZERO extra glass blur passes).
    if (!gallery_.IsFullGrid()) {
        overlay_.Emit(batcher, tokens, viewport_w_px, viewport_h_px, overlay_now_ms_);
    }

    // Z-order 1: Gallery / Filmstrip / Top Hotspot Icon
    if ((gallery_.IsVisible() || gallery_.IsTopHotspotVisualVisible()) && panels && panels->gallery) {
        gallery_.Emit(batcher, tokens, viewport_w_px, viewport_h_px, *panels->gallery);
    }

    // Z-order 2 & 3: Minimap & InfoPanel (hidden while FullGrid is active)
    if (!gallery_.IsFullGrid()) {
        if (panels && panels->minimap) {
            MinimapInput mi = *panels->minimap;
            mi.top_inset_px = top_inset;
            mi.suppressed_by_overlay = mi.suppressed_by_overlay || exclusive_overlay_open_;
            minimap_.Emit(batcher, tokens, mi);
        }
        if (!exclusive_overlay_open_ && info_panel_.IsVisible() && panels && panels->info) {
            info_panel_.Emit(batcher, tokens, viewport_w_px, viewport_h_px, top_inset, *panels->info);
        }
    }

    // Z-order 4: Bottom floating liquid-glass toolbar
    if (toolbar_.IsVisible() && !gallery_.IsFullGrid()) {
        toolbar_.Emit(batcher, tokens, viewport_w_px, viewport_h_px, st, cmd_bus);
    }

    // Z-order 4.5: Right-top floating ClearCapsule window controls
    if (!exclusive_overlay_open_ && !gallery_.IsFullGrid() && win_controls_.IsVisible()) {
        win_controls_.Emit(batcher, tokens, viewport_w_px, viewport_h_px,
                           st.window_always_on_top, st.window_is_maximized_or_fullscreen, false);
    }

    // Z-order 5: Liquid-glass OSD capsule
    Rect osd_rect{};
    if (osd_.IsVisible()) {
        osd_.Emit(batcher, tokens, viewport_w_px, viewport_h_px, toolbar_.IsVisible() && !gallery_.IsFullGrid());
        osd_rect = osd_.LastPillRect();
    }

    // Z-order 6: F12 SolidUtility diagnostic HUD
    if (debug_hud_.IsVisible() && hud_snap) {
        debug_hud_.Emit(batcher, viewport_w_px, viewport_h_px, tokens.dpi_scale, *hud_snap);
    }

    // Z-order 6.5: GPU SDF radial gesture wheel (0 primitives when inactive)
    if (gesture_wheel_.IsActive()) {
        gesture_wheel_.Emit(batcher, tokens, viewport_w_px, viewport_h_px);
    }

    // Z-order 6.6: AmbientCloud 7-Section Settings Panel
    if (settings_.IsOpen() && panels && panels->settings_cfg) {
        settings_.Emit(batcher, tokens, viewport_w_px, viewport_h_px, *panels->settings_cfg);
    }

    // Z-order 6.8: AmbientCloud Confirm Dialog
    if (confirm_dialog_.IsOpen()) {
        confirm_dialog_.Emit(batcher, tokens, viewport_w_px, viewport_h_px);
    }

    // Z-order 7: Hover tooltip above all controls (with vertical OSD avoidance)
    if (exclusive_overlay_open_) return;
    Rect anchor{};
    std::string_view tip{};
    float tip_alpha = 1.0f;
    bool has_tip = toolbar_.GetHoveredTooltip(anchor, tip);
    if (has_tip) {
        tip_alpha = toolbar_.Opacity();
    } else if (!exclusive_overlay_open_ && !gallery_.IsFullGrid() && info_panel_.GetHoveredTooltip(anchor, tip)) {
        has_tip = true;
    } else if (gallery_.GetHoveredTooltip(anchor, tip, tokens.resolved_language, panels ? panels->gallery : nullptr)) {
        has_tip = true;
    }
    if (has_tip) {
        const Rect vp{0.0f, 0.0f, viewport_w_px, viewport_h_px};
        const Rect* avoid = osd_rect.Empty() ? nullptr : &osd_rect;
        widgets::DrawTooltip(batcher, tokens, anchor, vp, tip, tip_alpha, avoid);
    }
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
                  float surface_opacity_scale,
                  const UiPanelsContext* panels) noexcept {
    if (!HasVisibleUi(panels, dpi_scale) || viewport_w_px <= 1.0f || viewport_h_px <= 1.0f) {
        return;
    }
    const UiTokens tokens = ResolveUiTokens(
        palette, dpi_scale, locale_bcp47, glass_enabled, surface_opacity_scale);
    EmitWithTokens(batcher, tokens, viewport_w_px, viewport_h_px, tb_state, cmd_bus, hud_snap, panels);
}

} // namespace qv::ui
