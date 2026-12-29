#pragma once
#include "qv_core/config_store.h"
#include "qv_core/types.h"
#include "qv_rhi/rhi_device.h"
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/i18n_strings.h"
#include "qv_ui/ui_layout.h"
#include "qv_ui/ui_tokens.h"
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace qv::ui {

enum class InfoPanelMode : uint8_t {
    Hidden  = 0,
    Compact = 1, // Single-line compact bar (Tab)
    Full    = 2  // Expanded frosted panel with EXIF & 256-bin histogram (I)
};

enum class MetadataLoadState : uint8_t {
    Idle = 0,         // Compact or Hidden mode: L2 probe not requested
    Pending = 1,      // Background JobLane::ThumbnailAndIo probe in flight
    Ready = 2,        // L2 probe completed (EXIF fields populated if present)
    SkippedCloud = 3, // Cloud placeholder skipped to prevent hydration
    Unavailable = 4   // Cancelled, budget exceeded, or unsupported container
};

struct InfoPanelData {
    std::string file_name_utf8;
    std::string full_path_utf8;
    uint32_t    queue_index = 0;      // 1-based; 0 = unknown
    uint32_t    queue_total = 0;
    uint32_t    page_index = 0;       // 1-based; 0 = single-page
    uint32_t    page_total = 0;
    uint32_t    image_width = 0;
    uint32_t    image_height = 0;
    float       zoom_scale = 1.0f;
    uint64_t    file_size_bytes = 0;

    // Optional EXIF / capture metadata
    std::string camera_utf8;           // e.g. "Sony ILCE-7M4"
    std::string exposure_utf8;         // e.g. "ISO 400  f/8.0  1/60s"
    std::string exposure_bias_utf8;    // e.g. "+0.3 EV"
    std::string lens_utf8;             // e.g. "FE 50mm F1.4 GM"
    std::string focal_utf8;            // e.g. "50mm"
    std::string focal_35mm_utf8;       // e.g. "(75mm eq)"
    std::string flash_utf8;            // e.g. "No Flash"
    std::string white_balance_utf8;    // e.g. "Auto"
    std::string metering_mode_utf8;    // e.g. "Pattern"
    std::string exposure_program_utf8; // e.g. "Aperture Priority"
    std::string software_utf8;         // e.g. "Adobe Lightroom"
    std::string date_taken_utf8;       // e.g. "2026:05:01 14:22:10"

    // Color, HDR, GPS & codec details
    std::string color_profile_utf8;   // e.g. "sRGB IEC61966-2.1 [ICC]" or "sRGB (Untagged)"
    std::string hdr_summary_utf8;     // Non-empty only for HDR content / active HDR output
    std::string format_details_utf8;  // e.g. "JPEG 4:4:4 Q~93" or "PNG 8-bit RGBA"
    std::string sr_badge_utf8;        // Non-empty when AI SR or FSR 1.0 fallback is active (e.g. "★2x")
    std::string gps_utf8;             // Formatted coordinates + optional altitude
    std::string gps_copy_utf8;        // Clean decimal coordinate string for clipboard
    std::string raw_status_utf8;      // Optional RAW / paired RAW status
    uint8_t     rating_stars = 0;     // 0..5 star rating
    MetadataLoadState metadata_state = MetadataLoadState::Idle;

    // Dedicated GPS footer coordinates (R1)
    bool        has_gps = false;
    bool        has_gps_alt = false;
    double      gps_lat = 0.0;
    double      gps_lon = 0.0;
    double      gps_alt_m = 0.0;

    // Scientific metrics (R6)
    bool        has_sharpness = false;
    double      sharpness = 0.0;
    bool        has_entropy = false;
    double      entropy = 0.0;

    // Animation telemetry for Lite bar (R4)
    bool        is_animated = false;
    uint32_t    anim_frame_delay_ms = 0;
    uint8_t     anim_disposal = 0; // 0=Keep, 1=BG, 2=Prev

    struct HdrProData {
        bool        is_hdr_content = false;
        std::string dynamic_range_utf8;
        std::string bit_depth_utf8;
        std::string transfer_utf8;
        std::string gamut_utf8;
        std::string max_cll_utf8;
        std::string max_fall_utf8;
        std::string mastering_utf8;
        std::string pipeline_utf8;
        std::string image_peak_utf8;
        std::string display_headroom_utf8;
        bool        has_gain_map = false;
        bool        gain_map_applied = false;
        std::string gain_ratio_utf8;
        std::string gain_blend_utf8;
        std::string alt_headroom_utf8;
    };
    HdrProData  hdr_pro{};

    // On-demand 256-bin GPU histogram (populated only when Full mode is open).
    // hist_tex is a single 256x64 RGBA8 texture rendered once per image change for 1-quad GPU draw.
    bool                      has_histogram = false;
    qv::rhi::RhiTextureHandle hist_tex = qv::rhi::kInvalidTexture;
    float                     hist_map_range = 1.0f; // > 1.001f draws dashed HDR 1.0/range marker
    uint32_t                  hist_r[256] = {};
    uint32_t                  hist_g[256] = {};
    uint32_t                  hist_b[256] = {};

    struct PluginInfoRow {
        std::string key_utf8;
        std::string value_utf8;
        std::string copy_utf8;
    };
    std::vector<PluginInfoRow> plugin_info_rows{};
};

struct InfoPanelConfig {
    int32_t     scale_preset = 0; // 0=Global, 1=100%, 2=125%, 3=150%, 4=175%, 5=200%
    std::string lite_items_normal = "Zoom,Position,File,Size,Disk,Format";
    std::string lite_items_compare = "File,Size,Disk,Sharp,Ent,BPP,Date";
    std::string full_items_normal = "Histogram,File,Position,RAW,Rating,Size,Disk,Date,Camera,Exp,Lens,Focal,Profile,HDR,Flash,W.Bal,Meter,Prog,Program,Format,GPS";
    std::string full_items_compare = "Histogram,File,RAW,Rating,Size,Disk,Date,Camera,Exp,Lens,Focal,Profile,HDR,Flash,W.Bal,Meter,Prog,Program,Format,Sharp,Ent,BPP,GPS";
    std::string lite_separator = " \xC2\xB7 ";
    bool        compare_mode = false;
};

struct InfoPanelAction {
    bool        consumed = false;
    bool        needs_redraw = false;
    bool        closed_panel = false;
    bool        dock_changed = false;
    uint8_t     new_align_x = 0;
    uint8_t     new_align_y = 0;
    float       new_offset_x_dp = 16.0f;
    float       new_offset_y_dp = 32.0f;
    std::string           copy_text_utf8;
    std::string           copy_osd_utf8;
    std::string           open_url_utf8;
    qv::core::CursorShape cursor = qv::core::CursorShape::Default;
};

struct InfoPanelRow {
    std::string_view icon_id{};
    std::string label;
    std::string value;
    std::string value_sub;
    std::string display_value;
    std::string display_sub;
    std::string copy_payload;
    std::string copy_label;
    std::string tooltip_text;
    StringId    copy_osd_id = StringId::OSD_Copied;
    Rect        rect_px{};
    bool        truncated = false;
    bool        is_hdr_pro_toggle = false;
};

// Pure C++23 InfoPanel consuming M3-B1 widgets (ClearCapsule for Compact, FrostedPanel for Full).
class InfoPanel {
public:
    static constexpr float kWindowControlsAvoidDp = 138.0f;
    static constexpr float kHotspotHalfWidthDp = 200.0f; // 400dp wide top hotspot
    static constexpr float kHotspotHeightDp = 40.0f;

    InfoPanelMode Mode() const noexcept { return mode_; }
    bool IsVisible() const noexcept { return mode_ != InfoPanelMode::Hidden && !hidden_by_hotspot_; }
    bool IsOpen() const noexcept { return mode_ != InfoPanelMode::Hidden; }
    bool IsFull() const noexcept { return mode_ == InfoPanelMode::Full; }

    void SetMode(InfoPanelMode mode) noexcept;
    void ToggleCompact() noexcept; // Hidden <-> Compact (Tab); Full -> Hidden
    void ToggleFull() noexcept;    // Hidden/Compact -> Full (I); Full -> Hidden

    void ApplyConfig(const qv::core::AppConfig& cfg, bool apply_startup_mode = false);
    void SetConfig(const InfoPanelConfig& cfg) { cfg_ = cfg; }
    const InfoPanelConfig& Config() const noexcept { return cfg_; }
    void SetLanguage(Language lang) noexcept { language_ = lang; }
    Language ActiveLanguage() const noexcept { return language_; }
    float ResolveEffectiveScale(float raw_dpi_scale, float global_ui_scale) const noexcept;
    float ResolveEffectiveScale(float global_ui_scale) const noexcept {
        return ResolveEffectiveScale(1.0f, global_ui_scale);
    }
    float ScaleFactor() const noexcept { return ResolveEffectiveScale(1.0f, 1.0f); }
    bool ShouldShowHistogram() const noexcept;
    bool ShouldShowGps() const noexcept;
    bool IsHdrProExpanded() const noexcept { return hdr_pro_expanded_; }
    void SetHdrProExpanded(bool expanded) noexcept { hdr_pro_expanded_ = expanded; }
    const std::vector<InfoPanelRow>& Rows() const noexcept { return rows_; }

    void SetDock(uint8_t align_x, uint8_t align_y, float offset_x_dp, float offset_y_dp) noexcept {
        align_x_ = (align_x != 0u) ? 1u : 0u;
        align_y_ = (align_y != 0u) ? 1u : 0u;
        offset_x_dp_ = offset_x_dp;
        offset_y_dp_ = offset_y_dp;
    }
    uint8_t AlignX() const noexcept { return align_x_; }
    uint8_t AlignY() const noexcept { return align_y_; }
    float OffsetXDp() const noexcept { return offset_x_dp_; }
    float OffsetYDp() const noexcept { return offset_y_dp_; }
    const Rect& LastPanelRect() const noexcept { return panel_rect_; }
    const Rect& LastHistogramRect() const noexcept { return hist_rect_; }
    const Rect& LastGpsCoordRect() const noexcept { return gps_coord_rect_; }
    const Rect& LastGpsLinkRect() const noexcept { return gps_link_rect_; }

    // Pure layout solver (also directly unit-testable without GPU).
    Rect ComputePanelRect(float viewport_w_px,
                          float viewport_h_px,
                          float dpi_scale,
                          float top_inset_px,
                          const InfoPanelData& data,
                          const qv::rhi::ISdfUiBatcher* batcher = nullptr,
                          float raw_dpi_scale = 0.0f) const noexcept;

    // Updates hotspot overlap avoidance (auto-hides if overlapping active top filmstrip hotspot
    // while cursor is outside the info panel).
    bool UpdateHotspotAvoidance(float pointer_x_px, float pointer_y_px, bool top_hotspot_active,
                                float viewport_w_px, float viewport_h_px, float dpi_scale,
                                float top_inset_px, const InfoPanelData& data,
                                float raw_dpi_scale = 0.0f) noexcept;

    InfoPanelAction OnPointerMove(float x_px, float y_px, float viewport_w_px, float viewport_h_px,
                                  float dpi_scale, float top_inset_px, const InfoPanelData& data,
                                  float raw_dpi_scale = 0.0f) noexcept;

    InfoPanelAction OnPointerDown(float x_px, float y_px, float viewport_w_px, float viewport_h_px,
                                  float dpi_scale, float top_inset_px, const InfoPanelData& data,
                                  float raw_dpi_scale = 0.0f) noexcept;

    InfoPanelAction OnPointerUp(float x_px, float y_px, float viewport_w_px, float viewport_h_px,
                                float dpi_scale, float top_inset_px, float raw_dpi_scale = 0.0f) noexcept;

    void OnPointerLeave() noexcept;
    void CancelDrag() noexcept { dragging_ = false; drag_moved_ = false; }

    void Emit(qv::rhi::ISdfUiBatcher& batcher,
              const UiTokens& tokens,
              float viewport_w_px,
              float viewport_h_px,
              float top_inset_px,
              const InfoPanelData& data) noexcept;

    bool GetHoveredTooltip(Rect& out_anchor_rect, std::string_view& out_text) const noexcept;

    // Middle-ellipsizes UTF-8 text to fit max_w_px (tested directly in unit tests).
    static std::string MiddleEllipsizeUtf8(std::string_view utf8,
                                           float max_w_px,
                                           float font_size_px,
                                           const qv::rhi::ISdfUiBatcher* batcher) noexcept;

    static std::string FormatByteSize(uint64_t bytes) noexcept;
    static std::string_view LocalizedFieldLabel(Language lang, std::string_view key) noexcept;

    void BuildRows(const InfoPanelData& data,
                   float value_max_w_px,
                   float font_size_px,
                   const qv::rhi::ISdfUiBatcher* batcher,
                   float dpi_scale = 1.0f) const;
    std::string BuildCompactLine(const InfoPanelData& data,
                                 float avail_text_w_px,
                                 float font_size_px,
                                 const qv::rhi::ISdfUiBatcher* batcher) const;

private:
    void AppendHdrRows(const InfoPanelData& data,
                       float value_max_w_px,
                       float font_size_px,
                       const qv::rhi::ISdfUiBatcher* batcher,
                       float s,
                       bool& io_first_row) const;
    void AppendScientificRow(std::string_view key,
                             const InfoPanelData& data,
                             float value_max_w_px,
                             float font_size_px,
                             const qv::rhi::ISdfUiBatcher* batcher,
                             float s,
                             bool& io_first_row) const;

    InfoPanelMode              mode_ = InfoPanelMode::Hidden;
    InfoPanelConfig            cfg_{};
    mutable Language           language_ = Language::EnUs;
    uint8_t                    align_x_ = 0u; // 0 = left, 1 = right
    uint8_t                    align_y_ = 0u; // 0 = top,  1 = bottom
    float                      offset_x_dp_ = 16.0f;
    float                      offset_y_dp_ = 32.0f;
    bool                       hidden_by_hotspot_ = false;

    mutable Rect               panel_rect_{};
    mutable Rect               toggle_btn_rect_{};
    mutable Rect               close_btn_rect_{};
    mutable Rect               hist_rect_{};
    mutable Rect               gps_coord_rect_{};
    mutable Rect               gps_link_rect_{};
    mutable std::vector<InfoPanelRow> rows_;

    bool                       toggle_hovered_ = false;
    bool                       close_hovered_ = false;
    bool                       gps_coord_hovered_ = false;
    bool                       gps_link_hovered_ = false;
    bool                       hdr_pro_expanded_ = false;
    int32_t                    hovered_row_ = -1;
    bool                       dragging_ = false;
    float                      drag_start_x_ = 0.0f;
    float                      drag_start_y_ = 0.0f;
    float                      drag_origin_rect_x_ = 0.0f;
    float                      drag_origin_rect_y_ = 0.0f;
    bool                       drag_moved_ = false;
    float                      drag_live_x_ = 0.0f;
    float                      drag_live_y_ = 0.0f;
    std::string                gps_copy_payload_;
    std::string                gps_map_url_;
};

using InfoPanelHdrProData = InfoPanelData::HdrProData;

// Rasterizes 256-bin RGB histogram + HDR dashed marker into a straight-alpha RGBA8 buffer
// (default 256x64) for single-quad GPU rendering. Matches v6 UIRenderer::DrawHistogram colors.
void BuildRgbHistogramRgba8(const uint32_t hist_r[256],
                            const uint32_t hist_g[256],
                            const uint32_t hist_b[256],
                            float hdr_map_range,
                            bool is_dark,
                            uint32_t out_w,
                            uint32_t out_h,
                            std::vector<uint8_t>& out_rgba8);

// Single-pass textured (or lightweight fallback) 256-bin RGB overlaid histogram emitter.
void EmitRgbHistogram256(qv::rhi::ISdfUiBatcher& batcher,
                         const UiTokens& tokens,
                         const Rect& rect_px,
                         qv::rhi::RhiTextureHandle hist_tex,
                         const uint32_t hist_r[256],
                         const uint32_t hist_g[256],
                         const uint32_t hist_b[256],
                         float hdr_map_range,
                         float opacity = 1.0f) noexcept;

} // namespace qv::ui
