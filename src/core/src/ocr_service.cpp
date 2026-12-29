#include "qv_core/ocr_service.h"
#include <algorithm>
#include <cmath>
#include <limits>

namespace qv::core {

namespace {

constexpr uint32_t kMaxOcrLines = 20000u;
constexpr uint32_t kMaxOcrTokens = 200000u;
constexpr uint32_t kMaxOcrPoolBytes = 16u * 1024u * 1024u;
constexpr size_t   kMaxUrlLen = 4096u;

inline float Clamp01(float v) noexcept {
    if (!std::isfinite(v)) return 0.0f;
    return std::clamp(v, 0.0f, 1.0f);
}

inline bool RangeValid(uint32_t off, uint32_t len, uint32_t cap) noexcept {
    return off <= cap && len <= (cap - off);
}

inline char ToLowerAscii(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

inline bool IsAsciiSpace(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

std::string_view TrimAscii(std::string_view s) noexcept {
    while (!s.empty() && IsAsciiSpace(s.front())) s.remove_prefix(1u);
    while (!s.empty() && IsAsciiSpace(s.back())) s.remove_suffix(1u);
    return s;
}

bool IsValidHostChar(unsigned char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '.' || c == '-' ||
           c == ':' || c == '[' || c == ']';
}

void CopySanitizedQuad(const QVX_NormQuad& src, OcrQuad& dst) noexcept {
    for (int i = 0; i < 4; ++i) {
        dst.x[i] = Clamp01(src.x[i]);
        dst.y[i] = Clamp01(src.y[i]);
    }
    dst.RecomputeBounds();
}

void RemapPointD4(float& x, float& y, uint8_t rot_cw_steps, bool flip_h) noexcept {
    const uint8_t rot = rot_cw_steps & 3u;
    float nx = x;
    float ny = y;
    switch (rot) {
        case 1u: nx = 1.0f - y; ny = x; break;
        case 2u: nx = 1.0f - x; ny = 1.0f - y; break;
        case 3u: nx = y;        ny = 1.0f - x; break;
        default: break;
    }
    if (flip_h) nx = 1.0f - nx;
    x = Clamp01(nx);
    y = Clamp01(ny);
}

bool EndsWithCjk(std::string_view s) noexcept {
    if (s.size() < 3u) return false;
    const auto b0 = static_cast<unsigned char>(s[s.size() - 3u]);
    const auto b1 = static_cast<unsigned char>(s[s.size() - 2u]);
    const auto b2 = static_cast<unsigned char>(s[s.size() - 1u]);
    if (b0 < 0xE0u || b0 > 0xEFu || (b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) return false;
    const uint32_t cp = ((uint32_t(b0) & 0x0Fu) << 12u) | ((uint32_t(b1) & 0x3Fu) << 6u) | (uint32_t(b2) & 0x3Fu);
    return (cp >= 0x3000u && cp <= 0x9FFFu) || (cp >= 0xAC00u && cp <= 0xD7AFu) || (cp >= 0xFF00u && cp <= 0xFFEFu);
}

bool StartsWithCjk(std::string_view s) noexcept {
    if (s.size() < 3u) return false;
    const auto b0 = static_cast<unsigned char>(s[0]);
    const auto b1 = static_cast<unsigned char>(s[1]);
    const auto b2 = static_cast<unsigned char>(s[2]);
    if (b0 < 0xE0u || b0 > 0xEFu || (b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) return false;
    const uint32_t cp = ((uint32_t(b0) & 0x0Fu) << 12u) | ((uint32_t(b1) & 0x3Fu) << 6u) | (uint32_t(b2) & 0x3Fu);
    return (cp >= 0x3000u && cp <= 0x9FFFu) || (cp >= 0xAC00u && cp <= 0xD7AFu) || (cp >= 0xFF00u && cp <= 0xFFEFu);
}

int ComparePos(int32_t la, int32_t ta, int32_t lb, int32_t tb) noexcept {
    if (la != lb) return (la < lb) ? -1 : 1;
    if (ta != tb) return (ta < tb) ? -1 : 1;
    return 0;
}

} // namespace

void OcrQuad::RecomputeBounds() noexcept {
    min_x = std::min({x[0], x[1], x[2], x[3]});
    max_x = std::max({x[0], x[1], x[2], x[3]});
    min_y = std::min({y[0], y[1], y[2], y[3]});
    max_y = std::max({y[0], y[1], y[2], y[3]});
}

bool OcrQuad::ContainsPoint(float nx, float ny) const noexcept {
    return nx >= min_x && nx <= max_x && ny >= min_y && ny <= max_y;
}

std::string_view OcrDocument::LineText(size_t line_idx) const noexcept {
    if (line_idx >= lines.size()) return {};
    const auto& l = lines[line_idx];
    if (!RangeValid(l.utf8_offset, l.utf8_len, static_cast<uint32_t>(utf8_pool.size()))) return {};
    return std::string_view(utf8_pool.data() + l.utf8_offset, l.utf8_len);
}

std::string_view OcrDocument::TokenText(size_t token_idx) const noexcept {
    if (token_idx >= tokens.size()) return {};
    const auto& t = tokens[token_idx];
    if (!RangeValid(t.utf8_offset, t.utf8_len, static_cast<uint32_t>(utf8_pool.size()))) return {};
    return std::string_view(utf8_pool.data() + t.utf8_offset, t.utf8_len);
}

bool OcrSelection::IsTokenSelected(int32_t line_idx, int32_t token_idx) const noexcept {
    if (!active || line_idx < 0) return false;
    const int32_t c1 = ComparePos(line_idx, token_idx, start_line, start_token);
    const int32_t c2 = ComparePos(line_idx, token_idx, end_line, end_token);
    return c1 >= 0 && c2 <= 0;
}

bool OcrSelection::IsLineSelected(int32_t line_idx) const noexcept {
    return active && line_idx >= start_line && line_idx <= end_line;
}

bool IsSafeHttpUrl(std::string_view url_utf8) noexcept {
    if (url_utf8.empty() || url_utf8.size() > kMaxUrlLen) return false;
    for (unsigned char c : url_utf8) {
        if (c <= 0x20u || c == 0x7Fu || c == '"' || c == '\'' || c == '\\' || c == '<' || c == '>') {
            return false;
        }
    }
    size_t scheme_len = 0u;
    if (url_utf8.size() > 7u &&
        ToLowerAscii(url_utf8[0]) == 'h' && ToLowerAscii(url_utf8[1]) == 't' &&
        ToLowerAscii(url_utf8[2]) == 't' && ToLowerAscii(url_utf8[3]) == 'p' &&
        url_utf8[4] == ':' && url_utf8[5] == '/' && url_utf8[6] == '/') {
        scheme_len = 7u;
    } else if (url_utf8.size() > 8u &&
               ToLowerAscii(url_utf8[0]) == 'h' && ToLowerAscii(url_utf8[1]) == 't' &&
               ToLowerAscii(url_utf8[2]) == 't' && ToLowerAscii(url_utf8[3]) == 'p' &&
               ToLowerAscii(url_utf8[4]) == 's' && url_utf8[5] == ':' &&
               url_utf8[6] == '/' && url_utf8[7] == '/') {
        scheme_len = 8u;
    } else {
        return false;
    }

    const std::string_view rest = url_utf8.substr(scheme_len);
    const size_t auth_end = rest.find_first_of("/?#");
    const std::string_view authority = (auth_end == std::string_view::npos) ? rest : rest.substr(0u, auth_end);
    if (authority.empty()) return false;
    // Block userinfo '@' to prevent phishing host confusion (e.g. https://safe.com@evil.com).
    if (authority.find('@') != std::string_view::npos) return false;
    if (authority.front() == '.' || authority.front() == ':' || authority.back() == '.') return false;

    bool has_alnum = false;
    for (unsigned char c : authority) {
        if (!IsValidHostChar(c)) return false;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) has_alnum = true;
    }
    return has_alnum;
}

bool AdoptQvxTextResult(const QVX_TextResult& src, std::string_view engine_tag, OcrDocument& out) {
    out.Clear();
    if (src.struct_size < sizeof(QVX_TextResult)) return false;
    if (src.line_count > kMaxOcrLines || src.token_count > kMaxOcrTokens || src.utf8_pool_bytes > kMaxOcrPoolBytes) {
        return false;
    }
    if (src.line_count > 0u && !src.lines) return false;
    if (src.token_count > 0u && !src.tokens) return false;
    if (src.utf8_pool_bytes > 0u && !src.utf8_pool) return false;

    for (uint32_t i = 0u; i < src.line_count; ++i) {
        const auto& l = src.lines[i];
        if (!RangeValid(l.utf8_offset, l.utf8_len, src.utf8_pool_bytes)) return false;
        if (!RangeValid(l.token_start, l.token_count, src.token_count)) return false;
    }
    for (uint32_t i = 0u; i < src.token_count; ++i) {
        const auto& t = src.tokens[i];
        if (!RangeValid(t.utf8_offset, t.utf8_len, src.utf8_pool_bytes)) return false;
    }

    out.text_angle_deg = std::isfinite(src.text_angle_deg) ? src.text_angle_deg : 0.0f;
    out.engine_tag.assign(engine_tag);
    if (src.utf8_pool_bytes > 0u) {
        out.utf8_pool.assign(src.utf8_pool, src.utf8_pool_bytes);
    }

    out.lines.reserve(src.line_count);
    for (uint32_t i = 0u; i < src.line_count; ++i) {
        const auto& sl = src.lines[i];
        OcrLine dl{};
        CopySanitizedQuad(sl.quad, dl.quad);
        dl.utf8_offset = sl.utf8_offset;
        dl.utf8_len = sl.utf8_len;
        dl.token_start = sl.token_start;
        dl.token_count = sl.token_count;
        dl.confidence = std::isfinite(sl.confidence) ? std::clamp(sl.confidence, 0.0f, 1.0f) : 0.0f;
        dl.flags = sl.flags;
        const std::string_view txt = TrimAscii(out.LineText(i));
        if (IsSafeHttpUrl(txt)) dl.flags |= QVX_TEXT_FLAG_URL;
        out.lines.push_back(dl);
    }

    out.tokens.reserve(src.token_count);
    for (uint32_t i = 0u; i < src.token_count; ++i) {
        const auto& st = src.tokens[i];
        OcrToken dt{};
        CopySanitizedQuad(st.quad, dt.quad);
        dt.utf8_offset = st.utf8_offset;
        dt.utf8_len = st.utf8_len;
        dt.confidence = std::isfinite(st.confidence) ? std::clamp(st.confidence, 0.0f, 1.0f) : 0.0f;
        dt.space_after = (st.space_after != 0u) ? 1u : 0u;
        out.tokens.push_back(dt);
    }
    return true;
}

void RemapDocumentForTransform(OcrDocument& doc, uint8_t rot_cw_steps, bool flip_h) noexcept {
    if ((rot_cw_steps & 3u) == 0u && !flip_h) return;
    auto remap_q = [&](OcrQuad& q) noexcept {
        for (int i = 0; i < 4; ++i) RemapPointD4(q.x[i], q.y[i], rot_cw_steps, flip_h);
        q.RecomputeBounds();
    };
    for (auto& l : doc.lines) remap_q(l.quad);
    for (auto& t : doc.tokens) remap_q(t.quad);
}

std::string SmartJoinSelectedText(const OcrDocument& doc, const OcrSelection& sel) {
    if (!sel.active || doc.Empty()) return {};
    std::string out;
    const int32_t l_begin = std::max<int32_t>(0, sel.start_line);
    const int32_t l_end = std::min<int32_t>(static_cast<int32_t>(doc.lines.size()) - 1, sel.end_line);
    for (int32_t li = l_begin; li <= l_end; ++li) {
        const auto& line = doc.lines[static_cast<size_t>(li)];
        std::string line_str;
        if (line.token_count == 0u) {
            line_str.assign(doc.LineText(static_cast<size_t>(li)));
        } else {
            const int32_t t_end = static_cast<int32_t>(line.token_count) - 1;
            const int32_t a = (li == sel.start_line && sel.start_token >= 0) ? sel.start_token : 0;
            const int32_t b = (li == sel.end_line && sel.end_token >= 0) ? std::min(sel.end_token, t_end) : t_end;
            for (int32_t ti = a; ti <= b; ++ti) {
                const std::string_view ttxt = doc.TokenText(static_cast<size_t>(line.token_start + static_cast<uint32_t>(ti)));
                if (ttxt.empty()) continue;
                if (!line_str.empty()) {
                    const auto& prev = doc.tokens[static_cast<size_t>(line.token_start + static_cast<uint32_t>(ti - 1))];
                    if (prev.space_after != 0u && !(EndsWithCjk(line_str) && StartsWithCjk(ttxt))) {
                        line_str.push_back(' ');
                    }
                }
                line_str.append(ttxt);
            }
        }
        if (line_str.empty()) continue;
        if (!out.empty()) out.push_back('\n');
        out.append(line_str);
    }
    return out;
}

OcrHitPoint HitTestLine(const OcrDocument& doc, float norm_x, float norm_y) noexcept {
    OcrHitPoint hit{};
    for (size_t i = 0u; i < doc.lines.size(); ++i) {
        if (doc.lines[i].quad.ContainsPoint(norm_x, norm_y)) {
            hit.line_idx = static_cast<int32_t>(i);
            return hit;
        }
    }
    return hit;
}

OcrHitPoint HitTestToken(const OcrDocument& doc, float norm_x, float norm_y) noexcept {
    OcrHitPoint hit{};
    for (size_t li = 0u; li < doc.lines.size(); ++li) {
        const auto& line = doc.lines[li];
        if (!line.quad.ContainsPoint(norm_x, norm_y)) continue;
        hit.line_idx = static_cast<int32_t>(li);
        for (uint32_t ti = 0u; ti < line.token_count; ++ti) {
            if (doc.tokens[static_cast<size_t>(line.token_start + ti)].quad.ContainsPoint(norm_x, norm_y)) {
                hit.token_idx = static_cast<int32_t>(ti);
                break;
            }
        }
        return hit;
    }
    return hit;
}

OcrSelection SelectAll(const OcrDocument& doc) noexcept {
    OcrSelection s{};
    if (doc.Empty()) return s;
    s.active = true;
    s.start_line = 0;
    s.start_token = 0;
    s.end_line = static_cast<int32_t>(doc.lines.size()) - 1;
    const auto& last = doc.lines.back();
    s.end_token = (last.token_count > 0u) ? static_cast<int32_t>(last.token_count - 1u) : -1;
    return s;
}

OcrSelection SelectRange(const OcrDocument& doc, const OcrHitPoint& a, const OcrHitPoint& b) noexcept {
    OcrSelection s{};
    if (!a.Valid() || !b.Valid() || doc.Empty()) return s;
    OcrHitPoint lo = a, hi = b;
    if (ComparePos(lo.line_idx, lo.token_idx, hi.line_idx, hi.token_idx) > 0) std::swap(lo, hi);
    s.active = true;
    s.start_line = lo.line_idx;
    s.start_token = (lo.token_idx >= 0) ? lo.token_idx : 0;
    s.end_line = hi.line_idx;
    const auto& el = doc.lines[static_cast<size_t>(hi.line_idx)];
    s.end_token = (hi.token_idx >= 0) ? hi.token_idx : (el.token_count > 0u ? static_cast<int32_t>(el.token_count - 1u) : -1);
    return s;
}

OcrSelection SelectWordAt(const OcrDocument& doc, float norm_x, float norm_y) noexcept {
    const auto h = HitTestToken(doc, norm_x, norm_y);
    if (!h.Valid()) return {};
    if (h.token_idx >= 0) return SelectRange(doc, h, h);
    OcrSelection s{};
    s.active = true;
    s.start_line = h.line_idx;
    s.start_token = 0;
    s.end_line = h.line_idx;
    const auto& l = doc.lines[static_cast<size_t>(h.line_idx)];
    s.end_token = (l.token_count > 0u) ? static_cast<int32_t>(l.token_count - 1u) : -1;
    return s;
}

OcrSelection SelectParagraphAt(const OcrDocument& doc, float norm_x, float norm_y) noexcept {
    const auto h = HitTestLine(doc, norm_x, norm_y);
    if (!h.Valid()) return {};
    int32_t p_start = h.line_idx;
    while (p_start > 0 && (doc.lines[static_cast<size_t>(p_start - 1)].flags & QVX_TEXT_FLAG_PARA_END) == 0u) {
        --p_start;
    }
    int32_t p_end = h.line_idx;
    const int32_t last_idx = static_cast<int32_t>(doc.lines.size()) - 1;
    while (p_end < last_idx && (doc.lines[static_cast<size_t>(p_end)].flags & QVX_TEXT_FLAG_PARA_END) == 0u) {
        ++p_end;
    }
    const auto& el = doc.lines[static_cast<size_t>(p_end)];
    return OcrSelection{true, p_start, 0, p_end, el.token_count > 0u ? static_cast<int32_t>(el.token_count - 1u) : -1};
}

} // namespace qv::core
