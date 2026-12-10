#pragma once
#include "qv_rhi/rhi_device.h"
#include "qv_rhi/sdf_ui.h"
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

    // Color, HDR & codec details
    std::string color_profile_utf8;   // e.g. "sRGB IEC61966-2.1 [ICC]" or "sRGB (Untagged)"
    std::string hdr_summary_utf8;     // Non-empty only for HDR content / active HDR output
    std::string format_details_utf8;  // e.g. "JPEG 4:4:4 Q~93" or "PNG 8-bit RGBA"

    // On-demand 256-bin GPU histogram (populated only when Full mode is open).
    // hist_tex is a single 256x64 RGBA8 texture rendered once per image change for 1-quad GPU draw.
    bool                      has_histogram = false;
    qv::rhi::RhiTextureHandle hist_tex = qv::rhi::kInvalidTexture;
    float                     hist_map_range = 1.0f; // > 1.001f draws dashed HDR 1.0/range marker
    uint32_t                  hist_r[256] = {};
    uint32_t                  hist_g[256] = {};
    uint32_t                  hist_b[256] = {};
};

struct InfoPanelAction {
    bool        consumed = false;
    bool        needs_redraw = false;
    bool        closed_panel = false;
    std::string copy_text_utf8;
    std::string copy_osd_utf8;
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
    Rect        rect_px{};
    bool        truncated = false;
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

    void SetDock(uint8_t align_x, uint8_t align_y, float offset_x_dp, float offset_y_dp) noexcept {
        align_x_ = (align_x != 0u) ? 1u : 0u;
        align_y_ = (align_y != 0u) ? 1u : 0u;
        offset_x_dp_ = offset_x_dp;
        offset_y_dp_ = offset_y_dp;
    }
    uint8_t AlignX() const noexcept { return align_x_; }
    uint8_t AlignY() const noexcept { return align_y_; }
    const Rect& LastPanelRect() const noexcept { return panel_rect_; }

    // Pure layout solver (also directly unit-testable without GPU).
    Rect ComputePanelRect(float viewport_w_px,
                          float viewport_h_px,
                          float dpi_scale,
                          float top_inset_px,
                          const InfoPanelData& data,
                          const qv::rhi::ISdfUiBatcher* batcher = nullptr) const noexcept;

    // Updates hotspot overlap avoidance (auto-hides if overlapping active top filmstrip hotspot
    // while cursor is outside the info panel).
    bool UpdateHotspotAvoidance(float pointer_x_px,
                                float pointer_y_px,
                                bool top_hotspot_active,
                                float viewport_w_px,
                                float viewport_h_px,
                                float dpi_scale,
                                float top_inset_px,
                                const InfoPanelData& data) noexcept;

    InfoPanelAction OnPointerMove(float x_px, float y_px,
                                  float viewport_w_px, float viewport_h_px, float dpi_scale,
                                  float top_inset_px,
                                  const InfoPanelData& data) noexcept;

    InfoPanelAction OnPointerDown(float x_px, float y_px,
                                  float viewport_w_px, float viewport_h_px, float dpi_scale,
                                  float top_inset_px,
                                  const InfoPanelData& data) noexcept;

    InfoPanelAction OnPointerUp(float x_px, float y_px,
                                float viewport_w_px, float viewport_h_px, float dpi_scale,
                                float top_inset_px) noexcept;

    void OnPointerLeave() noexcept;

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
                                           float font_size_dip,
                                           const qv::rhi::ISdfUiBatcher* batcher) noexcept;

    static std::string FormatByteSize(uint64_t bytes) noexcept;

private:
    void BuildRows(const InfoPanelData& data,
                   float value_max_w_px,
                   float font_size_dip,
                   const qv::rhi::ISdfUiBatcher* batcher) const;
    std::string BuildCompactLine(const InfoPanelData& data,
                                 float avail_text_w_px,
                                 float font_size_dip,
                                 const qv::rhi::ISdfUiBatcher* batcher) const;

    InfoPanelMode              mode_ = InfoPanelMode::Hidden;
    uint8_t                    align_x_ = 0u; // 0 = left, 1 = right
    uint8_t                    align_y_ = 0u; // 0 = top,  1 = bottom
    float                      offset_x_dp_ = 12.0f;
    float                      offset_y_dp_ = 12.0f;
    bool                       hidden_by_hotspot_ = false;

    mutable Rect               panel_rect_{};
    mutable Rect               toggle_btn_rect_{};
    mutable Rect               close_btn_rect_{};
    mutable Rect               hist_rect_{};
    mutable std::vector<InfoPanelRow> rows_;

    bool                       toggle_hovered_ = false;
    bool                       close_hovered_ = false;
    int32_t                    hovered_row_ = -1;
    bool                       dragging_ = false;
    float                      drag_start_x_ = 0.0f;
    float                      drag_start_y_ = 0.0f;
    float                      drag_origin_rect_x_ = 0.0f;
    float                      drag_origin_rect_y_ = 0.0f;
    bool                       drag_moved_ = false;
    float                      drag_live_x_ = 0.0f;
    float                      drag_live_y_ = 0.0f;
};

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
