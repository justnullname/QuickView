#include "qv_ui/toolbar_view.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace qv::ui {

ToolbarLayoutConfig::ToolbarLayoutConfig() {
    InitDefaults();
}

void ToolbarLayoutConfig::InitDefaults() {
    standard_items_ = {
        {"nav.prev",               "nav.prev",               "", "Previous Image",  true, true,  100},
        {"nav.next",               "nav.next",               "", "Next Image",      true, true,  100},
        {"transform.rotate_left",  "transform.rotate_left",  "", "Rotate Left",     true, false, 80},
        {"transform.rotate_right", "transform.rotate_right", "", "Rotate Right",    true, false, 80},
        {"transform.flip_h",       "transform.flip_h",       "", "Flip Horizontal", true, false, 70},
        {"view.zoom_100",          "view.zoom_100",          "", "Actual Size 1:1", true, false, 85},
        {"view.fit",               "view.fit",               "", "Fit to Window",   true, false, 85},
        {"view.gallery",           "view.gallery",           "", "Gallery (T)",     true, false, 45},
        {"view.info",              "view.info",              "", "Info Panel (I)",  true, false, 55},
        {"view.minimap",           "view.minimap",           "", "Minimap (M)",     true, false, 40},
        {"toolbar.pin",            "view.pin",               "", "Pin Toolbar",     true, true,  95},
    };

    animated_items_ = {
        {"nav.prev",        "nav.prev",        "",     "Previous Image",   true, false, 60},
        {"anim.step_prev",  "anim.step_prev",  "",     "Previous Frame",   true, false, 80},
        {"anim.toggle_play","anim.pause",      "",     "Play / Pause",     true, true,  100},
        {"anim.step_next",  "anim.step_next",  "",     "Next Frame",       true, false, 80},
        {"anim.speed_toggle","anim.speed",     "1.0x", "Playback Speed",   true, false, 75},
        {"nav.next",        "nav.next",        "",     "Next Image",       true, false, 60},
        {"toolbar.pin",     "view.pin",        "",     "Pin Toolbar",      true, true,  95},
    };
}

const std::vector<ToolbarItemConfig>& ToolbarLayoutConfig::Items(ToolbarMode mode) const noexcept {
    return (mode == ToolbarMode::Animated) ? animated_items_ : standard_items_;
}

std::vector<ToolbarItemConfig>& ToolbarLayoutConfig::MutableItems(ToolbarMode mode) noexcept {
    return (mode == ToolbarMode::Animated) ? animated_items_ : standard_items_;
}

bool ToolbarLayoutConfig::SetItemVisible(ToolbarMode mode, std::string_view command_key, bool visible) noexcept {
    auto& items = MutableItems(mode);
    for (auto& it : items) {
        if (it.command_key == command_key) {
            if (!visible && it.required) {
                return false; // Required buttons cannot be hidden
            }
            it.visible = visible;
            return true;
        }
    }
    return false;
}

bool ToolbarLayoutConfig::MoveItem(ToolbarMode mode, size_t from_index, size_t to_index) noexcept {
    auto& items = MutableItems(mode);
    if (from_index >= items.size() || to_index >= items.size()) return false;
    if (from_index == to_index) return true;
    ToolbarItemConfig moved = std::move(items[from_index]);
    items.erase(items.begin() + static_cast<ptrdiff_t>(from_index));
    items.insert(items.begin() + static_cast<ptrdiff_t>(to_index), std::move(moved));
    return true;
}

bool ToolbarLayoutConfig::AppendItem(ToolbarMode mode, ToolbarItemConfig item) {
    if (item.command_key.empty()) return false;
    auto& items = MutableItems(mode);
    for (const auto& existing : items) {
        if (existing.command_key == item.command_key) return false;
    }
    items.push_back(std::move(item));
    return true;
}

bool ToolbarView::ComputeLayout(float viewport_w_px,
                                float viewport_h_px,
                                float dpi_scale,
                                const ToolbarRuntimeState& state,
                                const qv::core::CommandBus* cmd_bus,
                                Rect& out_capsule_rect,
                                Rect& out_scrub_rect,
                                Rect& out_frame_pill_rect,
                                Rect& out_speed_capsule_rect,
                                std::vector<ToolbarResolvedSlot>& out_slots) const {
    out_capsule_rect = Rect{};
    out_scrub_rect = Rect{};
    out_frame_pill_rect = Rect{};
    out_speed_capsule_rect = Rect{};
    out_slots.clear();

    if (viewport_w_px <= 1.0f || viewport_h_px <= 1.0f) return false;

    const float s = std::clamp(dpi_scale, 0.75f, 3.0f);
    const float btn_d = DpToPx(32.0f, s);
    const float pill_w = DpToPx(64.0f, s);
    const float gap = DpToPx(6.0f, s);
    const float pad_x = DpToPx(10.0f, s);
    const float pad_y = DpToPx(4.0f, s);
    const float outer_margin = DpToPx(16.0f, s);
    const float max_bar_w = viewport_w_px - outer_margin * 2.0f;
    if (max_bar_w < btn_d + pad_x * 2.0f) return false;

    const auto& src = config_.Items(state.mode);
    struct Candidate {
        size_t   idx = 0;
        float    w = 0.0f;
        bool     required = false;
        uint8_t  priority = 0;
        bool     is_pill = false;
    };
    std::vector<Candidate> active;
    active.reserve(src.size());

    const float vp_w_dip = viewport_w_px / s;
    const float vp_h_dip = viewport_h_px / s;

    for (size_t i = 0; i < src.size(); ++i) {
        const auto& it = src[i];
        if (!it.visible && !it.required) continue;
        // v6 rule: gallery button auto-hides when window w < 600dp or h < 450dp
        if (it.command_key == "view.gallery" && (vp_w_dip < 600.0f || vp_h_dip < 450.0f)) {
            continue;
        }
        const bool is_pill = !it.label.empty();
        active.push_back(Candidate{i, is_pill ? pill_w : btn_d, it.required, it.priority, is_pill});
    }

    auto measure_width = [&]() -> float {
        if (active.empty()) return 0.0f;
        float w = pad_x * 2.0f;
        for (size_t i = 0; i < active.size(); ++i) {
            w += active[i].w;
            if (i + 1 < active.size()) w += gap;
        }
        return w;
    };

    // v6 rule: narrow window culls non-required buttons from right to left (lowest priority first).
    while (!active.empty() && measure_width() > max_bar_w) {
        size_t cull_pos = active.size();
        uint8_t min_prio = 255u;
        for (size_t i = active.size(); i > 0; --i) {
            const auto& c = active[i - 1];
            if (c.required) continue;
            if (c.priority < min_prio) {
                min_prio = c.priority;
                cull_pos = i - 1;
            }
        }
        if (cull_pos >= active.size()) {
            // Only required items remain and still exceed available width -> hide whole toolbar!
            return false;
        }
        active.erase(active.begin() + static_cast<ptrdiff_t>(cull_pos));
    }

    if (active.empty()) return false;

    const float bar_w = measure_width();
    const float bar_h = btn_d + pad_y * 2.0f;
    const float bottom_offset = DpToPx(24.0f + std::max(0.0f, state.bottom_safe_margin_dp), s);
    const float bar_x = std::floor((viewport_w_px - bar_w) * 0.5f + 0.5f);
    const float bar_y = std::max(DpToPx(8.0f, s), viewport_h_px - bottom_offset - bar_h);
    out_capsule_rect = Rect{bar_x, bar_y, bar_w, bar_h};

    float cursor_x = bar_x + pad_x;
    const float btn_y = bar_y + pad_y;
    for (const auto& c : active) {
        const auto& cfg = src[c.idx];
        ToolbarResolvedSlot slot{};
        slot.config_index = c.idx;
        slot.command_key = cfg.command_key;
        slot.icon_id = cfg.icon_id;
        slot.label = cfg.label;
        slot.tooltip = cfg.tooltip;
        slot.rect_px = Rect{cursor_x, btn_y, c.w, btn_d};
        slot.is_pill = c.is_pill;

        if (cfg.command_key == "anim.toggle_play") {
            slot.icon_id = state.anim_playing ? "anim.pause" : "anim.play";
            slot.checked = !state.anim_playing;
        } else if (cfg.command_key == "toolbar.pin") {
            slot.checked = state.pinned;
        } else if (cfg.command_key == "anim.speed_toggle") {
            slot.checked = speed_popup_open_;
        }

        if (cmd_bus) {
            if (const auto* desc = cmd_bus->FindByKey(cfg.command_key)) {
                slot.enabled = cmd_bus->IsEnabled(desc->id, state.active_when_mask);
                const auto badge = cmd_bus->QueryBadge(desc->id, state.active_when_mask);
                slot.badge_count = badge.count;
                slot.highlight = badge.highlight;
                if (badge.checked) slot.checked = true;
            }
        }
        out_slots.push_back(slot);
        cursor_x += c.w + gap;
    }

    ComputePlaybackBarLayout(viewport_w_px, s, state, out_capsule_rect,
                             out_scrub_rect, out_frame_pill_rect, out_speed_capsule_rect);
    return true;
}

bool ToolbarView::IsInHoverTriggerZone(float x_px, float y_px,
                                       float viewport_w_px, float viewport_h_px, float dpi_scale,
                                       const ToolbarRuntimeState& state) const noexcept {
    if (viewport_w_px <= 1.0f || viewport_h_px <= 1.0f) return false;
    if (x_px < 0.0f || x_px > viewport_w_px || y_px < 0.0f || y_px > viewport_h_px) return false;

    const float s = std::clamp(dpi_scale, 0.75f, 3.0f);
    if (opacity_ > 0.05f && !capsule_rect_.Empty()) {
        // Expanded: extends upward over scrub bar & speed capsule to avoid accidental dismiss.
        float top_y = capsule_rect_.y - DpToPx(18.0f, s);
        if (!scrub_rect_.Empty()) top_y = std::min(top_y, scrub_rect_.y - DpToPx(16.0f, s));
        if (!speed_capsule_rect_.Empty()) top_y = std::min(top_y, speed_capsule_rect_.y - DpToPx(12.0f, s));
        const float left_x = std::min(capsule_rect_.x,
                                      speed_capsule_rect_.Empty() ? capsule_rect_.x : speed_capsule_rect_.x) - DpToPx(24.0f, s);
        const float right_x = std::max(capsule_rect_.Right(),
                                       speed_capsule_rect_.Empty() ? capsule_rect_.Right() : speed_capsule_rect_.Right()) + DpToPx(24.0f, s);
        return x_px >= left_x && x_px <= right_x && y_px >= top_y && y_px <= viewport_h_px;
    }

    // Collapsed: trigger zone strictly limited to bottom <= 45% of window height.
    const float trigger_h = std::min(DpToPx(112.0f + state.bottom_safe_margin_dp, s), viewport_h_px * 0.45f);
    return y_px >= (viewport_h_px - trigger_h);
}

bool ToolbarView::Update(uint64_t now_ms,
                         float viewport_w_px,
                         float viewport_h_px,
                         float dpi_scale,
                         const ToolbarRuntimeState& state,
                         const qv::core::CommandBus* cmd_bus) noexcept {
    const bool layout_ok = ComputeLayout(viewport_w_px, viewport_h_px, dpi_scale, state, cmd_bus,
                                         capsule_rect_, scrub_rect_, frame_pill_rect_,
                                         speed_capsule_rect_, slots_);
    bar_hidden_by_width_ = !layout_ok;
    if (!speed_capsule_rect_.Empty()) {
        const Rect inner = Inset(speed_capsule_rect_, DpToPx(4.0f, dpi_scale));
        (void)SplitRow(inner, 6u, DpToPx(2.0f, dpi_scale), std::span<Rect>(speed_item_rects_));
    }

    if (bar_hidden_by_width_ || state.exclusive_overlay_open) {
        opacity_ = 0.0f;
        animating_ = false;
        speed_popup_open_ = false;
        last_update_ms_ = now_ms;
        return false;
    }

    const bool want_visible = state.pinned || pointer_in_zone_ || scrub_dragging_ || speed_popup_open_;
    const float dt_sec = (last_update_ms_ > 0 && now_ms > last_update_ms_)
                             ? std::min(0.1f, static_cast<float>(now_ms - last_update_ms_) * 0.001f)
                             : 0.016f;
    last_update_ms_ = now_ms;

    if (want_visible) {
        leave_start_ms_ = 0;
        if (!state.ui_animations_enabled) {
            opacity_ = 1.0f;
            animating_ = false;
        } else {
            // v6 contract: first fade-in frame starts at >= 25% opacity.
            if (opacity_ < 0.25f) opacity_ = 0.25f;
            else opacity_ = std::min(1.0f, opacity_ + dt_sec * 6.5f);
            animating_ = (opacity_ < 0.999f);
        }
    } else {
        if (opacity_ <= 0.001f) {
            opacity_ = 0.0f;
            lens_alpha_ = 0.0f;
            lens_initialized_ = false;
            ripple_t_ = 1.0f;
            animating_ = false;
            return false;
        }
        if (leave_start_ms_ == 0) leave_start_ms_ = now_ms;
        if (now_ms < leave_start_ms_ + kLeaveDelayMs) {
            animating_ = true;
            (void)StepLiquidDroplet(dt_sec, dpi_scale, state.ui_animations_enabled);
            return true;
        }
        if (!state.ui_animations_enabled) {
            opacity_ = 0.0f;
            animating_ = false;
        } else {
            opacity_ = std::max(0.0f, opacity_ - dt_sec * 5.5f);
            animating_ = (opacity_ > 0.001f);
            if (!animating_) opacity_ = 0.0f;
        }
    }
    if (opacity_ > 0.001f) {
        const bool droplet_anim = StepLiquidDroplet(dt_sec, dpi_scale, state.ui_animations_enabled);
        animating_ = animating_ || droplet_anim;
    }
    return animating_;
}

ToolbarAction ToolbarView::OnPointerMove(float x_px, float y_px, uint64_t now_ms,
                                         float viewport_w_px, float viewport_h_px, float dpi_scale,
                                         const ToolbarRuntimeState& state,
                                         const qv::core::CommandBus* cmd_bus) noexcept {
    ToolbarAction act{};
    const bool prev_in_zone = pointer_in_zone_;
    const int32_t prev_hover = hovered_slot_;
    const int32_t prev_speed = hovered_speed_idx_;
    const bool prev_scrub = scrub_hovered_;

    pointer_in_zone_ = IsInHoverTriggerZone(x_px, y_px, viewport_w_px, viewport_h_px, dpi_scale, state);
    if (pointer_in_zone_ && !prev_in_zone) {
        leave_start_ms_ = 0;
        if (opacity_ < 0.25f) opacity_ = state.ui_animations_enabled ? 0.25f : 1.0f;
        act.needs_redraw = true;
    } else if (!pointer_in_zone_ && prev_in_zone) {
        leave_start_ms_ = now_ms;
        act.needs_redraw = true;
    }

    (void)Update(now_ms, viewport_w_px, viewport_h_px, dpi_scale, state, cmd_bus);

    if (scrub_dragging_ && !scrub_rect_.Empty()) {
        act.consumed = true;
        act.needs_redraw = true;
        act.scrub_changed = true;
        act.scrub_ratio_01 = widgets::SliderValueFromX(scrub_rect_, x_px);
        return act;
    }

    hovered_slot_ = -1;
    hovered_speed_idx_ = -1;
    scrub_hovered_ = false;

    if (IsVisible()) {
        for (size_t i = 0; i < slots_.size(); ++i) {
            if (slots_[i].rect_px.Contains(x_px, y_px)) {
                hovered_slot_ = static_cast<int32_t>(i);
                break;
            }
        }
        if (speed_popup_open_ && speed_capsule_rect_.Contains(x_px, y_px)) {
            for (int32_t i = 0; i < 6; ++i) {
                if (speed_item_rects_[i].Contains(x_px, y_px)) {
                    hovered_speed_idx_ = i;
                    break;
                }
            }
        }
        if (!scrub_rect_.Empty() && scrub_rect_.Contains(x_px, y_px)) {
            scrub_hovered_ = true;
        }
    }

    if (hovered_slot_ != prev_hover || hovered_speed_idx_ != prev_speed || scrub_hovered_ != prev_scrub) {
        if (hovered_slot_ >= 0 && static_cast<size_t>(hovered_slot_) < slots_.size() && !lens_initialized_) {
            lens_cx_ = slots_[static_cast<size_t>(hovered_slot_)].rect_px.CenterX();
            lens_w_ = slots_[static_cast<size_t>(hovered_slot_)].rect_px.w;
            lens_vx_ = 0.0f;
            lens_vw_ = 0.0f;
            lens_initialized_ = true;
        }
        if (state.ui_animations_enabled && (hovered_slot_ >= 0 || lens_alpha_ > 0.005f)) {
            animating_ = true;
        } else if (!state.ui_animations_enabled) {
            (void)StepLiquidDroplet(0.016f, dpi_scale, false);
        }
        act.needs_redraw = true;
    }
    if (HitTestInteractive(x_px, y_px)) {
        act.consumed = true;
    }
    return act;
}

ToolbarAction ToolbarView::OnPointerDown(float x_px, float y_px, uint64_t now_ms,
                                         float viewport_w_px, float viewport_h_px, float dpi_scale,
                                         const ToolbarRuntimeState& state,
                                         qv::core::CommandBus* cmd_bus,
                                         const qv::core::CommandContext&) noexcept {
    ToolbarAction act{};
    (void)Update(now_ms, viewport_w_px, viewport_h_px, dpi_scale, state, cmd_bus);
    if (!IsVisible()) return act;

    if (!scrub_rect_.Empty() && scrub_rect_.Contains(x_px, y_px)) {
        scrub_dragging_ = true;
        act.consumed = true;
        act.needs_redraw = true;
        act.scrub_changed = true;
        act.scrub_ratio_01 = widgets::SliderValueFromX(scrub_rect_, x_px);
        return act;
    }

    if (speed_popup_open_ && speed_capsule_rect_.Contains(x_px, y_px)) {
        for (int32_t i = 0; i < 6; ++i) {
            if (speed_item_rects_[i].Contains(x_px, y_px)) {
                speed_popup_open_ = false;
                act.consumed = true;
                act.needs_redraw = true;
                act.speed_changed = true;
                act.new_speed = kSpeedSteps[i];
                return act;
            }
        }
        act.consumed = true;
        return act;
    }

    for (size_t i = 0; i < slots_.size(); ++i) {
        if (slots_[i].rect_px.Contains(x_px, y_px)) {
            pressed_slot_ = static_cast<int32_t>(i);
            if (state.ui_animations_enabled) {
                ripple_cx_ = x_px;
                ripple_cy_ = y_px;
                ripple_t_ = 0.0f;
                animating_ = true;
            }
            act.consumed = true;
            act.needs_redraw = true;
            return act;
        }
    }

    if (HitTestInteractive(x_px, y_px)) {
        act.consumed = true;
    } else if (speed_popup_open_) {
        speed_popup_open_ = false;
        act.needs_redraw = true;
    }
    return act;
}

ToolbarAction ToolbarView::OnPointerUp(float x_px, float y_px, uint64_t now_ms,
                                       float viewport_w_px, float viewport_h_px, float dpi_scale,
                                       const ToolbarRuntimeState& state,
                                       qv::core::CommandBus* cmd_bus,
                                       const qv::core::CommandContext& cmd_ctx) noexcept {
    ToolbarAction act{};
    if (scrub_dragging_) {
        scrub_dragging_ = false;
        act.consumed = true;
        act.needs_redraw = true;
        return act;
    }

    const int32_t was_pressed = pressed_slot_;
    pressed_slot_ = -1;
    (void)Update(now_ms, viewport_w_px, viewport_h_px, dpi_scale, state, cmd_bus);
    if (!IsVisible() || was_pressed < 0 || static_cast<size_t>(was_pressed) >= slots_.size()) {
        return act;
    }

    const auto& slot = slots_[static_cast<size_t>(was_pressed)];
    if (slot.rect_px.Contains(x_px, y_px) && slot.enabled) {
        act.consumed = true;
        act.needs_redraw = true;
        if (slot.command_key == "anim.speed_toggle") {
            speed_popup_open_ = !speed_popup_open_;
        }
        if (cmd_bus) {
            act.dispatched_command = cmd_bus->DispatchByKey(slot.command_key, cmd_ctx);
        }
        act.command_key = slot.command_key;
    }
    return act;
}

void ToolbarView::OnPointerLeave(uint64_t now_ms) noexcept {
    pointer_in_zone_ = false;
    hovered_slot_ = -1;
    hovered_speed_idx_ = -1;
    scrub_hovered_ = false;
    if (leave_start_ms_ == 0) leave_start_ms_ = now_ms;
}

void ToolbarView::ForceHide() noexcept {
    opacity_ = 0.0f; pointer_in_zone_ = false; animating_ = false;
    speed_popup_open_ = false; scrub_dragging_ = false;
    hovered_slot_ = -1; pressed_slot_ = -1;
    lens_initialized_ = false; lens_alpha_ = 0.0f; lens_vx_ = 0.0f; lens_vw_ = 0.0f;
    ripple_t_ = 1.0f;
}

void ToolbarView::ForceShowNow() noexcept {
    opacity_ = 1.0f; animating_ = false; leave_start_ms_ = 0;
}

bool ToolbarView::HitTestInteractive(float x_px, float y_px) const noexcept {
    if (!IsVisible()) return false;
    return capsule_rect_.Contains(x_px, y_px) ||
           (!scrub_rect_.Empty() && scrub_rect_.Contains(x_px, y_px)) ||
           (!frame_pill_rect_.Empty() && frame_pill_rect_.Contains(x_px, y_px)) ||
           (speed_popup_open_ && speed_capsule_rect_.Contains(x_px, y_px));
}

bool ToolbarView::GetHoveredTooltip(Rect& out_anchor_rect, std::string_view& out_text) const noexcept {
    if (!IsVisible() || hovered_slot_ < 0 || static_cast<size_t>(hovered_slot_) >= slots_.size()) return false;
    const auto& s = slots_[static_cast<size_t>(hovered_slot_)];
    if (s.tooltip.empty()) return false;
    out_anchor_rect = s.rect_px; out_text = s.tooltip;
    return true;
}

void ToolbarView::Emit(qv::rhi::ISdfUiBatcher& batcher,
                       const UiTokens& tokens,
                       float viewport_w_px,
                       float viewport_h_px,
                       const ToolbarRuntimeState& state,
                       const qv::core::CommandBus* cmd_bus) noexcept {
    if (opacity_ <= 0.005f || state.exclusive_overlay_open) return;
    const bool ok = ComputeLayout(viewport_w_px, viewport_h_px, tokens.dpi_scale, state, cmd_bus,
                                  capsule_rect_, scrub_rect_, frame_pill_rect_,
                                  speed_capsule_rect_, slots_);
    bar_hidden_by_width_ = !ok;
    if (!ok) return;

    const float s = tokens.dpi_scale;
    // Main ClearCapsule + optional C3 smooth-min liquid fusion with adjacent speed capsule.
    qv::rhi::SdfPrimitive cap_prim = tokens.BuildSurfacePrimitive(
        SurfaceVariant::ClearCapsule, capsule_rect_, capsule_rect_.h * 0.5f, opacity_);
    if (speed_popup_open_ && !speed_capsule_rect_.Empty()) {
        speed_capsule_rect_.ToArray(cap_prim.partner_rect);
        cap_prim.partner_corner_radius = speed_capsule_rect_.h * 0.5f;
        cap_prim.smin_k = DpToPx(14.0f, s);
    }
    if (tokens.glass_enabled && ripple_t_ < 0.999f) {
        cap_prim.ripple_center[0] = ripple_cx_;
        cap_prim.ripple_center[1] = ripple_cy_;
        cap_prim.ripple_radius_px = DpToPx(4.0f + 30.0f * ripple_t_, s);
        cap_prim.ripple_strength = std::sin(3.14159265f * ripple_t_) * (1.0f - ripple_t_) * 0.85f * opacity_;
    }
    batcher.PushPrimitive(cap_prim);

    // Interactive hover/active liquid droplet lens (0 extra primitives when idle).
    if (tokens.glass_enabled) {
        EmitLiquidDroplet(batcher, tokens);
    }

    // Toolbar buttons driven strictly by CommandBus descriptors.
    char speed_label[16]{};
    std::snprintf(speed_label, sizeof(speed_label), "%.2gx", static_cast<double>(state.anim_speed));

    float cap_arr[4]{};
    capsule_rect_.ToArray(cap_arr);
    batcher.SetAdaptiveGlyphLuma(tokens.glass_enabled, cap_arr);
    for (size_t i = 0; i < slots_.size(); ++i) {
        const auto& sl = slots_[i];
        widgets::ButtonOpts b{};
        b.variant = sl.is_pill ? widgets::ButtonVariant::Pill : widgets::ButtonVariant::IconGhost;
        b.icon_id = sl.icon_id;
        b.label = (sl.command_key == "anim.speed_toggle") ? std::string_view(speed_label) : sl.label;
        // When liquid glass is enabled, hover/press surface feedback is rendered by the liquid droplet lens.
        b.hovered = !tokens.glass_enabled && (hovered_slot_ == static_cast<int32_t>(i));
        b.pressed = !tokens.glass_enabled && (pressed_slot_ == static_cast<int32_t>(i));
        b.active = sl.checked; b.disabled = !sl.enabled;
        b.badge_count = sl.badge_count; b.badge_highlight = sl.highlight; b.opacity = opacity_;
        widgets::DrawButton(batcher, tokens, sl.rect_px, b);
    }

    EmitPlaybackBar(batcher, tokens, state);
    batcher.SetAdaptiveGlyphLuma(false);
}

} // namespace qv::ui
