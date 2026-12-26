#pragma once
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/ui_layout.h"
#include "qv_ui/ui_tokens.h"
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace qv::ui {

// GPU SDF liquid-glass radial gesture wheel (4-way or 8-way), v6-calibrated visuals.
// Anchored strictly at InputArbiter's edge-clamped visual_center_px (Contract 03#5).
// Emits strictly 0 primitives when inactive (0.00 ms idle GPU cost).
class GestureWheelView {
public:
    static constexpr size_t kMaxSectors = 8u;
    static constexpr float  kCancelDeadzoneDp = 28.0f;
    static constexpr float  kOuterRadius4Dp = 114.0f;
    static constexpr float  kOuterRadius8Dp = 138.0f;

    void ShowOrUpdate(float center_x_px,
                      float center_y_px,
                      uint32_t sector_count,
                      int32_t active_sector,
                      std::span<const std::string_view> sector_labels,
                      std::span<const std::string_view> sector_icons = {},
                      float cursor_dx_px = 0.0f,
                      float cursor_dy_px = 0.0f) noexcept;

    void Hide() noexcept;

    bool IsActive() const noexcept { return active_; }
    uint32_t SectorCount() const noexcept { return sector_count_; }
    int32_t ActiveSector() const noexcept { return active_sector_; }
    float VisualCenterX() const noexcept { return center_x_px_; }
    float VisualCenterY() const noexcept { return center_y_px_; }
    float CursorOffsetX() const noexcept { return cursor_dx_px_; }
    float CursorOffsetY() const noexcept { return cursor_dy_px_; }
    std::string_view SectorLabel(size_t index) const noexcept {
        return (index < kMaxSectors) ? std::string_view(sector_labels_[index]) : std::string_view{};
    }

    // Computes outer wheel radius in physical pixels for current mode and DPI.
    float OuterRadiusPx(float dpi_scale) const noexcept;

    // Emits the wheel; strictly 0 primitives when !IsActive().
    void Emit(qv::rhi::ISdfUiBatcher& batcher,
              const UiTokens& tokens,
              float viewport_w_px,
              float viewport_h_px) noexcept;

private:
    bool                                 active_ = false;
    uint32_t                             sector_count_ = 8u;
    int32_t                              active_sector_ = -1; // -1 = center cancel deadzone
    float                                center_x_px_ = 0.0f;
    float                                center_y_px_ = 0.0f;
    float                                cursor_dx_px_ = 0.0f;
    float                                cursor_dy_px_ = 0.0f;
    std::array<std::string, kMaxSectors> sector_labels_{};
    std::array<std::string, kMaxSectors> sector_icons_{};
};

} // namespace qv::ui
