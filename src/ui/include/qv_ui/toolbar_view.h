#pragma once
#include "qv_core/command_bus.h"
#include "qv_core/config_store.h"
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/i18n_strings.h"
#include "qv_ui/ui_layout.h"
#include "qv_ui/ui_tokens.h"
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qv::ui {

enum class ToolbarMode : uint8_t {
    Standard = 0,
    Animated = 1,
    Ocr      = 2,
    Compare  = 3
};

inline constexpr std::string_view kToolbarSeparatorCommandKey = qv::core::kSeparatorCommandId;

struct ToolbarItemConfig {
    std::string                 command_key; // Canonical "core.*" or "ext.<plugin_id>.*"
    std::string                 icon_id;
    std::string                 label;       // Optional pill text (e.g. speed "1.0x")
    std::string                 tooltip;
    bool                        visible = true;
    bool                        required = false; // Cannot be hidden by user customization or narrow-window culling
    uint8_t                     priority = 50;    // Higher stays longer when narrowing window (culled right-to-left)
    bool                        is_separator = false;
    mutable qv::core::CommandId cached_cmd_id = qv::core::kInvalidCommandId;
};

// Resolves localized UTF-8 tooltip text for built-in toolbar command keys using i18n_strings.
std::string_view ResolveToolbarTooltip(Language lang,
                                       std::string_view command_key,
                                       bool pinned,
                                       bool anim_playing,
                                       std::string_view fallback = {}) noexcept;

class ToolbarLayoutConfig {
public:
    ToolbarLayoutConfig();

    const std::vector<ToolbarItemConfig>& Items(ToolbarMode mode) const noexcept;
    std::vector<ToolbarItemConfig>& MutableItems(ToolbarMode mode) noexcept;

    // Applies ConfigStore::Config().toolbar_layouts (filters/reorders items & supports separators/plugins).
    void ApplyConfigLayout(const qv::core::ToolbarLayoutConfig& cfg_layouts);

    // Sets item visibility; returns false and refuses hiding if item is marked required.
    bool SetItemVisible(ToolbarMode mode, std::string_view command_key, bool visible) noexcept;

    // Reorders an item within a mode (for settings drag-and-drop customization).
    bool MoveItem(ToolbarMode mode, size_t from_index, size_t to_index) noexcept;

    // Removes all plugin-contributed toolbar items across all 4 modes (live disable/rescan sync).
    void ClearPluginItems() noexcept;

    // Registers or appends a plugin-contributed toolbar item (M4 extensibility).
    bool AppendItem(ToolbarMode mode, ToolbarItemConfig item);

    // Syncs cached_cmd_id via cmd_bus->ResolveId() only when cmd_bus or Revision() changes.
    void SyncCommandIds(const qv::core::CommandBus* cmd_bus) const noexcept;

private:
    void InitDefaults();
    static void ApplyOrderedListToMode(const std::vector<ToolbarItemConfig>& defaults,
                                       const std::vector<ToolbarItemConfig>& plugin_items,
                                       const qv::core::OrderedCommandList& list,
                                       std::vector<ToolbarItemConfig>& out_items);

    std::vector<ToolbarItemConfig>      standard_defaults_;
    std::vector<ToolbarItemConfig>      animated_defaults_;
    std::vector<ToolbarItemConfig>      ocr_defaults_;
    std::vector<ToolbarItemConfig>      compare_defaults_;
    std::vector<ToolbarItemConfig>      standard_items_;
    std::vector<ToolbarItemConfig>      animated_items_;
    std::vector<ToolbarItemConfig>      ocr_items_;
    std::vector<ToolbarItemConfig>      compare_items_;
    std::vector<ToolbarItemConfig>      plugin_standard_items_;
    std::vector<ToolbarItemConfig>      plugin_animated_items_;
    std::vector<ToolbarItemConfig>      plugin_ocr_items_;
    std::vector<ToolbarItemConfig>      plugin_compare_items_;
    mutable const qv::core::CommandBus* last_cmd_bus_ = nullptr;
    mutable uint64_t                    last_cmd_bus_revision_ = 0u;
};

struct ToolbarRuntimeState {
    ToolbarMode mode = ToolbarMode::Standard;
    Language    language = Language::EnUs;
    uint32_t    active_when_mask = qv::core::WHEN_NONE;
    bool        show_toolbar = true;
    bool        pinned = false;
    bool        exclusive_overlay_open = false;
    bool        ui_animations_enabled = true;
    bool        anim_playing = true;
    uint32_t    anim_frame_index = 0;
    uint32_t    anim_frame_count = 0;
    float       anim_speed = 1.0f;
    uint32_t    doc_page_index = 0;
    uint32_t    doc_page_count = 0;
    float       bottom_safe_margin_dp = 0.0f;
    bool        window_always_on_top = false;
    bool        window_is_maximized_or_fullscreen = false;
};

struct ToolbarResolvedSlot {
    size_t              config_index = 0;
    qv::core::CommandId resolved_cmd_id = qv::core::kInvalidCommandId; // Cached O(1) dense slot
    std::string_view    command_key{};
    std::string_view icon_id{};
    std::string_view label{};
    std::string_view tooltip{};
    Rect            rect_px{};
    bool            enabled = true;
    bool            checked = false;
    bool            highlight = false;
    uint32_t        badge_count = 0;
    bool            is_pill = false;
    bool            is_separator = false;
};

struct ToolbarAction {
    bool             consumed = false;
    bool             needs_redraw = false;
    bool             dispatched_command = false;
    std::string_view command_key{};
    bool             scrub_changed = false;
    float            scrub_ratio_01 = 0.0f;
    bool             speed_changed = false;
    float            new_speed = 1.0f;
};

// Bottom floating liquid-glass toolbar aligned with v6 contracts:
// - Centered 24dp above bottom edge, 32dp buttons, 6dp spacing, 10x4dp padding
// - Collapsed trigger zone limited to bottom <=45% height; expanded extends upward over scrub bar
// - Fade-in (25% on first frame), 150ms leave-delay fade-out, Pin toggle
// - Right-to-left culling of non-required items in narrow windows until whole bar hides
// - Animated mode: Play/Pause, Step Prev/Next, Speed (0.25x..4.0x) smin partner capsule + top ScrubBar
class ToolbarView {
public:
    static constexpr uint64_t kLeaveDelayMs = 150u;
    static constexpr float    kSpeedSteps[6] = {0.25f, 0.5f, 1.0f, 1.5f, 2.0f, 4.0f};

    ToolbarLayoutConfig& LayoutConfig() noexcept { return config_; }
    const ToolbarLayoutConfig& LayoutConfig() const noexcept { return config_; }

    // Pure layout solver (also directly unit-testable without GPU).
    // Returns false if even required items overflow available width (whole bar hidden).
    bool ComputeLayout(float viewport_w_px,
                       float viewport_h_px,
                       float dpi_scale,
                       const ToolbarRuntimeState& state,
                       const qv::core::CommandBus* cmd_bus,
                       Rect& out_capsule_rect,
                       Rect& out_scrub_rect,
                       Rect& out_frame_pill_rect,
                       Rect& out_speed_capsule_rect,
                       std::vector<ToolbarResolvedSlot>& out_slots) const;

    // Drives fade-in / 150ms leave-delay fade-out state machine. Returns true while animating.
    bool Update(uint64_t now_ms,
                float viewport_w_px,
                float viewport_h_px,
                float dpi_scale,
                const ToolbarRuntimeState& state,
                const qv::core::CommandBus* cmd_bus) noexcept;

    ToolbarAction OnPointerMove(float x_px, float y_px, uint64_t now_ms,
                                float viewport_w_px, float viewport_h_px, float dpi_scale,
                                const ToolbarRuntimeState& state,
                                const qv::core::CommandBus* cmd_bus) noexcept;
    ToolbarAction OnPointerDown(float x_px, float y_px, uint64_t now_ms,
                                float viewport_w_px, float viewport_h_px, float dpi_scale,
                                const ToolbarRuntimeState& state,
                                qv::core::CommandBus* cmd_bus,
                                const qv::core::CommandContext& cmd_ctx) noexcept;
    ToolbarAction OnPointerUp(float x_px, float y_px, uint64_t now_ms,
                              float viewport_w_px, float viewport_h_px, float dpi_scale,
                              const ToolbarRuntimeState& state,
                              qv::core::CommandBus* cmd_bus,
                              const qv::core::CommandContext& cmd_ctx) noexcept;
    void OnPointerLeave(uint64_t now_ms) noexcept;
    void ForceHide() noexcept;
    void ForceShowNow() noexcept;

    void Emit(qv::rhi::ISdfUiBatcher& batcher,
              const UiTokens& tokens,
              float viewport_w_px,
              float viewport_h_px,
              const ToolbarRuntimeState& state,
              const qv::core::CommandBus* cmd_bus) noexcept;

    bool IsVisible() const noexcept { return opacity_ > 0.005f && !bar_hidden_by_width_; }
    bool IsAnimating() const noexcept { return animating_; }
    float Opacity() const noexcept { return opacity_; }
    bool IsSpeedPopupOpen() const noexcept { return speed_popup_open_; }
    void SetSpeedPopupOpen(bool open) noexcept { speed_popup_open_ = open; }
    bool HitTestInteractive(float x_px, float y_px) const noexcept;
    bool GetHoveredTooltip(Rect& out_anchor_rect, std::string_view& out_text) const noexcept;

private:
    bool IsInHoverTriggerZone(float x_px, float y_px,
                              float viewport_w_px, float viewport_h_px, float dpi_scale,
                              const ToolbarRuntimeState& state) const noexcept;
    void ComputePlaybackBarLayout(float viewport_w_px,
                                  float dpi_scale,
                                  const ToolbarRuntimeState& state,
                                  const Rect& capsule_rect,
                                  Rect& out_scrub_rect,
                                  Rect& out_frame_pill_rect,
                                  Rect& out_speed_capsule_rect) const noexcept;
    void EmitPlaybackBar(qv::rhi::ISdfUiBatcher& batcher,
                         const UiTokens& tokens,
                         const ToolbarRuntimeState& state) noexcept;
    bool StepLiquidDroplet(float dt_sec, float dpi_scale, bool anim_enabled) noexcept;
    void EmitLiquidDroplet(qv::rhi::ISdfUiBatcher& batcher,
                           const UiTokens& tokens) noexcept;

    ToolbarLayoutConfig              config_{};
    mutable std::vector<ToolbarResolvedSlot> slots_;
    Rect                             capsule_rect_{};
    Rect                             scrub_rect_{};
    Rect                             frame_pill_rect_{};
    Rect                             speed_capsule_rect_{};
    Rect                             speed_item_rects_[6]{};

    float                            opacity_ = 0.0f;
    bool                             pointer_in_zone_ = false;
    bool                             animating_ = false;
    bool                             bar_hidden_by_width_ = false;
    bool                             speed_popup_open_ = false;
    bool                             scrub_hovered_ = false;
    bool                             scrub_dragging_ = false;
    int32_t                          hovered_slot_ = -1;
    int32_t                          pressed_slot_ = -1;
    int32_t                          hovered_speed_idx_ = -1;
    uint64_t                         leave_start_ms_ = 0;
    uint64_t                         last_update_ms_ = 0;

    // Spring-driven liquid droplet lens (hover/active) & press ripple (zero cost when idle).
    bool                             lens_initialized_ = false;
    float                            lens_cx_ = 0.0f;
    float                            lens_w_ = 0.0f;
    float                            lens_vx_ = 0.0f;
    float                            lens_vw_ = 0.0f;
    float                            lens_alpha_ = 0.0f;
    float                            ripple_cx_ = 0.0f;
    float                            ripple_cy_ = 0.0f;
    float                            ripple_t_ = 1.0f;
};

} // namespace qv::ui
