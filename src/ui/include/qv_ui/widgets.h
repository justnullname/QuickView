#pragma once
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/ui_layout.h"
#include "qv_ui/ui_tokens.h"
#include <cstdint>
#include <span>
#include <string_view>

namespace qv::ui::widgets {

enum class ButtonVariant : uint8_t {
    IconGhost = 0,
    Pill      = 1,
    Primary   = 2,
    Secondary = 3,
    Danger    = 4
};

struct ButtonOpts {
    ButtonVariant    variant = ButtonVariant::IconGhost;
    std::string_view label{};
    std::string_view icon_id{};
    bool             hovered = false;
    bool             pressed = false;
    bool             active = false;   // checked / toggled-on state
    bool             disabled = false;
    bool             bold_label = false;
    bool             mono_label = false;
    bool             pill_shape = false;
    uint32_t         badge_count = 0;  // 0 = hidden, >99 displays "99+"
    bool             badge_highlight = false;
    float            opacity = 1.0f;
    float            icon_size_dp = 16.0f;
    float            font_size_dip_override = 0.0f;
    uint32_t         fg_override_rgba8 = 0u; // Optional high-contrast ink override (e.g. over radial glow)
};

enum class ToggleVariant : uint8_t {
    Switch   = 0,
    Checkbox = 1
};

struct ToggleOpts {
    ToggleVariant    variant = ToggleVariant::Switch;
    std::string_view label{};
    bool             checked = false;
    bool             hovered = false;
    bool             disabled = false;
    float            opacity = 1.0f;
};

enum class SliderVariant : uint8_t {
    Standard = 0,
    ScrubBar = 1,
    Pill     = 2
};

struct SliderOpts {
    SliderVariant variant = SliderVariant::Standard;
    float         value_01 = 0.0f; // normalized [0, 1]
    bool          hovered = false;
    bool          dragging = false;
    bool          paused_tint = false; // orange accent for paused animation scrub
    float         opacity = 1.0f;
};

struct PillSliderOpts {
    float            value_01 = 0.0f; // normalized [0, 1]
    std::string_view value_text{};
    bool             hovered = false;
    bool             editing = false;
    int8_t           sub_hover = 0; // 0=none, 1=left<, 2=body, 3=right>
    float            opacity = 1.0f;
};

struct SegmentedOpts {
    std::span<const std::string_view> items{};
    int32_t                           selected_index = 0;
    int32_t                           hovered_index = -1;
    float                             opacity = 1.0f;
};

struct ScrollBarOpts {
    float content_ratio = 1.0f; // viewport / content in (0, 1]
    float scroll_pos_01 = 0.0f; // [0, 1]
    bool  vertical = true;
    bool  hovered = false;
    bool  dragging = false;
    float opacity = 1.0f;
};

// Emits a surface primitive from UiTokens, with optional smooth-min partner capsule fusion.
void DrawSurface(qv::rhi::ISdfUiBatcher& batcher,
                 const UiTokens& tokens,
                 SurfaceVariant variant,
                 const Rect& rect_px,
                 float corner_radius_px = -1.0f,
                 float opacity = 1.0f,
                 const Rect* smin_partner_rect = nullptr,
                 float smin_partner_radius_px = -1.0f,
                 float smin_k_px = 0.0f) noexcept;

void DrawButton(qv::rhi::ISdfUiBatcher& batcher,
                const UiTokens& tokens,
                const Rect& rect_px,
                const ButtonOpts& opts) noexcept;

void DrawToggle(qv::rhi::ISdfUiBatcher& batcher,
                const UiTokens& tokens,
                const Rect& rect_px,
                const ToggleOpts& opts) noexcept;

void DrawSlider(qv::rhi::ISdfUiBatcher& batcher,
                const UiTokens& tokens,
                const Rect& rect_px,
                const SliderOpts& opts) noexcept;

void DrawPillSlider(qv::rhi::ISdfUiBatcher& batcher,
                    const UiTokens& tokens,
                    const Rect& rect_px,
                    const PillSliderOpts& opts) noexcept;

// Computes normalized [0, 1] value from pointer X within a slider rect.
float SliderValueFromX(const Rect& rect_px, float px_x) noexcept;

void DrawSegmentedControl(qv::rhi::ISdfUiBatcher& batcher,
                          const UiTokens& tokens,
                          const Rect& rect_px,
                          const SegmentedOpts& opts) noexcept;

// Returns hovered segment index [0..count-1], or -1 if outside.
int32_t HitTestSegmentedControl(const Rect& rect_px, size_t count, float px_x, float px_y) noexcept;

void DrawScrollBar(qv::rhi::ISdfUiBatcher& batcher,
                   const UiTokens& tokens,
                   const Rect& track_rect_px,
                   const ScrollBarOpts& opts) noexcept;

void DrawBadge(qv::rhi::ISdfUiBatcher& batcher,
               const UiTokens& tokens,
               float anchor_right_px,
               float anchor_top_px,
               uint32_t count,
               bool highlight = false,
               float opacity = 1.0f) noexcept;

void DrawDivider(qv::rhi::ISdfUiBatcher& batcher,
                 const UiTokens& tokens,
                 const Rect& rect_px,
                 bool vertical = true,
                 float opacity = 1.0f) noexcept;

void DrawTooltip(qv::rhi::ISdfUiBatcher& batcher,
                 const UiTokens& tokens,
                 const Rect& anchor_rect_px,
                 const Rect& viewport_rect_px,
                 std::string_view text_utf8,
                 float opacity = 1.0f,
                 const Rect* avoid_rect_px = nullptr) noexcept;

// Formats badge count into caller buffer ("1".."99", or "99+" when count > 99).
std::string_view FormatBadgeCount(uint32_t count, char buf[8]) noexcept;

} // namespace qv::ui::widgets
