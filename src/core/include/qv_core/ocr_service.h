#pragma once
#include "qvx_text.h"
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace qv::core {

struct OcrQuad {
    float x[4] = {};
    float y[4] = {};
    float min_x = 0.0f;
    float min_y = 0.0f;
    float max_x = 0.0f;
    float max_y = 0.0f;

    void RecomputeBounds() noexcept;
    bool ContainsPoint(float nx, float ny) const noexcept;
};

struct OcrToken {
    OcrQuad  quad{};
    uint32_t utf8_offset = 0u;
    uint32_t utf8_len = 0u;
    float    confidence = 1.0f;
    uint8_t  space_after = 0u;
};

struct OcrLine {
    OcrQuad  quad{};
    uint32_t utf8_offset = 0u;
    uint32_t utf8_len = 0u;
    uint32_t token_start = 0u;
    uint32_t token_count = 0u;
    float    confidence = 1.0f;
    uint32_t flags = QVX_TEXT_FLAG_NONE;
};

struct OcrDocument {
    float                 text_angle_deg = 0.0f;
    std::vector<OcrLine>  lines{};
    std::vector<OcrToken> tokens{};
    std::string           utf8_pool{};
    std::string           engine_tag{}; // "native", plugin_id, or "winrt"

    void Clear() noexcept {
        text_angle_deg = 0.0f;
        lines.clear();
        tokens.clear();
        utf8_pool.clear();
        engine_tag.clear();
    }

    bool Empty() const noexcept { return lines.empty() || utf8_pool.empty(); }
    std::string_view LineText(size_t line_idx) const noexcept;
    std::string_view TokenText(size_t token_idx) const noexcept;
};

struct OcrHitPoint {
    int32_t line_idx = -1;
    int32_t token_idx = -1; // -1 if only line matched
    bool    Valid() const noexcept { return line_idx >= 0; }
};

struct OcrSelection {
    bool    active = false;
    int32_t start_line = -1;
    int32_t start_token = -1;
    int32_t end_line = -1;
    int32_t end_token = -1;

    void Clear() noexcept { *this = OcrSelection{}; }
    bool IsTokenSelected(int32_t line_idx, int32_t token_idx) const noexcept;
    bool IsLineSelected(int32_t line_idx) const noexcept;
};

// Strictly validates HTTP/HTTPS URLs: rejects control chars, whitespace, quotes, backslashes, and userinfo '@'.
bool IsSafeHttpUrl(std::string_view url_utf8) noexcept;

// Copies & bounds-checks a QVX_TextResult into an owned OcrDocument (caller frees src via plugin free_*).
bool AdoptQvxTextResult(const QVX_TextResult& src, std::string_view engine_tag, OcrDocument& out);

// Remaps normalized [0,1] quads across D4 rotation (clockwise 90-deg steps) and horizontal flip.
void RemapDocumentForTransform(OcrDocument& doc, uint8_t rot_cw_steps, bool flip_h) noexcept;

// Joins selected tokens/lines (CJK tightly, Latin with spaces, '\n' on line/paragraph breaks).
std::string SmartJoinSelectedText(const OcrDocument& doc, const OcrSelection& sel);

// Selection helpers (single click, drag range, double-click word, triple-click paragraph, Ctrl+A).
OcrHitPoint HitTestLine(const OcrDocument& doc, float norm_x, float norm_y) noexcept;
OcrHitPoint HitTestToken(const OcrDocument& doc, float norm_x, float norm_y) noexcept;
OcrSelection SelectAll(const OcrDocument& doc) noexcept;
OcrSelection SelectRange(const OcrDocument& doc, const OcrHitPoint& a, const OcrHitPoint& b) noexcept;
OcrSelection SelectWordAt(const OcrDocument& doc, float norm_x, float norm_y) noexcept;
OcrSelection SelectParagraphAt(const OcrDocument& doc, float norm_x, float norm_y) noexcept;

} // namespace qv::core
