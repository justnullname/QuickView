#include "qv_ui/canvas_overlay.h"
#include <algorithm>
#include <cmath>

namespace qv::ui {

namespace {

inline void ForwardD4(float nx, float ny, uint8_t rot_cw, bool flip_h, float& vx, float& vy) noexcept {
    float x = nx;
    float y = ny;
    if (flip_h) x = 1.0f - x;
    switch (rot_cw & 3u) {
        case 1u: vx = 1.0f - y; vy = x; break;
        case 2u: vx = 1.0f - x; vy = 1.0f - y; break;
        case 3u: vx = y;        vy = 1.0f - x; break;
        default: vx = x;        vy = y; break;
    }
}

inline void InverseD4(float vx, float vy, uint8_t rot_cw, bool flip_h, float& nx, float& ny) noexcept {
    float x = vx;
    float y = vy;
    switch (rot_cw & 3u) {
        case 1u: x = y;        y = 1.0f - vx; break;
        case 2u: x = 1.0f - vx; y = 1.0f - vy; break;
        case 3u: x = 1.0f - vy; y = vx; break;
        default: break;
    }
    if (flip_h) x = 1.0f - x;
    nx = x;
    ny = y;
}

inline void ComputeImageOrigin(const CanvasTransformSnapshot& tf,
                               float& out_ox, float& out_oy,
                               float& out_sw, float& out_sh) noexcept {
    const bool swap_axes = ((tf.rot_cw_steps & 1u) != 0u);
    const float vw = swap_axes ? tf.image_h : tf.image_w;
    const float vh = swap_axes ? tf.image_w : tf.image_h;
    out_sw = vw * tf.zoom_scale;
    out_sh = vh * tf.zoom_scale;
    out_ox = (tf.viewport_w_px - out_sw) * 0.5f + tf.pan_x_px;
    out_oy = (tf.viewport_h_px - out_sh) * 0.5f + tf.pan_y_px;
    if (std::fabs(tf.zoom_scale - 1.0f) <= 0.001f) {
        out_ox = std::round(out_ox);
        out_oy = std::round(out_oy);
    }
}

void PushSolidRect(qv::rhi::ISdfUiBatcher& batcher, float x, float y, float w, float h,
                   uint32_t fill, uint32_t border, float border_px, float radius_px) noexcept {
    if (w <= 0.5f || h <= 0.5f) return;
    qv::rhi::SdfPrimitive p{};
    p.rect[0] = x; p.rect[1] = y; p.rect[2] = w; p.rect[3] = h;
    p.corner_radius = radius_px;
    p.fill_rgba8 = fill;
    p.border_rgba8 = border;
    p.border_width = border_px;
    batcher.PushPrimitive(p);
}

std::string EllipsizeUrlUtf8(const qv::rhi::ISdfUiBatcher& batcher, std::string_view text,
                             float font_px, float max_w, std::string_view locale) {
    if (text.empty() || max_w <= 1.0f) return {};
    if (batcher.MeasureTextWidthPx(text, font_px, locale, false) <= max_w) {
        return std::string(text);
    }
    constexpr std::string_view kEll = "...";
    const float ell_w = batcher.MeasureTextWidthPx(kEll, font_px, locale, false);
    if (ell_w >= max_w) return std::string(kEll);
    size_t best = 0u;
    for (size_t i = 0u; i < text.size();) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        const size_t step = (c < 0x80u) ? 1u : ((c & 0xE0u) == 0xC0u) ? 2u : ((c & 0xF0u) == 0xE0u) ? 3u : 4u;
        const size_t next = std::min(text.size(), i + step);
        if (batcher.MeasureTextWidthPx(text.substr(0u, next), font_px, locale, false) + ell_w > max_w) break;
        best = next;
        i = next;
    }
    std::string out(text.substr(0u, best));
    out.append(kEll);
    return out;
}

} // namespace

void CanvasOverlayView::NormImageToScreen(float nx, float ny, const CanvasTransformSnapshot& tf,
                                          float& out_sx, float& out_sy) noexcept {
    float ox = 0.0f, oy = 0.0f, sw = 0.0f, sh = 0.0f;
    ComputeImageOrigin(tf, ox, oy, sw, sh);
    float vx = nx, vy = ny;
    ForwardD4(nx, ny, tf.rot_cw_steps, tf.flip_h, vx, vy);
    out_sx = ox + vx * sw;
    out_sy = oy + vy * sh;
}

bool CanvasOverlayView::ScreenToNormImage(float sx, float sy, const CanvasTransformSnapshot& tf,
                                          float& out_nx, float& out_ny) noexcept {
    if (tf.image_w <= 0.0f || tf.image_h <= 0.0f || tf.zoom_scale <= 0.0f) return false;
    float ox = 0.0f, oy = 0.0f, sw = 0.0f, sh = 0.0f;
    ComputeImageOrigin(tf, ox, oy, sw, sh);
    if (sw <= 0.0f || sh <= 0.0f) return false;
    const float vx = (sx - ox) / sw;
    const float vy = (sy - oy) / sh;
    if (vx < 0.0f || vy < 0.0f || vx > 1.0f || vy > 1.0f) return false;
    InverseD4(vx, vy, tf.rot_cw_steps, tf.flip_h, out_nx, out_ny);
    out_nx = std::clamp(out_nx, 0.0f, 1.0f);
    out_ny = std::clamp(out_ny, 0.0f, 1.0f);
    return true;
}

void CanvasOverlayView::ClearAll() noexcept {
    ClearOcr();
    custom_boxes_.clear();
    CancelRoiSelection();
    compare_active_ = false;
    divider_dragging_ = false;
    compare_split_ratio_ = 0.5f;
}

void CanvasOverlayView::ClearOcr() noexcept {
    ocr_doc_.Clear();
    ocr_sel_.Clear();
    ocr_explicit_mode_ = false;
    ocr_scanning_ = false;
    ocr_dragging_ = false;
    ocr_drag_crossed_ = false;
    ocr_anchor_ = {};
    hovered_line_idx_ = -1;
    hovered_url_line_idx_ = -1;
    hovered_url_quad_ = {};
    hovered_url_.clear();
}

void CanvasOverlayView::SetOcrDocument(qv::core::OcrDocument doc, bool explicit_mode) noexcept {
    ocr_doc_ = std::move(doc);
    ocr_sel_.Clear();
    ocr_scanning_ = false;
    ocr_explicit_mode_ = explicit_mode;
}

void CanvasOverlayView::SetOcrScanning(bool scanning, uint64_t now_ms) noexcept {
    if (scanning && !ocr_scanning_) scan_start_ms_ = now_ms;
    ocr_scanning_ = scanning;
}

bool CanvasOverlayView::ShouldShowScanStrip(uint64_t now_ms) const noexcept {
    return ocr_scanning_ && (now_ms >= scan_start_ms_ + kScanShowDelayMs);
}

void CanvasOverlayView::SetCustomBoxes(std::vector<CanvasOverlayBox> boxes) {
    custom_boxes_ = std::move(boxes);
}

void CanvasOverlayView::SetCompareDivider(bool active, float split_ratio) noexcept {
    compare_active_ = active;
    compare_split_ratio_ = std::clamp(split_ratio, 0.05f, 0.95f);
    if (!active) divider_dragging_ = false;
}

void CanvasOverlayView::BeginRoiSelection(RoiCompleteFn on_complete, void* ctx) noexcept {
    roi_.armed = true;
    roi_.dragging = false;
    roi_.on_complete = on_complete;
    roi_.on_complete_ctx = ctx;
}

void CanvasOverlayView::CancelRoiSelection() noexcept {
    roi_ = RoiSelectionState{};
}

bool CanvasOverlayView::HasVisibleContent(uint64_t now_ms) const noexcept {
    if (compare_active_ || roi_.dragging || !custom_boxes_.empty() || ShouldShowScanStrip(now_ms)) {
        return true;
    }
    if (!ocr_doc_.Empty() && (ocr_explicit_mode_ || ocr_sel_.active || !hovered_url_.empty())) return true;
    return false;
}

bool CanvasOverlayView::ExtractRectFromPoints(float x0, float y0, float x1, float y1,
                                              const CanvasTransformSnapshot& tf,
                                              float out_norm[4]) noexcept {
    float nx0 = 0.0f, ny0 = 0.0f, nx1 = 0.0f, ny1 = 0.0f;
    float ox = 0.0f, oy = 0.0f, sw = 0.0f, sh = 0.0f;
    ComputeImageOrigin(tf, ox, oy, sw, sh);
    if (sw <= 0.0f || sh <= 0.0f) return false;
    const float vx0 = std::clamp((std::min(x0, x1) - ox) / sw, 0.0f, 1.0f);
    const float vy0 = std::clamp((std::min(y0, y1) - oy) / sh, 0.0f, 1.0f);
    const float vx1 = std::clamp((std::max(x0, x1) - ox) / sw, 0.0f, 1.0f);
    const float vy1 = std::clamp((std::max(y0, y1) - oy) / sh, 0.0f, 1.0f);
    InverseD4(vx0, vy0, tf.rot_cw_steps, tf.flip_h, nx0, ny0);
    InverseD4(vx1, vy1, tf.rot_cw_steps, tf.flip_h, nx1, ny1);
    out_norm[0] = std::min(nx0, nx1);
    out_norm[1] = std::min(ny0, ny1);
    out_norm[2] = std::max(nx0, nx1);
    out_norm[3] = std::max(ny0, ny1);
    return (out_norm[2] - out_norm[0]) > 0.005f && (out_norm[3] - out_norm[1]) > 0.005f;
}

OverlayPointerResult CanvasOverlayView::OnPointerDown(float x_px, float y_px, bool shift_down,
                                                      uint64_t, uint8_t click_count) noexcept {
    OverlayPointerResult res{};

    // 1. Split-Curtain Compare divider grab zone (+/- 8px).
    if (compare_active_ && tf_.viewport_w_px > 1.0f) {
        const float div_x = tf_.viewport_w_px * compare_split_ratio_;
        if (std::fabs(x_px - div_x) <= 8.0f) {
            divider_dragging_ = true;
            res.consumed = true;
            return res;
        }
    }

    // 2. Host-managed Shift+LeftDrag ROI rubber-band socket.
    if (shift_down || roi_.armed) {
        roi_.dragging = true;
        roi_.start_x_px = roi_.cur_x_px = x_px;
        roi_.start_y_px = roi_.cur_y_px = y_px;
        res.consumed = true;
        res.needs_redraw = true;
        return res;
    }

    // 3. Interactive custom boxes / QR pills.
    float nx = 0.0f, ny = 0.0f;
    const bool in_img = ScreenToNormImage(x_px, y_px, tf_, nx, ny);
    if (in_img) {
        for (const auto& b : custom_boxes_) {
            if (!b.interactive) continue;
            if (nx >= b.norm_rect[0] && nx <= b.norm_rect[2] &&
                ny >= b.norm_rect[1] && ny <= b.norm_rect[3]) {
                res.consumed = true;
                res.clicked_tag_id = b.tag_id;
                res.clicked_url_utf8 = b.label_utf8;
                return res;
            }
        }
    }

    if (ocr_doc_.Empty() || !in_img) return res;

    // 4. URL/QR badge click on OCR line with QVX_TEXT_FLAG_URL.
    const auto hit = qv::core::HitTestToken(ocr_doc_, nx, ny);
    if (hit.Valid() && click_count == 1u &&
        (ocr_doc_.lines[static_cast<size_t>(hit.line_idx)].flags & QVX_TEXT_FLAG_URL) != 0u) {
        res.clicked_url_utf8.assign(ocr_doc_.LineText(static_cast<size_t>(hit.line_idx)));
        res.consumed = true;
        return res;
    }

    // 5. Double-click word / Triple-click paragraph.
    if (click_count == 2u && hit.Valid()) {
        ocr_sel_ = qv::core::SelectWordAt(ocr_doc_, nx, ny);
        res.consumed = true;
        res.selection_changed = true;
        res.needs_redraw = true;
        return res;
    }
    if (click_count >= 3u && hit.Valid()) {
        ocr_sel_ = qv::core::SelectParagraphAt(ocr_doc_, nx, ny);
        res.consumed = true;
        res.selection_changed = true;
        res.needs_redraw = true;
        return res;
    }

    // 6. Start potential OCR drag (if NOT explicit mode, < 4px passes straight through!).
    if (hit.Valid()) {
        ocr_dragging_ = true;
        ocr_drag_crossed_ = false;
        ocr_down_x_ = x_px;
        ocr_down_y_ = y_px;
        ocr_anchor_ = hit;
        if (ocr_explicit_mode_) {
            res.consumed = true;
        }
    } else if (ocr_sel_.active) {
        ocr_sel_.Clear();
        res.selection_changed = true;
        res.needs_redraw = true;
        if (ocr_explicit_mode_) res.consumed = true;
    }
    return res;
}

OverlayPointerResult CanvasOverlayView::OnPointerMove(float x_px, float y_px, uint64_t) noexcept {
    OverlayPointerResult res{};
    if (divider_dragging_ && tf_.viewport_w_px > 1.0f) {
        compare_split_ratio_ = std::clamp(x_px / tf_.viewport_w_px, 0.05f, 0.95f);
        res.consumed = true;
        res.needs_redraw = true;
        res.compare_ratio_changed = true;
        res.compare_ratio = compare_split_ratio_;
        res.cursor = qv::core::CursorShape::SizeWE;
        return res;
    }
    if (roi_.dragging) {
        roi_.cur_x_px = x_px;
        roi_.cur_y_px = y_px;
        res.consumed = true;
        res.needs_redraw = true;
        res.cursor = qv::core::CursorShape::Crosshair;
        return res;
    }
    if (ocr_dragging_) {
        res.cursor = qv::core::CursorShape::IBeam;
        const float dx = x_px - ocr_down_x_;
        const float dy = y_px - ocr_down_y_;
        if (!ocr_drag_crossed_ && (dx * dx + dy * dy) < (kDragPassThroughPx * kDragPassThroughPx)) {
            // Silent 4px pass-through!
            return res;
        }
        ocr_drag_crossed_ = true;
        float nx = 0.0f, ny = 0.0f;
        if (ScreenToNormImage(x_px, y_px, tf_, nx, ny)) {
            const auto cur = qv::core::HitTestToken(ocr_doc_, nx, ny);
            if (cur.Valid()) {
                ocr_sel_ = qv::core::SelectRange(ocr_doc_, ocr_anchor_, cur);
                res.selection_changed = true;
            }
        }
        res.consumed = true;
        res.needs_redraw = true;
        return res;
    }

    // Idle hover feedback: compare handle, armed ROI crosshair, OCR text IBeam / URL Hand + pill.
    if (compare_active_ && tf_.viewport_w_px > 1.0f &&
        std::fabs(x_px - tf_.viewport_w_px * compare_split_ratio_) <= 8.0f) {
        res.cursor = qv::core::CursorShape::SizeWE;
        return res;
    }
    if (roi_.armed) {
        res.cursor = qv::core::CursorShape::Crosshair;
        return res;
    }
    int32_t new_hover_line = -1;
    int32_t new_hover_url_line = -1;
    qv::core::OcrQuad new_url_quad{};
    std::string_view new_url{};
    if (!ocr_doc_.Empty()) {
        float nx = 0.0f, ny = 0.0f;
        if (ScreenToNormImage(x_px, y_px, tf_, nx, ny)) {
            const auto hit = qv::core::HitTestToken(ocr_doc_, nx, ny);
            if (hit.Valid() && static_cast<size_t>(hit.line_idx) < ocr_doc_.lines.size()) {
                new_hover_line = hit.line_idx;
                const auto& line = ocr_doc_.lines[static_cast<size_t>(hit.line_idx)];
                if ((line.flags & QVX_TEXT_FLAG_URL) != 0u) {
                    new_hover_url_line = hit.line_idx;
                    new_url_quad = line.quad;
                    new_url = ocr_doc_.LineText(static_cast<size_t>(hit.line_idx));
                    res.cursor = qv::core::CursorShape::Hand;
                } else {
                    res.cursor = qv::core::CursorShape::IBeam;
                }
            }
        }
    }
    if (new_hover_line != hovered_line_idx_ || new_hover_url_line != hovered_url_line_idx_ ||
        new_url != hovered_url_) {
        const bool url_changed = (new_hover_url_line != hovered_url_line_idx_ || new_url != hovered_url_);
        hovered_line_idx_ = new_hover_line;
        hovered_url_line_idx_ = new_hover_url_line;
        hovered_url_quad_ = new_url_quad;
        hovered_url_.assign(new_url);
        if (ocr_explicit_mode_ || url_changed) {
            res.needs_redraw = true;
        }
    }
    return res;
}

bool CanvasOverlayView::OnPointerLeave() noexcept {
    const bool had_hover = (hovered_line_idx_ >= 0 || hovered_url_line_idx_ >= 0 || !hovered_url_.empty());
    hovered_line_idx_ = -1;
    hovered_url_line_idx_ = -1;
    hovered_url_quad_ = {};
    hovered_url_.clear();
    return had_hover;
}

OverlayPointerResult CanvasOverlayView::OnPointerUp(float x_px, float y_px, uint64_t) noexcept {
    OverlayPointerResult res{};
    if (divider_dragging_) {
        divider_dragging_ = false;
        res.consumed = true;
        res.needs_redraw = true;
        return res;
    }
    if (roi_.dragging) {
        roi_.dragging = false;
        roi_.armed = false;
        roi_.cur_x_px = x_px;
        roi_.cur_y_px = y_px;
        if (ExtractRectFromPoints(roi_.start_x_px, roi_.start_y_px, x_px, y_px, tf_, roi_.roi_norm)) {
            res.roi_completed = true;
            for (int i = 0; i < 4; ++i) res.roi_norm[i] = roi_.roi_norm[i];
            if (roi_.on_complete) roi_.on_complete(roi_.on_complete_ctx, roi_.roi_norm);
        }
        res.consumed = true;
        res.needs_redraw = true;
        return res;
    }
    if (ocr_dragging_) {
        const bool crossed = ocr_drag_crossed_;
        ocr_dragging_ = false;
        ocr_drag_crossed_ = false;
        if (crossed || ocr_explicit_mode_) {
            res.consumed = true;
            res.needs_redraw = true;
        } else if (ocr_sel_.active) {
            ocr_sel_.Clear();
            res.selection_changed = true;
            res.needs_redraw = true;
        }
        return res;
    }
    return res;
}

bool CanvasOverlayView::HandleEscapeTwoStage() noexcept {
    if (roi_.armed || roi_.dragging) {
        CancelRoiSelection();
        return true;
    }
    if (ocr_sel_.active) {
        ocr_sel_.Clear();
        return true;
    }
    if (ocr_explicit_mode_) {
        ocr_explicit_mode_ = false;
        return true;
    }
    return false;
}

void CanvasOverlayView::EmitQuadRect(qv::rhi::ISdfUiBatcher& batcher, const qv::core::OcrQuad& q,
                                     uint32_t fill_rgba8, uint32_t border_rgba8, float border_px,
                                     float radius_px) noexcept {
    float sx0 = 0.0f, sy0 = 0.0f, sx1 = 0.0f, sy1 = 0.0f;
    NormImageToScreen(q.min_x, q.min_y, tf_, sx0, sy0);
    NormImageToScreen(q.max_x, q.max_y, tf_, sx1, sy1);
    const float x = std::min(sx0, sx1), y = std::min(sy0, sy1);
    PushSolidRect(batcher, x, y, std::fabs(sx1 - sx0), std::fabs(sy1 - sy0),
                  fill_rgba8, border_rgba8, border_px, radius_px);
}

void CanvasOverlayView::Emit(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens,
                             float viewport_w_px, float viewport_h_px, uint64_t now_ms) noexcept {
    if (!HasVisibleContent(now_ms)) return;
    const float s = (tokens.dpi_scale > 0.25f) ? tokens.dpi_scale : 1.0f;
    const uint32_t accent = tokens.accent;
    const uint32_t line_fill = ScaleColorAlpha(accent, 0.10f);
    const uint32_t line_border = ScaleColorAlpha(accent, 0.36f);
    const uint32_t hover_fill = ScaleColorAlpha(accent, 0.20f);
    const uint32_t hover_border = ScaleColorAlpha(accent, 0.72f);
    const uint32_t sel_fill = ScaleColorAlpha(accent, ocr_explicit_mode_ ? 0.40f : 0.38f);

    // 1. OCR line boxes (explicit mode only; silent mode draws 0 idle boxes) and selected tokens.
    if (!ocr_doc_.Empty()) {
        for (size_t li = 0u; li < ocr_doc_.lines.size(); ++li) {
            const auto& line = ocr_doc_.lines[li];
            const bool is_url = (line.flags & QVX_TEXT_FLAG_URL) != 0u;
            const bool is_hov = (hovered_line_idx_ == static_cast<int32_t>(li));
            if (ocr_explicit_mode_) {
                if (is_url) {
                    EmitQuadRect(batcher, line.quad,
                                 ScaleColorAlpha(tokens.accent_text_primary, is_hov ? 0.26f : 0.15f),
                                 ScaleColorAlpha(tokens.accent_text_primary, is_hov ? 0.95f : 0.80f),
                                 1.5f, 2.0f * s);
                } else {
                    EmitQuadRect(batcher, line.quad,
                                 is_hov ? hover_fill : line_fill,
                                 is_hov ? hover_border : line_border,
                                 is_hov ? 1.25f : 1.0f, 2.0f * s);
                }
            }
            if (ocr_sel_.active && ocr_sel_.IsLineSelected(static_cast<int32_t>(li))) {
                if (line.token_count == 0u) {
                    EmitQuadRect(batcher, line.quad, sel_fill, 0u, 0.0f, 2.0f * s);
                } else {
                    for (uint32_t ti = 0u; ti < line.token_count; ++ti) {
                        if (ocr_sel_.IsTokenSelected(static_cast<int32_t>(li), static_cast<int32_t>(ti))) {
                            EmitQuadRect(batcher, ocr_doc_.tokens[static_cast<size_t>(line.token_start + ti)].quad,
                                         sel_fill, 0u, 0.0f, 2.0f * s);
                        }
                    }
                }
            }
        }
    }

    // 1b. Compact floating URL hover preview pill (0 extra glass blur passes).
    if (!hovered_url_.empty() && viewport_w_px > 24.0f) {
        const float font_px = tokens.font_caption_dip * s;
        const float pad_x = 8.0f * s;
        const float pad_y = 4.0f * s;
        const float max_text_w = std::max(40.0f * s, viewport_w_px - 16.0f * s - pad_x * 2.0f);
        const std::string disp_url = EllipsizeUrlUtf8(batcher, hovered_url_, font_px, max_text_w, tokens.locale_bcp47);
        if (!disp_url.empty()) {
            const float text_w = batcher.MeasureTextWidthPx(disp_url, font_px, tokens.locale_bcp47, false);
            const float pill_w = std::min(viewport_w_px - 16.0f * s, text_w + pad_x * 2.0f);
            const float pill_h = font_px + pad_y * 2.0f + 2.0f * s;
            float sx0 = 0.0f, sy0 = 0.0f, sx1 = 0.0f, sy1 = 0.0f;
            NormImageToScreen(hovered_url_quad_.min_x, hovered_url_quad_.min_y, tf_, sx0, sy0);
            NormImageToScreen(hovered_url_quad_.max_x, hovered_url_quad_.max_y, tf_, sx1, sy1);
            const float anchor_cx = (sx0 + sx1) * 0.5f;
            const float top_edge = std::min(sy0, sy1);
            const float bot_edge = std::max(sy0, sy1);
            const float px = std::clamp(anchor_cx - pill_w * 0.5f, 8.0f * s,
                                        std::max(8.0f * s, viewport_w_px - pill_w - 8.0f * s));
            const float gap = 6.0f * s;
            const float py = (top_edge >= pill_h + gap + 4.0f * s)
                                 ? (top_edge - pill_h - gap)
                                 : std::min(std::max(4.0f * s, viewport_h_px - pill_h - 4.0f * s), bot_edge + gap);
            const uint32_t pill_fill = tokens.solid_background_base;
            const uint32_t pill_border = ScaleColorAlpha(tokens.accent_text_primary, 0.55f);
            const uint32_t pill_fg = tokens.fg_normal;
            PushSolidRect(batcher, px, py, pill_w, pill_h, pill_fill, pill_border, 1.0f, pill_h * 0.5f);
            const float text_y = py + std::floor((pill_h - font_px * 1.25f) * 0.5f + 0.5f);
            batcher.PushTextRun(disp_url, px + pad_x, text_y, std::max(8.0f, pill_w - pad_x * 2.0f),
                                font_px, pill_fg, tokens.locale_bcp47, false);
        }
    }

    // 2. Generic vector highlight boxes (QR/VLM/qv_mcp.exe).
    for (const auto& b : custom_boxes_) {
        qv::core::OcrQuad q{};
        q.min_x = b.norm_rect[0]; q.min_y = b.norm_rect[1];
        q.max_x = b.norm_rect[2]; q.max_y = b.norm_rect[3];
        const uint32_t bd = (b.border_rgba8 != 0u) ? b.border_rgba8 : tokens.accent_text_primary;
        EmitQuadRect(batcher, q, b.fill_rgba8, bd, 1.5f * s, 3.0f * s);
    }

    // 3. ROI rubber-band (4-region subtle scrim + crisp border).
    if (roi_.dragging) {
        const float x = std::min(roi_.start_x_px, roi_.cur_x_px);
        const float y = std::min(roi_.start_y_px, roi_.cur_y_px);
        const float w = std::fabs(roi_.cur_x_px - roi_.start_x_px);
        const float h = std::fabs(roi_.cur_y_px - roi_.start_y_px);
        const uint32_t scrim = tokens.smoke_fill_default;
        PushSolidRect(batcher, 0.0f, 0.0f, viewport_w_px, y, scrim, 0u, 0.0f, 0.0f);
        PushSolidRect(batcher, 0.0f, y + h, viewport_w_px, viewport_h_px - (y + h), scrim, 0u, 0.0f, 0.0f);
        PushSolidRect(batcher, 0.0f, y, x, h, scrim, 0u, 0.0f, 0.0f);
        PushSolidRect(batcher, x + w, y, viewport_w_px - (x + w), h, scrim, 0u, 0.0f, 0.0f);
        PushSolidRect(batcher, x, y, w, h, tokens.bg_normal, accent, 1.75f * s, 2.0f * s);
    }

    // 4. Split-Curtain Compare divider line + handle.
    if (compare_active_) {
        const float dx = std::round(viewport_w_px * compare_split_ratio_);
        const uint32_t line_fg = ScaleColorAlpha(tokens.text_on_inverted_primary, 0.90f);
        PushSolidRect(batcher, dx - 1.0f, 0.0f, 2.0f, viewport_h_px, line_fg, tokens.surface_stroke_flyout, 0.5f, 0.0f);
        PushSolidRect(batcher, dx - 9.0f * s, viewport_h_px * 0.5f - 18.0f * s,
                      18.0f * s, 36.0f * s, tokens.solid_background_inverted, line_fg, 1.5f * s, 9.0f * s);
    }

    // 5. 80ms-delayed lightweight scanning progress strip at top edge (no glass pass).
    if (ShouldShowScanStrip(now_ms)) {
        const float bar_h = 3.0f * s;
        const float period = static_cast<float>((now_ms - scan_start_ms_) % 1200u) / 1200.0f;
        const float seg_w = std::max(80.0f * s, viewport_w_px * 0.25f);
        const float seg_x = (viewport_w_px + seg_w) * period - seg_w;
        PushSolidRect(batcher, 0.0f, 0.0f, viewport_w_px, bar_h, tokens.smoke_fill_subtle, 0u, 0.0f, 0.0f);
        PushSolidRect(batcher, seg_x, 0.0f, seg_w, bar_h, accent, 0u, 0.0f, 1.5f * s);
    }
}

} // namespace qv::ui
