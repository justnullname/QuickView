#include "qv_ui/text_field.h"
#include "qv_core/input_arbiter.h"
#include <algorithm>
#include <cmath>

namespace qv::ui {

namespace {

constexpr uint32_t kVkBack = 0x08u, kVkReturn = 0x0Du, kVkEscape = 0x1Bu;
constexpr uint32_t kVkEnd = 0x23u, kVkHome = 0x24u, kVkLeft = 0x25u, kVkRight = 0x27u, kVkDelete = 0x2Eu;

float EstimateUtf8WidthPx(std::string_view utf8, float font_px) noexcept {
    float units = 0.0f;
    for (size_t i = 0; i < utf8.size();) {
        const uint8_t b = static_cast<uint8_t>(utf8[i]);
        if (b < 0x80u) {
            units += (b == ' ' || b == '.' || b == ':' || b == '/' || b == 'i' || b == 'l') ? 0.34f : 0.56f;
            i += 1u;
        } else if ((b & 0xE0u) == 0xC0u) { units += 0.62f; i += 2u; }
        else if ((b & 0xF0u) == 0xE0u) { units += 1.0f; i += 3u; }
        else { units += 1.0f; i += 4u; }
    }
    return units * font_px;
}

void PushSolidRect(qv::rhi::ISdfUiBatcher& batcher, const Rect& r, float radius,
                   uint32_t fill_argb8, uint32_t border_argb8 = 0u, float border_w = 0.0f) noexcept {
    if (r.Empty()) return;
    qv::rhi::SdfPrimitive p{};
    r.ToArray(p.rect);
    p.corner_radius = std::min(radius, std::min(r.w, r.h) * 0.5f);
    p.squircle_n = 2.0f;
    p.fill_rgba8 = fill_argb8;
    p.border_rgba8 = border_argb8;
    p.border_width = border_w;
    batcher.PushPrimitive(p);
}

bool DecodeNextUtf8(std::string_view s, size_t& io_pos, uint32_t& out_cp) noexcept {
    if (io_pos >= s.size()) return false;
    const uint8_t b0 = static_cast<uint8_t>(s[io_pos]);
    if (b0 < 0x80u) { out_cp = b0; ++io_pos; return true; }
    if ((b0 & 0xE0u) == 0xC0u && io_pos + 1u < s.size()) {
        out_cp = ((b0 & 0x1Fu) << 6u) | (static_cast<uint8_t>(s[io_pos + 1u]) & 0x3Fu);
        io_pos += 2u; return true;
    }
    if ((b0 & 0xF0u) == 0xE0u && io_pos + 2u < s.size()) {
        out_cp = ((b0 & 0x0Fu) << 12u) | ((static_cast<uint8_t>(s[io_pos + 1u]) & 0x3Fu) << 6u) |
                 (static_cast<uint8_t>(s[io_pos + 2u]) & 0x3Fu);
        io_pos += 3u; return true;
    }
    if ((b0 & 0xF8u) == 0xF0u && io_pos + 3u < s.size()) {
        out_cp = ((b0 & 0x07u) << 18u) | ((static_cast<uint8_t>(s[io_pos + 1u]) & 0x3Fu) << 12u) |
                 ((static_cast<uint8_t>(s[io_pos + 2u]) & 0x3Fu) << 6u) |
                 (static_cast<uint8_t>(s[io_pos + 3u]) & 0x3Fu);
        io_pos += 4u; return true;
    }
    ++io_pos; out_cp = 0xFFFDu; return true;
}

float BatcherMeasureAdapter(void* ctx, std::string_view utf8, float font_size_px,
                            std::string_view locale_bcp47, bool bold) {
    const auto* b = static_cast<const qv::rhi::ISdfUiBatcher*>(ctx);
    return b ? b->MeasureTextWidthPx(utf8, font_size_px, locale_bcp47, bold) : 0.0f;
}

} // namespace

size_t TextField::PrevUtf8Boundary(std::string_view s, size_t byte_pos) noexcept {
    if (byte_pos == 0u) return 0u;
    size_t i = std::min(byte_pos, s.size());
    do { --i; } while (i > 0u && (static_cast<uint8_t>(s[i]) & 0xC0u) == 0x80u);
    return i;
}

size_t TextField::NextUtf8Boundary(std::string_view s, size_t byte_pos) noexcept {
    const size_t n = s.size();
    if (byte_pos >= n) return n;
    size_t i = byte_pos + 1u;
    while (i < n && (static_cast<uint8_t>(s[i]) & 0xC0u) == 0x80u) ++i;
    return i;
}

size_t TextField::EncodeUtf8(uint32_t cp, char out[4]) noexcept {
    if (cp <= 0x7Fu) { out[0] = static_cast<char>(cp); return 1u; }
    if (cp <= 0x7FFu) {
        out[0] = static_cast<char>(0xC0u | (cp >> 6u));
        out[1] = static_cast<char>(0x80u | (cp & 0x3Fu));
        return 2u;
    }
    if (cp <= 0xFFFFu) {
        out[0] = static_cast<char>(0xE0u | (cp >> 12u));
        out[1] = static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu));
        out[2] = static_cast<char>(0x80u | (cp & 0x3Fu));
        return 3u;
    }
    if (cp <= 0x10FFFFu) {
        out[0] = static_cast<char>(0xF0u | (cp >> 18u));
        out[1] = static_cast<char>(0x80u | ((cp >> 12u) & 0x3Fu));
        out[2] = static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu));
        out[3] = static_cast<char>(0x80u | (cp & 0x3Fu));
        return 4u;
    }
    return 0u;
}

void TextField::SetText(std::string_view utf8) { Clear(); (void)InsertUtf8(utf8); }

void TextField::Clear() noexcept {
    text_utf8_.clear(); comp_utf8_.clear();
    caret_byte_ = sel_anchor_byte_ = comp_cursor_bytes_ = 0u;
    scroll_x_px_ = 0.0f; hovered_clear_ = false;
}

void TextField::SetFocused(bool focused) noexcept {
    focused_ = focused;
    if (!focused_) { ClearComposition(); dragging_sel_ = false; }
}

void TextField::GetSelectionRange(size_t& out_start, size_t& out_end) const noexcept {
    out_start = std::min(caret_byte_, sel_anchor_byte_);
    out_end = std::max(caret_byte_, sel_anchor_byte_);
}

std::string_view TextField::SelectedText() const noexcept {
    size_t lo = 0u, hi = 0u; GetSelectionRange(lo, hi);
    return std::string_view(text_utf8_).substr(lo, hi - lo);
}

void TextField::SelectAll() noexcept { sel_anchor_byte_ = 0u; caret_byte_ = text_utf8_.size(); }

void TextField::DeleteSelection() noexcept {
    if (!HasSelection()) return;
    size_t lo = 0u, hi = 0u; GetSelectionRange(lo, hi);
    text_utf8_.erase(lo, hi - lo);
    caret_byte_ = sel_anchor_byte_ = lo;
}

void TextField::SetComposition(std::string_view comp_utf8, uint32_t cursor_utf8_bytes) {
    if (HasSelection() && !comp_utf8.empty()) DeleteSelection();
    comp_utf8_.assign(comp_utf8);
    comp_cursor_bytes_ = std::min<uint32_t>(cursor_utf8_bytes, static_cast<uint32_t>(comp_utf8_.size()));
}

void TextField::ClearComposition() noexcept { comp_utf8_.clear(); comp_cursor_bytes_ = 0u; }

bool TextField::IsCodepointAllowed(uint32_t cp) const noexcept {
    if (cp < 0x20u || cp == 0x7Fu || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) return false;
    if (!numeric_only_) return true;
    if (cp >= '0' && cp <= '9') return true;
    size_t lo = 0u, hi = 0u; GetSelectionRange(lo, hi);
    if (cp == '.') {
        for (size_t i = 0; i < text_utf8_.size(); ++i) {
            if (!(i >= lo && i < hi) && text_utf8_[i] == '.') return false;
        }
        return true;
    }
    if (cp == '-') return lo == 0u && (hi >= text_utf8_.size() || text_utf8_[hi] != '-');
    return false;
}

bool TextField::InsertCodepoint(uint32_t cp) {
    if (!IsCodepointAllowed(cp)) return false;
    char buf[4]{};
    const size_t len = EncodeUtf8(cp, buf);
    size_t lo = 0u, hi = 0u; GetSelectionRange(lo, hi);
    if (len == 0u || (text_utf8_.size() - (hi - lo) + len) > max_bytes_) return false;
    if (HasSelection()) DeleteSelection();
    text_utf8_.insert(caret_byte_, buf, len);
    caret_byte_ += len;
    sel_anchor_byte_ = caret_byte_;
    return true;
}

bool TextField::InsertUtf8(std::string_view utf8) {
    bool changed = false;
    size_t pos = 0u;
    uint32_t cp = 0u;
    while (DecodeNextUtf8(utf8, pos, cp)) changed = InsertCodepoint(cp) || changed;
    return changed;
}

TextFieldKeyResult TextField::OnKeyDown(uint32_t vk_code, uint8_t mods) noexcept {
    TextFieldKeyResult res{};
    if (!focused_) return res;
    if (IsComposing()) { res.consumed = true; res.needs_redraw = true; return res; } // Contract 03#7

    const bool ctrl = (mods & qv::core::MOD_CTRL) != 0;
    const bool shift = (mods & qv::core::MOD_SHIFT) != 0;
    const bool alt = (mods & qv::core::MOD_ALT) != 0;
    if (ctrl && !alt) {
        if (vk_code == 'A') { SelectAll(); res.consumed = res.needs_redraw = true; return res; }
        if (vk_code == 'C') { res.consumed = true; res.copy_requested = HasSelection(); return res; }
        if (vk_code == 'X') { res.consumed = true; res.cut_requested = HasSelection(); return res; }
        if (vk_code == 'V') { res.consumed = true; res.paste_requested = true; return res; }
    }

    size_t lo = 0u, hi = 0u; GetSelectionRange(lo, hi);
    switch (vk_code) {
        case kVkLeft:
            caret_byte_ = (!shift && HasSelection()) ? lo : PrevUtf8Boundary(text_utf8_, caret_byte_);
            if (!shift) sel_anchor_byte_ = caret_byte_;
            res.consumed = res.needs_redraw = true; return res;
        case kVkRight:
            caret_byte_ = (!shift && HasSelection()) ? hi : NextUtf8Boundary(text_utf8_, caret_byte_);
            if (!shift) sel_anchor_byte_ = caret_byte_;
            res.consumed = res.needs_redraw = true; return res;
        case kVkHome:
            caret_byte_ = 0u; if (!shift) sel_anchor_byte_ = 0u;
            res.consumed = res.needs_redraw = true; return res;
        case kVkEnd:
            caret_byte_ = text_utf8_.size(); if (!shift) sel_anchor_byte_ = caret_byte_;
            res.consumed = res.needs_redraw = true; return res;
        case kVkBack:
            if (HasSelection()) { DeleteSelection(); res.changed = true; }
            else if (caret_byte_ > 0u) {
                const size_t prev = PrevUtf8Boundary(text_utf8_, caret_byte_);
                text_utf8_.erase(prev, caret_byte_ - prev);
                caret_byte_ = sel_anchor_byte_ = prev; res.changed = true;
            }
            res.consumed = true; res.needs_redraw = res.changed; return res;
        case kVkDelete:
            if (HasSelection()) { DeleteSelection(); res.changed = true; }
            else if (caret_byte_ < text_utf8_.size()) {
                text_utf8_.erase(caret_byte_, NextUtf8Boundary(text_utf8_, caret_byte_) - caret_byte_);
                res.changed = true;
            }
            res.consumed = true; res.needs_redraw = res.changed; return res;
        case kVkReturn: res.consumed = res.submitted = true; return res;
        case kVkEscape: res.consumed = res.cancelled = true; return res;
        default:
            if (!ctrl && !alt && ((vk_code >= '0' && vk_code <= '9') || (vk_code >= 'A' && vk_code <= 'Z') ||
                                  vk_code == 0x20u || vk_code >= 0xBAu)) res.consumed = true;
            return res;
    }
}

Rect TextField::ComputeClearButtonRect(const Rect& rect_px, float dpi_scale) const noexcept {
    if (!allow_clear_button_ || text_utf8_.empty() || rect_px.Empty()) return {};
    const float btn = std::min(rect_px.h - DpToPx(4.0f, dpi_scale), DpToPx(20.0f, dpi_scale));
    return (btn > 4.0f) ? Rect{rect_px.Right() - btn - DpToPx(4.0f, dpi_scale), rect_px.CenterY() - btn * 0.5f, btn, btn} : Rect{};
}

float TextField::MeasureWidth(std::string_view s, float font_px, std::string_view locale,
                              MeasureTextFn measure, void* ctx) const noexcept {
    if (s.empty()) return 0.0f;
    return measure ? measure(ctx, s, font_px, locale, false) : EstimateUtf8WidthPx(s, font_px);
}

size_t TextField::HitTestCaretByte(float x_px, const UiTokens& tokens, MeasureTextFn measure, void* ctx) const noexcept {
    const float pad_x = DpToPx(pill_style_ ? 12.0f : 8.0f, tokens.dpi_scale);
    const float rel_x = std::max(0.0f, x_px - (last_rect_px_.x + pad_x) + scroll_x_px_);
    const float font_px = tokens.font_body_dip * tokens.dpi_scale;
    size_t best_pos = 0u, pos = 0u;
    float best_diff = rel_x;
    while (pos < text_utf8_.size()) {
        const size_t next = NextUtf8Boundary(text_utf8_, pos);
        const float diff = std::fabs(MeasureWidth(std::string_view(text_utf8_).substr(0u, next),
                                                  font_px, tokens.locale_bcp47, measure, ctx) - rel_x);
        if (diff <= best_diff) { best_diff = diff; best_pos = next; } else break;
        pos = next;
    }
    return best_pos;
}

void TextField::EnsureCaretVisible(float inner_w_px, float font_px, std::string_view locale,
                                   MeasureTextFn measure, void* ctx) noexcept {
    if (inner_w_px <= 4.0f) { scroll_x_px_ = 0.0f; return; }
    float cx = MeasureWidth(std::string_view(text_utf8_).substr(0u, caret_byte_), font_px, locale, measure, ctx);
    if (!comp_utf8_.empty()) {
        cx += MeasureWidth(std::string_view(comp_utf8_).substr(0u, comp_cursor_bytes_), font_px, locale, measure, ctx);
    }
    const float margin = std::min(12.0f, inner_w_px * 0.15f);
    if (cx - scroll_x_px_ > inner_w_px - margin) scroll_x_px_ = cx - (inner_w_px - margin);
    else if (cx - scroll_x_px_ < 0.0f) scroll_x_px_ = std::max(0.0f, cx - margin);
    if (scroll_x_px_ < 0.0f) scroll_x_px_ = 0.0f;
}

TextFieldPointerResult TextField::OnPointerMove(float x_px, float y_px, const UiTokens& tokens) noexcept {
    TextFieldPointerResult res{};
    const bool over_clear = ComputeClearButtonRect(last_rect_px_, tokens.dpi_scale).Contains(x_px, y_px);
    if (over_clear != hovered_clear_) { hovered_clear_ = over_clear; res.needs_redraw = true; }
    if (dragging_sel_ && focused_) {
        const size_t np = HitTestCaretByte(x_px, tokens, nullptr, nullptr);
        if (np != caret_byte_) { caret_byte_ = np; res.needs_redraw = true; }
        res.consumed = true;
    } else if (last_rect_px_.Contains(x_px, y_px)) res.consumed = true;
    return res;
}

TextFieldPointerResult TextField::OnPointerDown(float x_px, float y_px, const UiTokens& tokens,
                                                bool is_double_click, MeasureTextFn measure, void* measure_ctx) noexcept {
    TextFieldPointerResult res{};
    if (!last_rect_px_.Contains(x_px, y_px)) {
        if (focused_) { SetFocused(false); res.focus_changed = res.needs_redraw = true; }
        return res;
    }
    if (ComputeClearButtonRect(last_rect_px_, tokens.dpi_scale).Contains(x_px, y_px)) {
        Clear();
        if (!focused_) { focused_ = true; res.focus_changed = true; }
        res.consumed = res.changed = res.needs_redraw = true;
        return res;
    }
    if (!focused_) { focused_ = true; res.focus_changed = true; }
    if (is_double_click) { SelectAll(); dragging_sel_ = false; }
    else { caret_byte_ = sel_anchor_byte_ = HitTestCaretByte(x_px, tokens, measure, measure_ctx); dragging_sel_ = true; }
    res.consumed = res.needs_redraw = true;
    return res;
}

TextFieldPointerResult TextField::OnPointerUp() noexcept {
    TextFieldPointerResult res{};
    if (dragging_sel_) { dragging_sel_ = false; res.consumed = true; }
    return res;
}

void TextField::OnPointerLeave() noexcept { hovered_clear_ = false; }

TextFieldImeAnchor TextField::ComputeImeAnchor(const Rect& rect_px, float dpi_scale,
                                               float font_size_dip, std::string_view locale_bcp47,
                                               MeasureTextFn measure, void* measure_ctx) const noexcept {
    TextFieldImeAnchor a{};
    if (!focused_ || rect_px.Empty()) return a;
    const float s = (dpi_scale > 0.25f) ? dpi_scale : 1.0f;
    const float pad_x = DpToPx(pill_style_ ? 12.0f : 8.0f, s), font_px = font_size_dip * s;
    float caret_off = MeasureWidth(std::string_view(text_utf8_).substr(0u, caret_byte_), font_px, locale_bcp47, measure, measure_ctx);
    if (!comp_utf8_.empty()) {
        caret_off += MeasureWidth(std::string_view(comp_utf8_).substr(0u, comp_cursor_bytes_), font_px, locale_bcp47, measure, measure_ctx);
    }
    const float max_x = std::max(rect_px.x + pad_x, rect_px.Right() - pad_x - ((!text_utf8_.empty() && allow_clear_button_) ? DpToPx(24.0f, s) : 0.0f));
    const float line_h = std::max(font_px * 1.25f, DpToPx(14.0f, s));
    a.active = true;
    a.caret_x_px = std::floor(std::clamp(rect_px.x + pad_x + caret_off - scroll_x_px_, rect_px.x + pad_x, max_x) + 0.5f);
    a.caret_y_px = std::floor(rect_px.CenterY() - line_h * 0.5f + 0.5f);
    a.line_h_px = std::floor(line_h + 0.5f);
    return a;
}

TextFieldImeAnchor TextField::ComputeImeAnchor(const UiTokens& tokens, MeasureTextFn measure, void* measure_ctx) const noexcept {
    return ComputeImeAnchor(last_rect_px_, tokens.dpi_scale, tokens.font_body_dip, tokens.locale_bcp47, measure, measure_ctx);
}

void TextField::Emit(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens, const Rect& rect_px, float opacity) noexcept {
    if (rect_px.Empty() || opacity <= 0.001f) return;
    last_rect_px_ = rect_px;
    const float s = tokens.dpi_scale, op = std::clamp(opacity, 0.0f, 1.0f), font_px = tokens.font_body_dip * s;
    last_font_px_ = font_px; last_locale_ = tokens.locale_bcp47;

    const float radius = pill_style_ ? (rect_px.h * 0.5f) : tokens.radius_sm;
    const uint32_t bg = pill_style_ ? (tokens.is_dark ? 0x2E000000u : 0x12000000u) : tokens.subcard_fill;
    PushSolidRect(batcher, rect_px, radius, ScaleColorAlpha(bg, op),
                  ScaleColorAlpha(focused_ ? tokens.accent : tokens.border_subtle, op),
                  DpToPx(focused_ ? 1.5f : 1.0f, s));

    const float pad_x = DpToPx(pill_style_ ? 12.0f : 8.0f, s);
    const Rect clear_r = ComputeClearButtonRect(rect_px, s);
    const float right_edge = clear_r.Empty() ? (rect_px.Right() - pad_x) : (clear_r.x - DpToPx(4.0f, s));
    const float inner_w = std::max(8.0f, right_edge - (rect_px.x + pad_x));
    EnsureCaretVisible(inner_w, font_px, tokens.locale_bcp47, &BatcherMeasureAdapter, &batcher);

    const float text_x = rect_px.x + pad_x - scroll_x_px_, line_h = font_px * 1.25f;
    const float text_y = rect_px.y + std::floor((rect_px.h - line_h) * 0.5f + 0.5f);
    if (text_utf8_.empty() && comp_utf8_.empty()) {
        if (!placeholder_utf8_.empty()) {
            batcher.PushTextRun(placeholder_utf8_, rect_px.x + pad_x, text_y, inner_w, font_px,
                                ScaleColorAlpha(tokens.fg_disabled, op), tokens.locale_bcp47, false);
        }
    } else {
        if (HasSelection()) {
            size_t lo = 0u, hi = 0u; GetSelectionRange(lo, hi);
            const float x0 = std::max(rect_px.x + pad_x, text_x + batcher.MeasureTextWidthPx(std::string_view(text_utf8_).substr(0u, lo), font_px, tokens.locale_bcp47, false));
            const float x1 = std::min(right_edge, text_x + batcher.MeasureTextWidthPx(std::string_view(text_utf8_).substr(0u, hi), font_px, tokens.locale_bcp47, false));
            if (x1 > x0) PushSolidRect(batcher, Rect{x0, text_y, x1 - x0, line_h}, DpToPx(2.0f, s), ScaleColorAlpha(tokens.accent, 0.30f * op));
        }
        const std::string_view before(text_utf8_.data(), caret_byte_);
        const std::string_view after(text_utf8_.data() + caret_byte_, text_utf8_.size() - caret_byte_);
        const float bw = before.empty() ? 0.0f : batcher.MeasureTextWidthPx(before, font_px, tokens.locale_bcp47, false);
        const float cw = comp_utf8_.empty() ? 0.0f : batcher.MeasureTextWidthPx(comp_utf8_, font_px, tokens.locale_bcp47, false);
        const uint32_t fg = ScaleColorAlpha(tokens.fg_normal, op);
        if (!before.empty()) batcher.PushTextRun(before, text_x, text_y, std::max(8.0f, right_edge - text_x), font_px, fg, tokens.locale_bcp47, false);
        if (!comp_utf8_.empty()) {
            const float cx = text_x + bw;
            batcher.PushTextRun(comp_utf8_, cx, text_y, std::max(8.0f, right_edge - cx), font_px, fg, tokens.locale_bcp47, false);
            const float ux0 = std::max(rect_px.x + pad_x, cx), ux1 = std::min(right_edge, cx + cw);
            if (ux1 > ux0) PushSolidRect(batcher, Rect{ux0, text_y + line_h - DpToPx(1.5f, s), ux1 - ux0, DpToPx(1.5f, s)}, 0.0f, ScaleColorAlpha(tokens.accent, op));
        }
        if (!after.empty()) batcher.PushTextRun(after, text_x + bw + cw, text_y, std::max(8.0f, right_edge - (text_x + bw + cw)), font_px, fg, tokens.locale_bcp47, false);
    }
    if (focused_) {
        const auto a = ComputeImeAnchor(rect_px, s, tokens.font_body_dip, tokens.locale_bcp47, &BatcherMeasureAdapter, &batcher);
        PushSolidRect(batcher, Rect{a.caret_x_px, a.caret_y_px, std::max(1.0f, DpToPx(1.5f, s)), a.line_h_px}, 0.0f, ScaleColorAlpha(tokens.accent, op));
    }
    if (!clear_r.Empty()) {
        if (hovered_clear_) PushSolidRect(batcher, clear_r, clear_r.h * 0.5f, ScaleColorAlpha(tokens.bg_hover, op));
        const Rect ic = CenterIn(clear_r, DpToPx(10.0f, s), DpToPx(10.0f, s));
        (void)batcher.PushVectorIcon("ui.close", ic.x, ic.y, ic.w, ScaleColorAlpha(hovered_clear_ ? tokens.fg_normal : tokens.fg_muted, op));
    }
}

} // namespace qv::ui
