#include "qv_ui/modal_views.h"
#include "qv_ui/i18n_strings.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cmath>

namespace qv::ui {

namespace {

constexpr uint32_t kVkReturn = 0x0Du, kVkEscape = 0x1Bu;

void PushDimmerBackdrop(qv::rhi::ISdfUiBatcher& b, const UiTokens& tok, float vw, float vh) noexcept {
    if (!tok.glass_ambient_dimmer) return;
    qv::rhi::SdfPrimitive dim{};
    dim.rect[2] = vw; dim.rect[3] = vh;
    dim.fill_rgba8 = tok.is_dark ? 0x55000000u : 0x3DF0F2F6u;
    b.PushPrimitive(dim);
}

void EmitWrappedTwoLines(qv::rhi::ISdfUiBatcher& b, std::string_view text, float x, float y,
                         float max_w, float line_h, float font_px, uint32_t color,
                         std::string_view locale) noexcept {
    if (text.empty() || max_w <= 8.0f) return;
    if (b.MeasureTextWidthPx(text, font_px, locale, false) <= max_w) {
        b.PushTextRun(text, x, y, max_w, font_px, color, locale, false); return;
    }
    size_t split = 0u, last_space = std::string_view::npos, pos = 0u;
    while (pos < text.size()) {
        const uint8_t c = static_cast<uint8_t>(text[pos]);
        const size_t step = (c < 0x80u) ? 1u : ((c & 0xE0u) == 0xC0u) ? 2u :
                            ((c & 0xF0u) == 0xE0u) ? 3u : 4u;
        const size_t next = std::min(text.size(), pos + step);
        if (text[pos] == ' ') last_space = pos;
        if (b.MeasureTextWidthPx(text.substr(0u, next), font_px, locale, false) > max_w) break;
        split = pos = next;
    }
    if (split == 0u) split = text.size();
    if (last_space != std::string_view::npos && last_space > split / 2u) split = last_space;
    b.PushTextRun(text.substr(0u, split), x, y, max_w, font_px, color, locale, false);
    size_t r0 = split;
    while (r0 < text.size() && text[r0] == ' ') ++r0;
    if (r0 < text.size()) b.PushTextRun(text.substr(r0), x, y + line_h, max_w, font_px, color, locale, false);
}

} // namespace

void ConfirmDialogView::Open(const OpenDesc& desc) {
    open_ = true; danger_ = desc.danger; hover_cancel_ = hover_confirm_ = false;
    title_utf8_.assign(desc.title_utf8); message_utf8_.assign(desc.message_utf8);
    confirm_label_utf8_.assign(desc.confirm_label_utf8); cancel_label_utf8_.assign(desc.cancel_label_utf8);
    on_result_ = desc.on_result; user_ctx_ = desc.user_ctx;
}

void ConfirmDialogView::Dismiss(bool confirmed) noexcept {
    if (!open_) return;
    open_ = hover_cancel_ = hover_confirm_ = false;
    ResultCallback cb = on_result_; void* ctx = user_ctx_;
    on_result_ = nullptr; user_ctx_ = nullptr;
    if (cb) cb(ctx, confirmed);
}

Rect ConfirmDialogView::ComputePanelRect(float vw, float vh, float dpi) const noexcept {
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    const float w = std::max(DpToPx(220.0f, s), std::min(DpToPx(kMaxWidthDp, s), vw - DpToPx(32.0f, s)));
    const float h = DpToPx(kHeightDp, s);
    return Rect{std::floor((vw - w) * 0.5f + 0.5f),
                std::max(DpToPx(24.0f, s), std::floor((vh - h) * 0.5f + 0.5f)), w, h};
}

void ConfirmDialogView::ComputeButtonRects(const Rect& panel, float dpi,
                                           Rect& out_cancel, Rect& out_confirm) const noexcept {
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    const float pad = DpToPx(18.0f, s), bw = DpToPx(88.0f, s), bh = DpToPx(32.0f, s);
    const float by = panel.Bottom() - pad - bh;
    out_confirm = Rect{panel.Right() - pad - bw, by, bw, bh};
    out_cancel = Rect{out_confirm.x - DpToPx(10.0f, s) - bw, by, bw, bh};
}

ModalActionResult ConfirmDialogView::OnPointerMove(float x, float y, float vw, float vh,
                                                   float dpi) noexcept {
    ModalActionResult res{};
    if (!open_) return res;
    res.consumed = true;
    Rect cancel_r{}, confirm_r{};
    ComputeButtonRects(ComputePanelRect(vw, vh, dpi), dpi, cancel_r, confirm_r);
    const bool hc = cancel_r.Contains(x, y), hk = confirm_r.Contains(x, y);
    if (hc != hover_cancel_ || hk != hover_confirm_) {
        hover_cancel_ = hc; hover_confirm_ = hk; res.needs_redraw = true;
    }
    return res;
}

ModalActionResult ConfirmDialogView::OnPointerDown(float x, float y, float vw, float vh,
                                                   float dpi) noexcept {
    ModalActionResult res{};
    if (!open_) return res;
    res.consumed = true;
    const Rect panel = ComputePanelRect(vw, vh, dpi);
    Rect cancel_r{}, confirm_r{};
    ComputeButtonRects(panel, dpi, cancel_r, confirm_r);
    if (confirm_r.Contains(x, y)) { Dismiss(true); res.closed = res.confirmed = res.needs_redraw = true; }
    else if (cancel_r.Contains(x, y) || !panel.Contains(x, y)) { Dismiss(false); res.closed = res.needs_redraw = true; }
    return res;
}

ModalActionResult ConfirmDialogView::OnKeyDown(uint32_t vk) noexcept {
    ModalActionResult res{};
    if (!open_) return res;
    res.consumed = true;
    if (vk == kVkReturn) { Dismiss(true); res.closed = res.confirmed = res.needs_redraw = true; }
    else if (vk == kVkEscape) { Dismiss(false); res.closed = res.needs_redraw = true; }
    return res;
}

void ConfirmDialogView::OnPointerLeave() noexcept { hover_cancel_ = hover_confirm_ = false; }

void ConfirmDialogView::Emit(qv::rhi::ISdfUiBatcher& b, const UiTokens& tok,
                             float vw, float vh) noexcept {
    if (!open_ || vw <= 1.0f || vh <= 1.0f) return;
    const float s = tok.dpi_scale;
    const Rect panel = ComputePanelRect(vw, vh, s);
    PushDimmerBackdrop(b, tok, vw, vh);
    widgets::DrawSurface(b, tok, SurfaceVariant::AmbientCloud, panel, DpToPx(14.0f, s), 1.0f);

    const float pad = DpToPx(20.0f, s), iw = std::max(16.0f, panel.w - pad * 2.0f);
    const float body_px = tok.font_body_dip * s;
    b.PushTextRun(title_utf8_, panel.x + pad, panel.y + DpToPx(18.0f, s), iw,
                  tok.font_subtitle_dip * s, tok.fg_normal, tok.locale_bcp47, true);
    EmitWrappedTwoLines(b, message_utf8_, panel.x + pad, panel.y + DpToPx(52.0f, s),
                        iw, body_px * 1.45f, body_px, tok.fg_muted, tok.locale_bcp47);

    Rect cancel_r{}, confirm_r{};
    ComputeButtonRects(panel, s, cancel_r, confirm_r);
    widgets::ButtonOpts bc{};
    bc.variant = widgets::ButtonVariant::Secondary; bc.hovered = hover_cancel_;
    bc.label = cancel_label_utf8_.empty() ? GetString(tok.resolved_language, StringId::Common_Cancel)
                                          : std::string_view(cancel_label_utf8_);
    widgets::DrawButton(b, tok, cancel_r, bc);

    widgets::ButtonOpts bk{};
    bk.variant = danger_ ? widgets::ButtonVariant::Danger : widgets::ButtonVariant::Primary;
    bk.hovered = hover_confirm_;
    bk.label = confirm_label_utf8_.empty() ? GetString(tok.resolved_language, StringId::Common_Confirm)
                                           : std::string_view(confirm_label_utf8_);
    widgets::DrawButton(b, tok, confirm_r, bk);
}

} // namespace qv::ui
