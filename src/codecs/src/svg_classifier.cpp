#include "qv_codecs/svg_classifier.h"
#include <zlib.h>
#include <algorithm>
#include <cstring>

namespace qv::codecs {

namespace {

constexpr unsigned char AsciiLower(unsigned char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + 32) : c;
}

constexpr bool IsAsciiWs(unsigned char c) noexcept {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

constexpr bool IsTagDelim(unsigned char c) noexcept {
    return IsAsciiWs(c) || c == '>' || c == '/';
}

constexpr bool IsIdentChar(unsigned char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-';
}

bool EqualsI(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (AsciiLower(static_cast<unsigned char>(a[i])) !=
            AsciiLower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

bool StartsWithI(std::string_view hay, size_t pos, std::string_view lower_prefix) noexcept {
    if (pos + lower_prefix.size() > hay.size()) return false;
    for (size_t j = 0; j < lower_prefix.size(); ++j) {
        if (AsciiLower(static_cast<unsigned char>(hay[pos + j])) !=
            static_cast<unsigned char>(lower_prefix[j])) {
            return false;
        }
    }
    return true;
}

std::string_view TrimWs(std::string_view sv) noexcept {
    size_t s = 0;
    size_t e = sv.size();
    while (s < e && IsAsciiWs(static_cast<unsigned char>(sv[s]))) ++s;
    while (e > s && IsAsciiWs(static_cast<unsigned char>(sv[e - 1]))) --e;
    return sv.substr(s, e - s);
}

size_t FindCloseTagByLocalNameI(std::string_view hay, size_t from,
                                std::string_view lower_local) noexcept {
    const size_t n = hay.size();
    size_t pos = from;
    while (pos + 2 < n) {
        const size_t lt = hay.find("</", pos);
        if (lt == std::string_view::npos) return std::string_view::npos;
        size_t cur = lt + 2;
        while (cur < n && IsAsciiWs(static_cast<unsigned char>(hay[cur]))) ++cur;
        const size_t ns = cur;
        while (cur < n && !IsAsciiWs(static_cast<unsigned char>(hay[cur])) &&
               hay[cur] != '>' && hay[cur] != '/') {
            ++cur;
        }
        const std::string_view name = hay.substr(ns, cur - ns);
        const size_t colon = name.rfind(':');
        const std::string_view local =
            (colon != std::string_view::npos) ? name.substr(colon + 1) : name;
        if (EqualsI(local, lower_local) &&
            (cur == n || hay[cur] == '>' || IsAsciiWs(static_cast<unsigned char>(hay[cur])))) {
            return lt;
        }
        pos = lt + 2;
    }
    return std::string_view::npos;
}

// Scans CSS (inside <style> or inline style="...") for animations and filter/backdrop-filter.
void ScanCssSlice(std::string_view css, SvgFeatureProfile& prof) noexcept {
    const size_t n = css.size();
    for (size_t i = 0; i < n;) {
        const unsigned char c = static_cast<unsigned char>(css[i]);
        if (c == '/' && i + 1 < n && css[i + 1] == '*') {
            const size_t end = css.find("*/", i + 2);
            if (end == std::string_view::npos) return;
            i = end + 2;
            continue;
        }
        if (c == '\'' || c == '"') {
            const char q = css[i++];
            while (i < n) {
                if (css[i] == '\\' && i + 1 < n) {
                    i += 2;
                    continue;
                }
                if (css[i++] == q) break;
            }
            continue;
        }

        const unsigned char lower = AsciiLower(c);
        const bool at_boundary = (i == 0) || !IsIdentChar(static_cast<unsigned char>(css[i - 1]));

        if (lower == '@' && StartsWithI(css, i, "@keyframes")) {
            const size_t after = i + 10;
            if (after >= n || !IsIdentChar(static_cast<unsigned char>(css[after]))) {
                prof.has_anim_or_script = true;
            }
        } else if (at_boundary && lower == 'a') {
            size_t mlen = 0;
            if (StartsWithI(css, i, "animation-name")) mlen = 14;
            else if (StartsWithI(css, i, "animation")) mlen = 9;
            if (mlen > 0) {
                size_t cur = i + mlen;
                while (cur < n && IsAsciiWs(static_cast<unsigned char>(css[cur]))) ++cur;
                if (cur < n && css[cur] == ':') {
                    prof.has_anim_or_script = true;
                }
            }
        } else if (at_boundary && (lower == 'f' || lower == 'b')) {
            size_t mlen = 0;
            if (lower == 'f' && StartsWithI(css, i, "filter")) mlen = 6;
            else if (lower == 'b' && StartsWithI(css, i, "backdrop-filter")) mlen = 15;
            if (mlen > 0) {
                size_t cur = i + mlen;
                while (cur < n && IsAsciiWs(static_cast<unsigned char>(css[cur]))) ++cur;
                if (cur < n && css[cur] == ':') {
                    ++cur;
                    while (cur < n && IsAsciiWs(static_cast<unsigned char>(css[cur]))) ++cur;
                    size_t val_end = cur;
                    while (val_end < n && css[val_end] != ';' && css[val_end] != '}') ++val_end;
                    const std::string_view val = TrimWs(css.substr(cur, val_end - cur));
                    if (!val.empty() && !EqualsI(val, "none")) {
                        prof.has_filters = true;
                        ++prof.heavy_filter_count;
                    }
                    i = val_end;
                    continue;
                }
            }
        }
        ++i;
    }
}

} // namespace

SvgFeatureProfile ClassifySvgFeatures(std::string_view svg) noexcept {
    SvgFeatureProfile prof{};
    const size_t n = svg.size();
    size_t i = 0;

    while (i < n) {
        const size_t lt = svg.find('<', i);
        if (lt == std::string_view::npos) break;
        i = lt;
        if (i + 1 >= n) break;

        // 1. XML comment <!-- ... -->
        if (StartsWithI(svg, i, "<!--")) {
            const size_t end = svg.find("-->", i + 4);
            if (end == std::string_view::npos) break;
            i = end + 3;
            continue;
        }
        // 2. CDATA outside <style>
        if (StartsWithI(svg, i, "<![cdata[")) {
            const size_t end = svg.find("]]>", i + 9);
            if (end == std::string_view::npos) break;
            i = end + 3;
            continue;
        }
        // 3. Declarations <!...> and PIs <?...?>
        if (svg[i + 1] == '!' || svg[i + 1] == '?') {
            size_t cur = i + 2;
            char quote = 0;
            while (cur < n) {
                const char ch = svg[cur++];
                if (quote) {
                    if (ch == quote) quote = 0;
                } else {
                    if (ch == '\'' || ch == '"') quote = ch;
                    else if (ch == '>') break;
                }
            }
            i = cur;
            continue;
        }
        // 4. Closing tag </...>
        if (svg[i + 1] == '/') {
            const size_t gt = svg.find('>', i + 2);
            if (gt == std::string_view::npos) break;
            i = gt + 1;
            continue;
        }

        // 5. Opening tag <tagName ...>
        size_t name_start = i + 1;
        while (name_start < n && IsAsciiWs(static_cast<unsigned char>(svg[name_start]))) ++name_start;
        size_t name_end = name_start;
        while (name_end < n && !IsTagDelim(static_cast<unsigned char>(svg[name_end]))) ++name_end;
        const std::string_view tag_name = svg.substr(name_start, name_end - name_start);

        const size_t colon = tag_name.rfind(':');
        const std::string_view local =
            (colon != std::string_view::npos) ? tag_name.substr(colon + 1) : tag_name;

        if (EqualsI(local, "filter")) {
            prof.has_filters = true;
            ++prof.heavy_filter_count;
        } else if (EqualsI(local, "text") || EqualsI(local, "tspan") || EqualsI(local, "textpath")) {
            prof.has_text = true;
        } else if (EqualsI(local, "foreignobject")) {
            prof.has_foreign_object = true;
        } else if (EqualsI(local, "script") || EqualsI(local, "set") || StartsWithI(local, 0, "animate")) {
            prof.has_anim_or_script = true;
        } else if (EqualsI(local, "mask") || EqualsI(local, "pattern")) {
            prof.has_mask_or_pattern = true;
        }

        const bool is_style_tag = EqualsI(local, "style");

        // Parse attributes respecting quoted strings.
        size_t cur = name_end;
        bool self_closing = false;
        bool found_gt = false;
        while (cur < n) {
            while (cur < n && IsAsciiWs(static_cast<unsigned char>(svg[cur]))) ++cur;
            if (cur >= n) break;
            if (svg[cur] == '>') {
                self_closing = (cur > name_start && svg[cur - 1] == '/');
                ++cur;
                found_gt = true;
                break;
            }
            if (svg[cur] == '/') {
                self_closing = true;
                ++cur;
                if (cur < n && svg[cur] == '>') {
                    ++cur;
                    found_gt = true;
                    break;
                }
                continue;
            }

            const size_t attr_start = cur;
            while (cur < n && !IsAsciiWs(static_cast<unsigned char>(svg[cur])) &&
                   svg[cur] != '=' && svg[cur] != '>' && svg[cur] != '/') {
                ++cur;
            }
            const std::string_view attr_name = svg.substr(attr_start, cur - attr_start);
            if (attr_name.empty()) {
                ++cur;
                continue;
            }

            while (cur < n && IsAsciiWs(static_cast<unsigned char>(svg[cur]))) ++cur;
            if (cur >= n || svg[cur] != '=') continue;
            ++cur;
            while (cur < n && IsAsciiWs(static_cast<unsigned char>(svg[cur]))) ++cur;
            if (cur >= n) break;

            std::string_view attr_val;
            const char q = svg[cur];
            if (q == '"' || q == '\'') {
                const size_t vs = ++cur;
                const size_t ve = svg.find(q, vs);
                if (ve == std::string_view::npos) {
                    cur = n;
                    break;
                }
                attr_val = svg.substr(vs, ve - vs);
                cur = ve + 1;
            } else {
                const size_t vs = cur;
                while (cur < n && !IsAsciiWs(static_cast<unsigned char>(svg[cur])) &&
                       svg[cur] != '>' && svg[cur] != '/') {
                    ++cur;
                }
                attr_val = svg.substr(vs, cur - vs);
            }

            if (EqualsI(attr_name, "begin") || EqualsI(attr_name, "repeatcount") ||
                EqualsI(attr_name, "repeatdur")) {
                prof.has_anim_or_script = true;
            } else if (EqualsI(attr_name, "filter")) {
                const std::string_view trimmed = TrimWs(attr_val);
                if (!trimmed.empty() && !EqualsI(trimmed, "none")) {
                    prof.has_filters = true;
                    ++prof.heavy_filter_count;
                }
            } else if (EqualsI(attr_name, "style")) {
                ScanCssSlice(attr_val, prof);
            }
        }

        if (!found_gt) break;

        if (is_style_tag && !self_closing) {
            const size_t close_style = FindCloseTagByLocalNameI(svg, cur, "style");
            const size_t style_end = (close_style != std::string_view::npos) ? close_style : n;
            ScanCssSlice(svg.substr(cur, style_end - cur), prof);
            if (close_style == std::string_view::npos) break;
            const size_t close_gt = svg.find('>', close_style);
            if (close_gt == std::string_view::npos) break;
            i = close_gt + 1;
            continue;
        }

        i = cur;
    }

    prof.needs_webview = prof.has_filters || prof.has_text ||
                         prof.has_anim_or_script || prof.has_foreign_object;
    return prof;
}

bool IsGzipStream(std::span<const uint8_t> bytes) noexcept {
    return bytes.size() >= 2u && bytes[0] == 0x1Fu && bytes[1] == 0x8Bu;
}

std::expected<void, DecodeError> InflateGzipWithLimit(
    std::span<const uint8_t> gz_bytes,
    std::vector<uint8_t>& out_bytes,
    size_t max_bytes) {
    out_bytes.clear();
    if (!IsGzipStream(gz_bytes)) {
        return std::unexpected(DecodeError::CorruptData);
    }

    z_stream zs{};
    if (inflateInit2(&zs, 15 + 16) != Z_OK) {
        return std::unexpected(DecodeError::OutOfMemory);
    }

    size_t in_offset = 0;
    uint8_t chunk[65536];
    int rc = Z_OK;

    while (rc != Z_STREAM_END) {
        if (zs.avail_in == 0 && in_offset < gz_bytes.size()) {
            const size_t feed = std::min<size_t>(gz_bytes.size() - in_offset, 1u << 20);
            zs.next_in = const_cast<Bytef*>(gz_bytes.data() + in_offset);
            zs.avail_in = static_cast<uInt>(feed);
            in_offset += feed;
        }

        zs.next_out = chunk;
        zs.avail_out = static_cast<uInt>(sizeof(chunk));
        rc = inflate(&zs, Z_NO_FLUSH);
        if (rc != Z_OK && rc != Z_STREAM_END) {
            inflateEnd(&zs);
            out_bytes.clear();
            return std::unexpected(DecodeError::CorruptData);
        }

        const size_t produced = sizeof(chunk) - static_cast<size_t>(zs.avail_out);
        if (produced > 0) {
            if (out_bytes.size() + produced > max_bytes) {
                inflateEnd(&zs);
                out_bytes.clear();
                return std::unexpected(DecodeError::BudgetExceeded);
            }
            out_bytes.insert(out_bytes.end(), chunk, chunk + produced);
        } else if (zs.avail_in == 0 && in_offset >= gz_bytes.size() && rc != Z_STREAM_END) {
            inflateEnd(&zs);
            out_bytes.clear();
            return std::unexpected(DecodeError::CorruptData);
        }
    }

    inflateEnd(&zs);
    return {};
}

} // namespace qv::codecs
