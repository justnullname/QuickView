#pragma once
#include "qv_rhi/sdf_ui.h"
#include "qv_ui/ui_layout.h"
#include "qv_ui/ui_tokens.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace qv::ui {

struct TextFieldImeAnchor {
    bool  active = false;
    float caret_x_px = 0.0f;
    float caret_y_px = 0.0f;
    float line_h_px = 16.0f;
};

struct TextFieldKeyResult {
    bool consumed = false;
    bool changed = false;
    bool submitted = false;
    bool cancelled = false;
    bool needs_redraw = false;
    bool copy_requested = false;
    bool cut_requested = false;
    bool paste_requested = false;
};

struct TextFieldPointerResult {
    bool consumed = false;
    bool changed = false;
    bool needs_redraw = false;
    bool focus_changed = false;
};

// Reusable pure C++23 UTF-8 single-line text editor widget (zero <windows.h>, zero wchar_t).
// Designed for Settings live search, inline numeric slider input, and future dialogs.
class TextField {
public:
    using MeasureTextFn = float (*)(void* ctx, std::string_view utf8, float font_size_px,
                                    std::string_view locale_bcp47, bool bold);

    void SetText(std::string_view utf8);
    void Clear() noexcept;
    std::string_view Text() const noexcept { return text_utf8_; }

    void SetPlaceholder(std::string_view utf8) { placeholder_utf8_.assign(utf8); }
    std::string_view Placeholder() const noexcept { return placeholder_utf8_; }

    void SetNumericOnly(bool numeric) noexcept { numeric_only_ = numeric; }
    bool IsNumericOnly() const noexcept { return numeric_only_; }

    void SetAllowClearButton(bool allow) noexcept { allow_clear_button_ = allow; }
    void SetPillStyle(bool pill) noexcept { pill_style_ = pill; }
    bool IsPillStyle() const noexcept { return pill_style_; }
    void SetMaxBytes(size_t max_bytes) noexcept { max_bytes_ = (max_bytes > 0u) ? max_bytes : 1u; }
    size_t MaxBytes() const noexcept { return max_bytes_; }

    void SetFocused(bool focused) noexcept;
    bool IsFocused() const noexcept { return focused_; }

    size_t CaretByte() const noexcept { return caret_byte_; }
    size_t SelectionAnchorByte() const noexcept { return sel_anchor_byte_; }
    bool HasSelection() const noexcept { return sel_anchor_byte_ != caret_byte_; }
    void GetSelectionRange(size_t& out_start, size_t& out_end) const noexcept;
    std::string_view SelectedText() const noexcept;
    void SelectAll() noexcept;
    void DeleteSelection() noexcept;

    // Live IME pre-edit composition string (drawn with accent underline).
    void SetComposition(std::string_view comp_utf8, uint32_t cursor_utf8_bytes);
    void ClearComposition() noexcept;
    bool IsComposing() const noexcept { return !comp_utf8_.empty(); }
    std::string_view CompositionText() const noexcept { return comp_utf8_; }
    uint32_t CompositionCursorBytes() const noexcept { return comp_cursor_bytes_; }

    // UTF-8 codepoint-safe editing.
    bool InsertCodepoint(uint32_t cp);
    bool InsertUtf8(std::string_view utf8);
    TextFieldKeyResult OnKeyDown(uint32_t vk_code, uint8_t mods) noexcept;

    // Pointer interaction using the last emitted rect (or explicit rect_px).
    TextFieldPointerResult OnPointerMove(float x_px, float y_px, const UiTokens& tokens) noexcept;
    TextFieldPointerResult OnPointerDown(float x_px, float y_px, const UiTokens& tokens,
                                         bool is_double_click = false,
                                         MeasureTextFn measure = nullptr,
                                         void* measure_ctx = nullptr) noexcept;
    TextFieldPointerResult OnPointerUp() noexcept;
    void OnPointerLeave() noexcept;

    // Computes physical-pixel IME anchor coordinates under the active caret.
    TextFieldImeAnchor ComputeImeAnchor(const Rect& rect_px,
                                        float dpi_scale,
                                        float font_size_dip,
                                        std::string_view locale_bcp47 = "en-us",
                                        MeasureTextFn measure = nullptr,
                                        void* measure_ctx = nullptr) const noexcept;
    TextFieldImeAnchor ComputeImeAnchor(const UiTokens& tokens,
                                        MeasureTextFn measure = nullptr,
                                        void* measure_ctx = nullptr) const noexcept;

    Rect LastRectPx() const noexcept { return last_rect_px_; }
    void SetLastRectPx(const Rect& rect_px) noexcept { last_rect_px_ = rect_px; }

    void Emit(qv::rhi::ISdfUiBatcher& batcher,
              const UiTokens& tokens,
              const Rect& rect_px,
              float opacity = 1.0f) noexcept;

    static size_t PrevUtf8Boundary(std::string_view s, size_t byte_pos) noexcept;
    static size_t NextUtf8Boundary(std::string_view s, size_t byte_pos) noexcept;
    static size_t EncodeUtf8(uint32_t cp, char out[4]) noexcept;

private:
    float MeasureWidth(std::string_view s, float font_px, std::string_view locale,
                       MeasureTextFn measure, void* ctx) const noexcept;
    size_t HitTestCaretByte(float x_px, const UiTokens& tokens,
                            MeasureTextFn measure, void* ctx) const noexcept;
    void EnsureCaretVisible(float inner_w_px, float font_px, std::string_view locale,
                            MeasureTextFn measure, void* ctx) noexcept;
    Rect ComputeClearButtonRect(const Rect& rect_px, float dpi_scale) const noexcept;
    bool IsCodepointAllowed(uint32_t cp) const noexcept;

    std::string text_utf8_;
    std::string comp_utf8_;
    std::string placeholder_utf8_;
    size_t      caret_byte_ = 0u;
    size_t      sel_anchor_byte_ = 0u;
    uint32_t    comp_cursor_bytes_ = 0u;
    float       scroll_x_px_ = 0.0f;
    size_t      max_bytes_ = 256u;
    bool        focused_ = false;
    bool        numeric_only_ = false;
    bool        allow_clear_button_ = true;
    bool        pill_style_ = false;
    bool        hovered_clear_ = false;
    bool        dragging_sel_ = false;
    Rect        last_rect_px_{};
    float       last_font_px_ = 12.0f;
    std::string_view last_locale_ = "en-us";
};

} // namespace qv::ui
