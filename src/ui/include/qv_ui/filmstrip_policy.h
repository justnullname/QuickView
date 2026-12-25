#pragma once
#include <algorithm>
#include <cstdint>

namespace qv::ui {

enum class FilmstripSuspendReason : uint16_t {
    None           = 0,
    WindowTooSmall = 1u << 0,
    ModalOverlay   = 1u << 1,
    CropMode       = 1u << 2,
    Settings       = 1u << 3,
    Slideshow      = 1u << 4,
    Help           = 1u << 5,
    Compare        = 1u << 6,
    Peek           = 1u << 7,
    Overlay        = 1u << 8,
};

// Pure policy state machine aligned with QuickView v6 FilmstripPolicy rules:
// - Auto-suspends when client area < 360x280dp or modal overlay is active.
// - Restores pinned filmstrip cleanly when all suspend reasons clear.
// - On narrow portrait windows, guarantees main image >= 55% height while keeping cell >= 80dp.
struct FilmstripPolicy {
    static constexpr float kMinLogicalWidthDp = 360.0f;
    static constexpr float kMinLogicalHeightDp = 280.0f;
    static constexpr float kMinCellSizeDp = 80.0f;
    static constexpr float kDefaultCellSizeDp = 120.0f;
    static constexpr float kMinCanvasHeightRatio = 0.55f;

    uint16_t suspend_mask = 0u;
    bool     dismissed_by_user = false;
    bool     was_visible_before_suspend = false;
    bool     was_pinned_before_suspend = false;

    bool IsSuspended() const noexcept { return suspend_mask != 0u; }
    bool HasReason(FilmstripSuspendReason r) const noexcept {
        return (suspend_mask & static_cast<uint16_t>(r)) != 0u;
    }

    static bool IsWindowLargeEnough(float viewport_w_px, float viewport_h_px, float dpi_scale) noexcept {
        const float s = (dpi_scale > 0.25f) ? dpi_scale : 1.0f;
        return viewport_w_px >= kMinLogicalWidthDp * s && viewport_h_px >= kMinLogicalHeightDp * s;
    }

    bool BeginSuspend(FilmstripSuspendReason reason,
                      bool currently_visible_filmstrip,
                      bool currently_pinned) noexcept {
        const uint16_t bit = static_cast<uint16_t>(reason);
        if (bit == 0u) return false;
        const bool was_suspended = (suspend_mask != 0u);
        if (!was_suspended) {
            was_visible_before_suspend = currently_visible_filmstrip;
            was_pinned_before_suspend = currently_pinned;
        }
        suspend_mask |= bit;
        return !was_suspended || currently_visible_filmstrip;
    }

    bool EndSuspend(FilmstripSuspendReason reason,
                    bool always_show_config,
                    bool& out_should_restore_pinned) noexcept {
        out_should_restore_pinned = false;
        if (!HasReason(reason)) return false;
        suspend_mask &= static_cast<uint16_t>(~static_cast<uint16_t>(reason));
        if (suspend_mask != 0u) return false;

        const bool restore = (was_visible_before_suspend && was_pinned_before_suspend) ||
                             (always_show_config && !dismissed_by_user);
        was_visible_before_suspend = false;
        was_pinned_before_suspend = false;
        out_should_restore_pinned = restore;
        return restore;
    }

    // Computes adaptive filmstrip cell height in DIP:
    // preserves at least 55% viewport height for the main image on height-constrained portrait views,
    // clamped at >= 80dp minimum cell size.
    static float ComputeAdaptiveCellDp(float preferred_cell_dp,
                                       float viewport_w_px,
                                       float viewport_h_px,
                                       float dpi_scale,
                                       uint32_t img_oriented_w,
                                       uint32_t img_oriented_h) noexcept {
        const float s = (dpi_scale > 0.25f) ? dpi_scale : 1.0f;
        const float pref = std::max(kMinCellSizeDp, preferred_cell_dp);
        if (viewport_w_px <= 1.0f || viewport_h_px <= 1.0f || img_oriented_w == 0u || img_oriented_h == 0u) {
            return pref;
        }
        constexpr float kGapRatio = 0.10f;
        const float extra_pad_px = 3.0f * s;
        const float pref_strip_px = (pref * (1.0f + 2.0f * kGapRatio)) * s + 2.0f * extra_pad_px;
        const float eff_h = std::max(1.0f, viewport_h_px - pref_strip_px);
        const float scale_w = viewport_w_px / static_cast<float>(img_oriented_w);
        const float scale_h = eff_h / static_cast<float>(img_oriented_h);
        if (scale_h < scale_w) {
            const float max_strip_px = viewport_h_px * (1.0f - kMinCanvasHeightRatio);
            const float max_cell_dp = ((max_strip_px - 2.0f * extra_pad_px) / s) / (1.0f + 2.0f * kGapRatio);
            return std::max(kMinCellSizeDp, std::min(pref, max_cell_dp));
        }
        return pref;
    }
};

} // namespace qv::ui
