#pragma once
#include "qv_rhi/rhi_device.h"
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/filmstrip_policy.h"
#include "qv_ui/ui_layout.h"
#include "qv_ui/ui_tokens.h"
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace qv::ui {

enum class GalleryMode : uint8_t {
    Hidden    = 0,
    Filmstrip = 1,
    FullGrid  = 2
};

enum class GalleryViewStyle : uint8_t {
    Grid   = 0,
    Detail = 1
};

struct GalleryItemView {
    std::string_view name_utf8{};
    std::string_view ext_upper{};
    uint64_t         size_bytes = 0;
    bool             is_cloud_placeholder = false;
};

struct GalleryThumbInfo {
    qv::rhi::RhiTextureHandle tex_handle = qv::rhi::kInvalidTexture;
    uint32_t                  tex_w = 0;
    uint32_t                  tex_h = 0;
};

using GalleryThumbLookupFn = GalleryThumbInfo (*)(void* ctx, size_t item_index, uint32_t desired_tier_px);
using GalleryVisibleRangeFn = void (*)(void* ctx, size_t first_idx, size_t last_idx,
                                       size_t center_idx, uint32_t desired_tier_px);

struct GalleryDataSource {
    std::span<const GalleryItemView> items{};
    int32_t                          active_nav_index = -1;
    uint32_t                         main_img_oriented_w = 0;
    uint32_t                         main_img_oriented_h = 0;
    bool                             always_show_filmstrip = false;
    GalleryThumbLookupFn             lookup_thumb = nullptr;
    GalleryVisibleRangeFn            notify_visible_range = nullptr;
    void*                            user_ctx = nullptr;
};

struct GalleryAction {
    bool    consumed = false;
    bool    needs_redraw = false;
    bool    closed_overlay = false;
    bool    allow_window_drag = false;
    int32_t open_index = -1; // >= 0 when user clicks/activates an item to view
};

// Pure C++23 Gallery & Filmstrip view consuming M3-B1 widgets (FrostedPanel, Button, Slider,
// SegmentedControl, Toggle, ScrollBar).
class GalleryView {
public:
    static constexpr float    kHotspotWidthDp = 400.0f;
    static constexpr float    kHotspotHeightDp = 40.0f;
    static constexpr float    kLeaveToleranceDp = 40.0f;
    static constexpr float    kBottomBarHeightDp = 32.0f;
    static constexpr float    kThumbMinPx = 80.0f;
    static constexpr float    kThumbMaxPx = 300.0f;
    static constexpr float    kThumbTierThresholdPx = 210.0f;
    static constexpr uint32_t kThumbTierSmall = 320u;
    static constexpr uint32_t kThumbTierLarge = 512u;
    static constexpr uint64_t kSliderDebounceMs = 150u;
    static constexpr uint64_t kRecenterCooldownMs = 3000u;

    GalleryMode Mode() const noexcept { return mode_; }
    GalleryViewStyle ViewStyle() const noexcept { return view_style_; }
    bool IsVisible() const noexcept { return mode_ != GalleryMode::Hidden; }
    bool IsFilmstrip() const noexcept { return mode_ == GalleryMode::Filmstrip; }
    bool IsFullGrid() const noexcept { return mode_ == GalleryMode::FullGrid; }
    bool IsPinned() const noexcept { return pinned_; }
    bool IsTopHotspotActive() const noexcept { return hovering_hotspot_ && mode_ == GalleryMode::Hidden; }
    uint32_t AppliedThumbTierPx() const noexcept { return applied_thumb_tier_; }
    float PreferredThumbSizePx() const noexcept { return preferred_thumb_px_; }
    bool IsAutoColumns() const noexcept { return auto_cols_; }
    int32_t SelectedIndex() const noexcept { return selected_index_; }
    const FilmstripPolicy& Policy() const noexcept { return policy_; }

    void Open(GalleryMode target_mode, int32_t active_index, uint64_t now_ms) noexcept;
    void Close(bool by_user = true) noexcept;
    void ToggleFullGrid(int32_t active_index, uint64_t now_ms) noexcept;
    void ToggleFilmstrip(int32_t active_index, uint64_t now_ms) noexcept;
    void SetPinned(bool pinned) noexcept;
    void SetViewStyle(GalleryViewStyle style) noexcept { view_style_ = style; }
    void SetPreferredThumbSizePx(float size_px, uint64_t now_ms) noexcept;
    void SetAutoColumns(bool enabled) noexcept { auto_cols_ = enabled; }

    // Modal suspend hook (Settings/Crop/Help/etc.).
    void SetModalSuspended(bool suspended, bool always_show_cfg, int32_t active_index, uint64_t now_ms) noexcept;

    // Height reserved at top of viewport when Filmstrip is pinned (0 when unpinned or hidden).
    float PinnedTopInsetPx(float viewport_w_px, float viewport_h_px, float dpi_scale,
                           uint32_t img_w, uint32_t img_h) const noexcept;

    // Current filmstrip visual height in physical pixels (0 when Hidden).
    float FilmstripHeightPx(float viewport_w_px, float viewport_h_px, float dpi_scale,
                            uint32_t img_w, uint32_t img_h) const noexcept;

    // In pinned filmstrip mode, Left/Right arrows yield to main canvas image flipping.
    bool ShouldYieldArrowKeysToCanvas() const noexcept {
        return mode_ == GalleryMode::Filmstrip && pinned_;
    }

    size_t MultiSelectedCount() const noexcept;
    bool IsMultiSelected(size_t index) const noexcept;
    void ClearMultiSelection() noexcept;

    // Periodic tick for window-size suspend policy, 3000ms recenter cooldown, and 150ms slider tier debounce.
    bool Update(uint64_t now_ms,
                float viewport_w_px, float viewport_h_px, float dpi_scale,
                const GalleryDataSource& src) noexcept;

    GalleryAction OnPointerMove(float x_px, float y_px, uint64_t now_ms,
                                float viewport_w_px, float viewport_h_px, float dpi_scale,
                                const GalleryDataSource& src) noexcept;

    GalleryAction OnPointerDown(float x_px, float y_px, uint64_t now_ms,
                                bool ctrl_down, bool shift_down, bool is_double_click,
                                float viewport_w_px, float viewport_h_px, float dpi_scale,
                                const GalleryDataSource& src) noexcept;

    GalleryAction OnPointerUp(float x_px, float y_px, uint64_t now_ms,
                              float viewport_w_px, float viewport_h_px, float dpi_scale,
                              const GalleryDataSource& src) noexcept;

    GalleryAction OnWheel(float x_px, float y_px, float delta_y, uint64_t now_ms,
                          float viewport_w_px, float viewport_h_px, float dpi_scale,
                          const GalleryDataSource& src) noexcept;

    // Pure virtual-key codes (using standard VK values: Left=0x25, Up=0x26, Right=0x27, Down=0x28, Return=0x0D, Escape=0x1B).
    GalleryAction OnKeyDown(uint32_t vk_code, uint64_t now_ms,
                            float viewport_w_px, float viewport_h_px, float dpi_scale,
                            const GalleryDataSource& src) noexcept;

    void OnPointerLeave(uint64_t now_ms) noexcept;

    void Emit(qv::rhi::ISdfUiBatcher& batcher,
              const UiTokens& tokens,
              float viewport_w_px, float viewport_h_px,
              const GalleryDataSource& src) noexcept;

private:
    struct GridMetrics {
        int32_t cols = 4;
        int32_t rows = 0;
        float   pad_px = 16.0f;
        float   gap_px = 12.0f;
        float   cell_w = 140.0f;
        float   cell_h = 140.0f;
        float   content_h = 0.0f;
        float   bar_h = 36.0f;
        Rect    grid_rect{};
        Rect    bar_rect{};
        Rect    grid_btn_rect{};
        Rect    detail_btn_rect{};
        Rect    auto_rect{};
        Rect    slider_rect{};
        Rect    close_rect{};
        Rect    scrollbar_rect{};
    };

    struct FilmMetrics {
        float cell_px = 120.0f;
        float gap_px = 12.0f;
        float side_margin_px = 40.0f;
        float strip_h_px = 150.0f;
        Rect  strip_rect{};
        Rect  thumbs_clip{};
        Rect  pin_rect{};
        Rect  left_arrow_rect{};
        Rect  right_arrow_rect{};
        Rect  handle_rect{};
    };

    FilmMetrics ComputeFilmMetrics(float vp_w, float vp_h, float dpi,
                                   const GalleryDataSource& src) const noexcept;
    GridMetrics ComputeGridMetrics(float vp_w, float vp_h, float dpi, size_t count) const noexcept;
    int32_t HitTestFilmstripItem(float x_px, float y_px, const FilmMetrics& fm, size_t count) const noexcept;
    int32_t HitTestGridItem(float x_px, float y_px, const GridMetrics& gm, size_t count,
                            bool& out_hit_checkbox) const noexcept;
    void EnsureSelectionVisibleFilmstrip(const FilmMetrics& fm, size_t count) noexcept;
    void EnsureSelectionVisibleGrid(const GridMetrics& gm, size_t count) noexcept;
    void ToggleMultiSelect(size_t index, size_t total, bool shift_range) noexcept;

    void EmitFilmstrip(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens,
                       float vp_w, float vp_h, const GalleryDataSource& src) noexcept;
    void EmitFullGrid(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens,
                      float vp_w, float vp_h, const GalleryDataSource& src) noexcept;
    static void EmitThumbQuadAspectFill(qv::rhi::ISdfUiBatcher& batcher,
                                        const GalleryThumbInfo& th,
                                        const Rect& dst_rect,
                                        const Rect& clip_rect,
                                        float radius_px,
                                        float opacity) noexcept;

    GalleryMode          mode_ = GalleryMode::Hidden;
    GalleryViewStyle     view_style_ = GalleryViewStyle::Grid;
    FilmstripPolicy      policy_{};
    bool                 pinned_ = false;
    bool                 auto_cols_ = true;
    float                preferred_thumb_px_ = 150.0f;
    uint32_t             applied_thumb_tier_ = kThumbTierSmall;
    bool                 slider_tier_dirty_ = false;
    uint64_t             slider_last_change_ms_ = 0u;

    int32_t              selected_index_ = -1;
    int32_t              hovered_index_ = -1;
    int32_t              last_synced_nav_ = -2;
    int32_t              multi_anchor_ = -1;
    std::vector<uint8_t> multi_selected_;

    float                film_scroll_x_ = 0.0f;
    float                film_max_scroll_x_ = 0.0f;
    float                grid_scroll_y_ = 0.0f;
    float                grid_max_scroll_y_ = 0.0f;

    uint64_t             last_user_scroll_ms_ = 0u;
    bool                 recenter_pending_ = false;
    bool                 hovering_hotspot_ = false;
    bool                 pin_hovered_ = false;
    bool                 arrow_left_hovered_ = false;
    bool                 arrow_right_hovered_ = false;
    bool                 handle_hovered_ = false;
    bool                 dragging_handle_ = false;
    float                handle_drag_start_y_ = 0.0f;

    int32_t              seg_hovered_ = -1;
    bool                 auto_hovered_ = false;
    bool                 slider_hovered_ = false;
    bool                 slider_dragging_ = false;
    bool                 close_hovered_ = false;
    bool                 scrollbar_hovered_ = false;
    bool                 scrollbar_dragging_ = false;
    float                scrollbar_drag_offset_y_ = 0.0f;
};

} // namespace qv::ui
