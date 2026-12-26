#pragma once
#include "qv_core/config_store.h"
#include "qv_core/types.h"
#include "qv_rhi/rhi_device.h"
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/filmstrip_policy.h"
#include "qv_ui/i18n_strings.h"
#include "qv_ui/ui_layout.h"
#include "qv_ui/ui_tokens.h"
#include <cstdint>
#include <span>
#include <string>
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
    std::string_view full_path_utf8{};
    std::string_view format_utf8{};
    uint64_t         size_bytes = 0;
    int64_t          mtime_100ns = 0; // Windows FILETIME 100ns ticks since 1601-01-01
    uint32_t         image_width = 0;
    uint32_t         image_height = 0;
    float            entropy_bits = 0.0f;
    bool             is_cloud_placeholder = false;
};

struct GalleryConfig {
    int32_t  trigger_mode = 1;                  // 0=Hover Auto, 1=Hover Hotspot Delay, 2=Click Hotspot, 3=Disabled
    bool     always_show_filmstrip = false;
    bool     expand_on_click_only = true;
    bool     keep_visible_on_thumb_click = false;
    float    trigger_area_height_dp = 20.0f;
    float    dwell_time_sec = 0.18f;
    float    exit_delay_sec = 0.80f;
    int32_t  thumbnail_size_px = 0;             // 0=Auto columns, >0=manual px
    float    filmstrip_height_dp = 140.0f;
    int32_t  view_style = 0;                    // 0=Grid, 1=Detail
    float    backdrop_opacity_pct = 0.0f;       // 0=default UiTokens opacity, 10..100=override %
    uint32_t detail_columns_mask = 0x3Fu;       // bit0=Res, bit1=Size, bit2=Format, bit3=Loc, bit4=Modified, bit5=Entropy
};

struct GalleryPendingWriteback {
    bool    thumb_size_dirty = false;
    int32_t thumb_size_px = 0;
    bool    view_style_dirty = false;
    int32_t view_style = 0;
    bool    pin_dirty = false;
    bool    always_show_filmstrip = false;
    bool    filmstrip_height_dirty = false;
    float   filmstrip_height_dp = 140.0f;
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
    int32_t                          local_utc_offset_minutes = 0;
    GalleryThumbLookupFn             lookup_thumb = nullptr;
    GalleryVisibleRangeFn            notify_visible_range = nullptr;
    void*                            user_ctx = nullptr;
};

struct GalleryAction {
    bool                  consumed = false;
    bool                  needs_redraw = false;
    bool                  closed_overlay = false;
    bool                  allow_window_drag = false;
    int32_t               open_index = -1; // >= 0 when user clicks/activates an item to view
    qv::core::CursorShape cursor = qv::core::CursorShape::Default;
};

// Pure C++23 Gallery & Filmstrip view consuming M3-B1 widgets (FrostedPanel, Button, Slider,
// SegmentedControl, Toggle, ScrollBar).
class GalleryView {
public:
    static constexpr float    kHotspotWidthDp = 400.0f;
    static constexpr float    kHotspotHeightDp = 40.0f;
    static constexpr float    kHotspotIconSizeDp = 18.0f;
    static constexpr float    kHotspotIconYDp = 8.0f;
    static constexpr float    kLeaveToleranceDp = 40.0f;
    static constexpr float    kFilmstripTopMarginDp = 8.0f;
    static constexpr float    kBottomBarHeightDp = 38.0f;
    static constexpr float    kResizeBorderHitDp = 5.0f;
    static constexpr float    kThumbMinPx = 80.0f;
    static constexpr float    kThumbMaxPx = 300.0f;
    static constexpr float    kThumbAutoResetPx = 140.0f;
    static constexpr float    kThumbTierThresholdPx = 210.0f;
    static constexpr float    kThumbMicroMaxCellPx = 125.0f;
    static constexpr uint32_t kThumbTierMicro = 160u;
    static constexpr uint32_t kThumbTierSmall = 320u;
    static constexpr uint32_t kThumbTierLarge = 512u;
    static uint32_t ResolveThumbTierPx(float pref_dp, float dpi_scale) noexcept;
    static constexpr uint64_t kSliderDebounceMs = 150u;
    static constexpr uint64_t kRecenterCooldownMs = 3000u;

    GalleryMode Mode() const noexcept { return mode_; }
    GalleryViewStyle ViewStyle() const noexcept { return view_style_; }
    bool IsVisible() const noexcept { return mode_ != GalleryMode::Hidden; }
    bool IsFilmstrip() const noexcept { return mode_ == GalleryMode::Filmstrip; }
    bool IsFullGrid() const noexcept { return mode_ == GalleryMode::FullGrid; }
    bool IsPinned() const noexcept { return pinned_; }
    bool IsTopHotspotActive() const noexcept { return hovering_hotspot_ && mode_ == GalleryMode::Hidden; }
    bool IsTopHotspotVisualVisible() const noexcept;
    bool NeedsAnimTick() const noexcept;
    bool IsDraggingAny() const noexcept;
    uint32_t AppliedThumbTierPx() const noexcept { return applied_thumb_tier_; }
    float PreferredThumbSizePx() const noexcept { return preferred_thumb_px_; }
    float FilmstripHeightDp() const noexcept { return cfg_.filmstrip_height_dp; }
    bool IsAutoColumns() const noexcept { return auto_cols_; }
    int32_t SelectedIndex() const noexcept { return selected_index_; }
    int32_t HoveredIndex() const noexcept { return hovered_index_; }
    float FilmstripScrollX() const noexcept { return film_scroll_x_; }
    float GridScrollY() const noexcept { return grid_scroll_y_; }
    const FilmstripPolicy& Policy() const noexcept { return policy_; }

    void Open(GalleryMode target_mode, int32_t active_index, uint64_t now_ms) noexcept;
    void Close(bool by_user = true) noexcept;
    void ToggleFullGrid(int32_t active_index, uint64_t now_ms) noexcept;
    void ToggleFilmstrip(int32_t active_index, uint64_t now_ms) noexcept;
    void SetPinned(bool pinned) noexcept;
    void SetViewStyle(GalleryViewStyle style) noexcept { view_style_ = style; }
    void SetPreferredThumbSizePx(float size_px, uint64_t now_ms) noexcept;
    void SetAutoColumns(bool enabled) noexcept { auto_cols_ = enabled; }
    void SetDoubleClickWindowMs(uint32_t ms) noexcept { dblclick_window_ms_ = (ms > 0u) ? ms : 500u; }
    void CancelDrag() noexcept;

    void ApplyConfig(const qv::core::AppConfig& cfg, bool apply_startup_state = false) noexcept;
    void SetConfig(const GalleryConfig& cfg, bool apply_startup_state = false) noexcept;
    const GalleryConfig& Config() const noexcept { return cfg_; }
    bool ConsumePendingConfigWriteback(GalleryPendingWriteback& out) noexcept;

    // 6-column detail formatter & 8-language localized labels (pure C++23, directly unit-testable).
    static int32_t ComputeDetailColumnCount(float avail_w_px, float dpi_scale, uint32_t columns_mask) noexcept;
    static std::string_view ParentDirPathUtf8(std::string_view full_path) noexcept;
    static std::string FormatDetailMetadataLine(const GalleryItemView& item,
                                                uint32_t columns_mask,
                                                Language lang,
                                                int32_t utc_offset_minutes = 0,
                                                bool include_location = true) noexcept;
    static std::string FormatFileTimeUtc(int64_t filetime_100ns) noexcept;
    static std::string FormatFileTimeLocal(int64_t filetime_100ns, int32_t utc_offset_minutes) noexcept;
    static std::string_view LocalizedAutoLabel(Language lang) noexcept;
    static std::string FormatSelectedCount(size_t count, Language lang) noexcept;
    static std::string_view LocalizedCloudBadge(Language lang) noexcept;
    static std::string_view LocalizedEmptyState(Language lang) noexcept;
    static std::string_view LocalizedPinTooltip(bool pinned, Language lang) noexcept;
    bool GetHoveredTooltip(Rect& out_anchor, std::string_view& out_text, Language lang,
                           const GalleryDataSource* src = nullptr) const noexcept;

    // Modal suspend hook (Settings/Crop/Help/Compare/Peek/Overlay).
    void SetModalSuspended(bool suspended, bool always_show_cfg, int32_t active_index, uint64_t now_ms,
                           FilmstripSuspendReason reason = FilmstripSuspendReason::ModalOverlay) noexcept;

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

    // Periodic tick for window-size suspend policy, 3000ms recenter cooldown, inertia, dwell, and 150ms slider tier debounce.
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
                          const GalleryDataSource& src, uint8_t mods = 0u) noexcept;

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
        int32_t min_cols = 2;
        int32_t max_cols = 12;
        float   pad_px = 16.0f;
        float   gap_px = 12.0f;
        float   avail_w_px = 100.0f;
        float   cell_w = 140.0f;
        float   cell_h = 140.0f;
        float   content_h = 0.0f;
        float   bar_h = 36.0f;
        float   checkbox_hit_px = 26.0f;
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
        float cell_y_px = 16.0f;
        float gap_px = 12.0f;
        float side_margin_px = 40.0f;
        float strip_h_px = 150.0f;
        float island_r = 18.0f;
        Rect  strip_rect{};
        Rect  thumbs_clip{};
        Rect  pin_rect{};
        Rect  left_arrow_rect{};
        Rect  right_arrow_rect{};
        Rect  handle_rect{};
    };

    // Hotspot helpers (implemented in gallery_hotspot.cpp)
    Rect ComputeHotspotNeckRect(float vp_w, float dpi) const noexcept;
    Rect ComputeHotspotIconRect(float vp_w, float dpi) const noexcept;
    Rect ComputeHotspotIconHitRect(float vp_w, float dpi) const noexcept;
    GalleryAction UpdateHotspotOnMove(float x_px, float y_px, uint64_t now_ms,
                                      float vp_w, float vp_h, float dpi,
                                      const GalleryDataSource& src) noexcept;
    GalleryAction TryClickHotspot(float x_px, float y_px, uint64_t now_ms,
                                  float vp_w, float vp_h, float dpi,
                                  const GalleryDataSource& src) noexcept;
    void EmitTopHotspot(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens,
                        float vp_w, float vp_h) noexcept;

    // Grid input & card geometry helpers (implemented in gallery_grid_input.cpp)
    Rect ComputeGridCellRect(const GridMetrics& gm, size_t idx) const noexcept;
    Rect ComputeDetailThumbRect(const Rect& cell, float dpi) const noexcept;
    Rect ComputeCardPreviewBtnRect(const Rect& cell, float dpi) const noexcept;
    int32_t HitTestGridItem(float x_px, float y_px, const GridMetrics& gm, size_t count,
                            float dpi, bool& out_hit_checkbox, bool& out_hit_preview,
                            bool& out_hit_detail_thumb) const noexcept;
    GalleryAction OnGridPointerMove(float x_px, float y_px, uint64_t now_ms,
                                    float vp_w, float vp_h, float dpi,
                                    const GalleryDataSource& src) noexcept;
    GalleryAction OnGridPointerDown(float x_px, float y_px, uint64_t now_ms,
                                    bool ctrl_down, bool shift_down, bool is_double_click,
                                    float vp_w, float vp_h, float dpi,
                                    const GalleryDataSource& src) noexcept;
    GalleryAction OnGridPointerUp(float x_px, float y_px, uint64_t now_ms) noexcept;
    float SnapGridSliderThumbPx(const GridMetrics& gm, float x_px) const noexcept;

    FilmMetrics ComputeFilmMetrics(float vp_w, float vp_h, float dpi,
                                   const GalleryDataSource& src) const noexcept;
    GridMetrics ComputeGridMetrics(float vp_w, float vp_h, float dpi, size_t count) const noexcept;
    int32_t HitTestFilmstripItem(float x_px, float y_px, const FilmMetrics& fm, size_t count) const noexcept;
    void EnsureSelectionVisibleFilmstrip(const FilmMetrics& fm, size_t count) noexcept;
    void EnsureSelectionVisibleGrid(const GridMetrics& gm, size_t count) noexcept;
    void ToggleMultiSelect(size_t index, size_t total, bool shift_range) noexcept;

    void EmitFilmstrip(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens,
                       float vp_w, float vp_h, const GalleryDataSource& src) noexcept;
    void EmitFullGrid(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens,
                      float vp_w, float vp_h, const GalleryDataSource& src) noexcept;
    void EmitDetailCardText(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens,
                            const Rect& cell, const Rect& thumb_rect,
                            const GalleryItemView& item, int32_t utc_offset_minutes) const noexcept;
    void EmitEmptyState(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens,
                        const Rect& area) const noexcept;
    void EmitGridBottomBar(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens,
                           float vp_w, const GridMetrics& gm) const noexcept;
    float BackdropOpacityScale() const noexcept;
    static void EmitThumbQuadAspectFill(qv::rhi::ISdfUiBatcher& batcher,
                                        const GalleryThumbInfo& th,
                                        const Rect& dst_rect,
                                        const Rect& clip_rect,
                                        float radius_px,
                                        float opacity) noexcept;

    GalleryMode          mode_ = GalleryMode::Hidden;
    GalleryViewStyle     view_style_ = GalleryViewStyle::Grid;
    GalleryConfig        cfg_{};
    GalleryPendingWriteback pending_writeback_{};
    FilmstripPolicy      policy_{};
    bool                 pinned_ = false;
    bool                 auto_cols_ = true;
    float                preferred_thumb_px_ = kThumbAutoResetPx;
    uint32_t             applied_thumb_tier_ = kThumbTierSmall;
    bool                 slider_tier_dirty_ = false;
    uint64_t             slider_last_change_ms_ = 0u;
    uint64_t             hotspot_enter_ms_ = 0u;
    uint64_t             hotspot_last_tick_ms_ = 0u;
    float                hotspot_dwell_progress_ = 0.0f;
    bool                 hotspot_icon_hovered_ = false;
    bool                 suppress_hover_until_leave_ = false;
    uint64_t             expand_hover_enter_ms_ = 0u;
    uint64_t             filmstrip_leave_ms_ = 0u;
    Rect                 last_pin_rect_{};
    Rect                 last_hovered_item_rect_{};
    mutable std::string  cached_tooltip_{};

    int32_t              selected_index_ = -1;
    int32_t              hovered_index_ = -1;
    bool                 preview_btn_hovered_ = false;
    int32_t              last_synced_nav_ = -2;
    int32_t              multi_anchor_ = -1;
    int32_t              last_toggled_idx_ = -1;
    uint8_t              last_toggled_prev_state_ = 0u;
    uint64_t             last_toggled_ms_ = 0u;
    uint32_t             dblclick_window_ms_ = 500u;
    std::vector<uint8_t> multi_selected_;

    float                film_scroll_x_ = 0.0f;
    float                film_max_scroll_x_ = 0.0f;
    float                film_velocity_x_ = 0.0f;
    uint64_t             film_last_inertia_ms_ = 0u;
    float                grid_scroll_y_ = 0.0f;
    float                grid_max_scroll_y_ = 0.0f;

    uint64_t             last_user_scroll_ms_ = 0u;
    bool                 recenter_pending_ = false;
    bool                 hovering_hotspot_ = false;
    bool                 pin_hovered_ = false;
    bool                 arrow_left_hovered_ = false;
    bool                 arrow_right_hovered_ = false;
    bool                 handle_hovered_ = false;
    bool                 border_resize_hovered_ = false;
    bool                 dragging_handle_ = false;
    float                handle_drag_start_y_ = 0.0f;
    bool                 resizing_filmstrip_ = false;
    float                resize_start_y_ = 0.0f;
    float                resize_start_height_dp_ = 140.0f;
    bool                 body_drag_pending_ = false;
    bool                 body_dragging_h_ = false;
    bool                 body_dragging_v_ = false;
    float                body_drag_start_x_ = 0.0f;
    float                body_drag_start_y_ = 0.0f;
    float                body_drag_last_x_ = 0.0f;
    uint64_t             body_drag_last_ms_ = 0u;
    bool                 body_drag_moved_ = false;
    int32_t              body_drag_down_idx_ = -1;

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
