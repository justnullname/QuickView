#pragma once
#include "qv_core/ocr_service.h"
#include "qv_core/types.h"
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/ui_tokens.h"
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace qv::ui {

struct CanvasTransformSnapshot {
    float   viewport_w_px = 0.0f;
    float   viewport_h_px = 0.0f;
    float   image_w = 0.0f;
    float   image_h = 0.0f;
    float   zoom_scale = 1.0f;
    float   pan_x_px = 0.0f;
    float   pan_y_px = 0.0f;
    uint8_t rot_cw_steps = 0u;
    bool    flip_h = false;
};

// Generic vector highlight box (used by OCR/QR pills and future VLM / qv_mcp.exe overlays).
struct CanvasOverlayBox {
    float       norm_rect[4] = {}; // { left, top, right, bottom } in [0, 1]
    uint32_t    fill_rgba8 = 0u;
    uint32_t    border_rgba8 = 0u; // 0 = resolve from UiTokens::accent_text_primary at Emit()
    std::string label_utf8{};
    std::string tag_id{};
    bool        interactive = false;
};

using RoiCompleteFn = void (*)(void* ctx, const float roi_norm[4]);

struct RoiSelectionState {
    bool          armed = false;
    bool          dragging = false;
    float         start_x_px = 0.0f;
    float         start_y_px = 0.0f;
    float         cur_x_px = 0.0f;
    float         cur_y_px = 0.0f;
    float         roi_norm[4] = {};
    RoiCompleteFn on_complete = nullptr;
    void*         on_complete_ctx = nullptr;
};

struct OverlayPointerResult {
    bool                  consumed = false;
    bool                  needs_redraw = false;
    bool                  roi_completed = false;
    float                 roi_norm[4] = {};
    std::string           clicked_url_utf8{};
    std::string           clicked_tag_id{};
    bool                  selection_changed = false;
    bool                  compare_ratio_changed = false;
    float                 compare_ratio = 0.5f;
    qv::core::CursorShape cursor = qv::core::CursorShape::Default;
};

// Pure-SDF GPU canvas vector overlay layer (ZERO extra glass blur passes; ActiveGlassCount == 0).
class CanvasOverlayView {
public:
    static constexpr uint64_t kScanShowDelayMs = 80u;
    static constexpr float    kDragPassThroughPx = 4.0f;

    static void NormImageToScreen(float nx, float ny, const CanvasTransformSnapshot& tf,
                                  float& out_sx, float& out_sy) noexcept;
    static bool ScreenToNormImage(float sx, float sy, const CanvasTransformSnapshot& tf,
                                  float& out_nx, float& out_ny) noexcept;

    void ClearAll() noexcept;
    void ClearOcr() noexcept;

    void SetOcrDocument(qv::core::OcrDocument doc, bool explicit_mode) noexcept;
    const qv::core::OcrDocument& OcrDoc() const noexcept { return ocr_doc_; }
    qv::core::OcrSelection& OcrSel() noexcept { return ocr_sel_; }
    const qv::core::OcrSelection& OcrSel() const noexcept { return ocr_sel_; }
    void SetOcrExplicitMode(bool explicit_mode) noexcept { ocr_explicit_mode_ = explicit_mode; }
    bool IsOcrExplicitMode() const noexcept { return ocr_explicit_mode_; }

    void SetOcrScanning(bool scanning, uint64_t now_ms) noexcept;
    bool IsOcrScanning() const noexcept { return ocr_scanning_; }
    bool ShouldShowScanStrip(uint64_t now_ms) const noexcept;

    void SetCustomBoxes(std::vector<CanvasOverlayBox> boxes);
    const std::vector<CanvasOverlayBox>& CustomBoxes() const noexcept { return custom_boxes_; }

    void SetCompareDivider(bool active, float split_ratio) noexcept;
    bool IsCompareDividerActive() const noexcept { return compare_active_; }
    float CompareSplitRatio() const noexcept { return compare_split_ratio_; }

    // Host-managed Shift+LeftDrag ROI selection socket (OCR partial & future VLM/video frames).
    void BeginRoiSelection(RoiCompleteFn on_complete, void* ctx) noexcept;
    void CancelRoiSelection() noexcept;
    bool IsRoiDragging() const noexcept { return roi_.dragging; }

    void SetCanvasTransform(const CanvasTransformSnapshot& tf) noexcept { tf_ = tf; }
    const CanvasTransformSnapshot& CanvasTransform() const noexcept { return tf_; }

    bool HasVisibleContent(uint64_t now_ms) const noexcept;
    bool HasActiveInteraction() const noexcept { return roi_.dragging || ocr_dragging_ || divider_dragging_; }

    OverlayPointerResult OnPointerDown(float x_px, float y_px, bool shift_down,
                                       uint64_t now_ms, uint8_t click_count = 1u) noexcept;
    OverlayPointerResult OnPointerMove(float x_px, float y_px, uint64_t now_ms) noexcept;
    OverlayPointerResult OnPointerUp(float x_px, float y_px, uint64_t now_ms) noexcept;
    bool OnPointerLeave() noexcept;
    bool HandleEscapeTwoStage() noexcept; // Returns true if consumed (cleared sel/ROI/mode)

    int32_t HoveredLineIndex() const noexcept { return hovered_line_idx_; }
    std::string_view HoveredUrl() const noexcept { return hovered_url_; }

    void Emit(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens,
              float viewport_w_px, float viewport_h_px, uint64_t now_ms) noexcept;

private:
    static bool ExtractRectFromPoints(float x0, float y0, float x1, float y1,
                                      const CanvasTransformSnapshot& tf,
                                      float out_norm[4]) noexcept;
    void EmitQuadRect(qv::rhi::ISdfUiBatcher& batcher, const qv::core::OcrQuad& q,
                      uint32_t fill_rgba8, uint32_t border_rgba8, float border_px,
                      float radius_px) noexcept;

    CanvasTransformSnapshot       tf_{};
    qv::core::OcrDocument         ocr_doc_{};
    qv::core::OcrSelection        ocr_sel_{};
    bool                          ocr_explicit_mode_ = false;
    bool                          ocr_scanning_ = false;
    uint64_t                      scan_start_ms_ = 0u;
    bool                          ocr_dragging_ = false;
    bool                          ocr_drag_crossed_ = false;
    float                         ocr_down_x_ = 0.0f;
    float                         ocr_down_y_ = 0.0f;
    qv::core::OcrHitPoint         ocr_anchor_{};
    std::vector<CanvasOverlayBox> custom_boxes_{};
    RoiSelectionState             roi_{};
    bool                          compare_active_ = false;
    float                         compare_split_ratio_ = 0.5f;
    bool                          divider_dragging_ = false;
    int32_t                       hovered_line_idx_ = -1;
    int32_t                       hovered_url_line_idx_ = -1;
    qv::core::OcrQuad             hovered_url_quad_{};
    std::string                   hovered_url_{};
};

} // namespace qv::ui
