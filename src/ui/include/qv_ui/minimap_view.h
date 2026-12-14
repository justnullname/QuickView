#pragma once
#include "qv_core/config_store.h"
#include "qv_core/types.h"
#include "qv_rhi/rhi_device.h"
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/i18n_strings.h"
#include "qv_ui/ui_layout.h"
#include "qv_ui/ui_tokens.h"
#include <algorithm>
#include <cstdint>
#include <string_view>

namespace qv::ui {

enum class MinimapOverride : uint8_t {
    Auto = 0, // Show automatically when image overflows viewport (if auto_enabled)
    Show = 1, // Force show when overflowing (M key)
    Hide = 2  // Force hide (close button or M key)
};

struct MinimapInput {
    qv::rhi::RhiTextureHandle primary_tex = qv::rhi::kInvalidTexture;
    uint32_t                  oriented_w = 0;
    uint32_t                  oriented_h = 0;
    uint32_t                  ortho_rot_flip = 0; // PackOrthoRotFlipD4(rot, flip)
    float                     zoom_scale = 1.0f;
    float                     pan_x_px = 0.0f;
    float                     pan_y_px = 0.0f;
    float                     viewport_w_px = 0.0f;
    float                     viewport_h_px = 0.0f;
    float                     top_inset_px = 0.0f; // Pinned filmstrip height
    float                     pan_step_normal = 20.0f;
    bool                      invert_wheel = false;
    bool                      auto_enabled = true;
    bool                      suppressed_by_overlay = false;
};

struct MinimapLayout {
    bool  visible = false;
    bool  is_overflow = false;
    Rect  outer_rect{};
    Rect  image_rect{};
    Rect  viewport_box{};
    Rect  close_btn_rect{};
    float fit_scale = 1.0f;
};

struct MinimapAction {
    bool                  consumed = false;
    bool                  needs_redraw = false;
    bool                  closed_minimap = false;
    bool                  pan_changed = false;
    bool                  dock_changed = false;
    qv::core::CursorShape cursor = qv::core::CursorShape::Default;
    float                 new_pan_x_px = 0.0f;
    float                 new_pan_y_px = 0.0f;
};

class MinimapView {
public:
    static constexpr float kMaxSideDp = 150.0f;
    static constexpr float kMinSideDp = 40.0f;
    static constexpr float kTopRightControlOffsetDp = 32.0f;
    static constexpr float kEdgeHitMarginDp = 8.0f;

    MinimapOverride Override() const noexcept { return override_; }
    void SetOverride(MinimapOverride ov) noexcept { override_ = ov; }
    void Toggle(bool currently_visible) noexcept {
        override_ = currently_visible ? MinimapOverride::Hide : MinimapOverride::Show;
    }
    void ResetOverride() noexcept { override_ = MinimapOverride::Auto; }

    void SetDock(uint8_t align_x, uint8_t align_y, float offset_x_dp = 12.0f, float offset_y_dp = 44.0f) noexcept {
        align_x_ = (align_x != 0u) ? 1u : 0u;
        align_y_ = (align_y != 0u) ? 1u : 0u;
        offset_x_dp_ = offset_x_dp;
        offset_y_dp_ = offset_y_dp;
    }

    // Apply ConfigStore minimap settings (0=Auto overflow, 1=Always, 2=Off + dock coordinates).
    void ApplyConfig(const qv::core::AppConfig& cfg) noexcept {
        display_mode_ = std::clamp(cfg.show_navigator, 0, 2);
        SetDock(static_cast<uint8_t>(cfg.navigator_align_x != 0 ? 1 : 0),
                static_cast<uint8_t>(cfg.navigator_align_y != 0 ? 1 : 0),
                cfg.navigator_offset_x, cfg.navigator_offset_y);
        if (display_mode_ == 2) {
            override_ = MinimapOverride::Auto;
        }
    }

    int32_t DisplayMode() const noexcept { return display_mode_; }
    void SetDisplayMode(int32_t mode) noexcept { display_mode_ = std::clamp(mode, 0, 2); }
    uint8_t AlignX() const noexcept { return align_x_; }
    uint8_t AlignY() const noexcept { return align_y_; }
    float OffsetXDp() const noexcept { return offset_x_dp_; }
    float OffsetYDp() const noexcept { return offset_y_dp_; }

    // Pure layout solver (directly unit-testable without GPU).
    MinimapLayout ComputeLayout(const MinimapInput& in, float dpi_scale) const noexcept;

    bool IsVisible(const MinimapInput& in, float dpi_scale) const noexcept {
        return ComputeLayout(in, dpi_scale).visible;
    }
    bool LastVisible() const noexcept { return last_layout_.visible; }
    const MinimapLayout& LastLayout() const noexcept { return last_layout_; }

    MinimapAction OnPointerMove(float x_px, float y_px, const MinimapInput& in, float dpi_scale) noexcept;
    MinimapAction OnPointerDown(float x_px, float y_px, const MinimapInput& in, float dpi_scale) noexcept;
    MinimapAction OnPointerUp() noexcept;
    MinimapAction OnWheel(float x_px, float y_px, float wheel_delta_x, float wheel_delta_y,
                          const MinimapInput& in, float dpi_scale, uint8_t mods = 0u) noexcept;
    void OnPointerLeave() noexcept;
    void CancelDrag() noexcept;
    bool IsDragging() const noexcept { return dragging_view_ || dragging_window_; }

    void Emit(qv::rhi::ISdfUiBatcher& batcher,
              const UiTokens& tokens,
              const MinimapInput& in) noexcept;

private:
    enum class HitTier : uint8_t { None = 0, CloseBtn = 1, Interior = 2, EdgeRing = 3 };
    static HitTier HitTest(float x_px, float y_px, const MinimapLayout& lay, float dpi_scale) noexcept;
    static void ComputePanFromPoint(float px_x, float px_y,
                                    const MinimapLayout& lay,
                                    const MinimapInput& in,
                                    float& out_pan_x, float& out_pan_y) noexcept;

    MinimapOverride override_ = MinimapOverride::Auto;
    int32_t         display_mode_ = 0; // 0=Auto (overflow), 1=Always, 2=Off
    uint8_t         align_x_ = 1u; // Default top-right
    uint8_t         align_y_ = 0u;
    float           offset_x_dp_ = 12.0f;
    float           offset_y_dp_ = 44.0f;
    bool            dragging_view_ = false;
    bool            dragging_window_ = false;
    bool            minimap_hovered_ = false;
    bool            close_hovered_ = false;
    bool            edge_hovered_ = false;
    float           drag_anchor_x_px_ = 0.0f;
    float           drag_anchor_y_px_ = 0.0f;
    float           drag_start_x_px_ = 0.0f;
    float           drag_start_y_px_ = 0.0f;
    mutable MinimapLayout last_layout_{};
};

} // namespace qv::ui
