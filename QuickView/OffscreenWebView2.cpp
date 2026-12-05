/*
 * QuickView - SVG WebSurface detection
 * Copyright (C) 2026-Present QuickView Contributors
 */

#include "pch.h"
#include "OffscreenWebView2.h"

#include <cmath>
#include <cstdlib>

namespace QuickView {

namespace {

constexpr unsigned char AsciiLower(unsigned char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + 32) : c;
}

constexpr bool IsAsciiWS(unsigned char c) noexcept {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

constexpr bool IsTagDelimiter(unsigned char c) noexcept {
    return IsAsciiWS(c) || c == '>' || c == '/';
}

std::string_view TrimWS(std::string_view sv) noexcept {
    size_t s = 0;
    size_t e = sv.size();
    while (s < e && IsAsciiWS(static_cast<unsigned char>(sv[s]))) ++s;
    while (e > s && IsAsciiWS(static_cast<unsigned char>(sv[e - 1]))) --e;
    return sv.substr(s, e - s);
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

// Prefix must be lowercase ASCII.
bool StartsWithI(std::string_view hay, size_t pos, std::string_view lowerPrefix) noexcept {
    if (pos + lowerPrefix.size() > hay.size()) return false;
    for (size_t j = 0; j < lowerPrefix.size(); ++j) {
        if (AsciiLower(static_cast<unsigned char>(hay[pos + j])) !=
            static_cast<unsigned char>(lowerPrefix[j])) {
            return false;
        }
    }
    return true;
}

// Match "<tagname" followed by a tag delimiter (whitespace, '>', '/').
// lowerTagWithLt must be lowercase ASCII (e.g., "<pattern").
bool MatchTagI(std::string_view hay, size_t pos, std::string_view lowerTagWithLt) noexcept {
    const size_t end = pos + lowerTagWithLt.size();
    if (end >= hay.size()) return false;
    if (!StartsWithI(hay, pos, lowerTagWithLt)) return false;
    return IsTagDelimiter(static_cast<unsigned char>(hay[end]));
}

size_t FindI(std::string_view hay, size_t from, std::string_view lowerNeedle) noexcept {
    if (lowerNeedle.empty() || from + lowerNeedle.size() > hay.size()) {
        return std::string_view::npos;
    }
    for (size_t i = from; i + lowerNeedle.size() <= hay.size(); ++i) {
        if (StartsWithI(hay, i, lowerNeedle)) return i;
    }
    return std::string_view::npos;
}

size_t FindTagI(std::string_view hay, size_t from, std::string_view lowerTagWithLt) noexcept {
    for (size_t i = from; i + lowerTagWithLt.size() < hay.size(); ++i) {
        if (hay[i] == '<' && MatchTagI(hay, i, lowerTagWithLt)) return i;
    }
    return std::string_view::npos;
}

// Extracts attribute value from inside an element's attribute slice (e.g. " x=\"0\" width=\"10\"").
// lowerAttrName must be lowercase ASCII. Skips quoted values via find(quote) to avoid rescanning large payloads.
std::optional<std::string_view> ExtractAttrValI(std::string_view attrs,
                                                std::string_view lowerAttrName) noexcept {
    const size_t n = attrs.size();
    size_t cur = 0;
    while (cur < n) {
        while (cur < n && IsAsciiWS(static_cast<unsigned char>(attrs[cur]))) ++cur;
        if (cur >= n || attrs[cur] == '/' || attrs[cur] == '>') break;

        const size_t nameStart = cur;
        while (cur < n && !IsAsciiWS(static_cast<unsigned char>(attrs[cur])) &&
               attrs[cur] != '=' && attrs[cur] != '/' && attrs[cur] != '>') {
            ++cur;
        }
        const std::string_view name = attrs.substr(nameStart, cur - nameStart);
        if (name.empty()) {
            ++cur;
            continue;
        }

        while (cur < n && IsAsciiWS(static_cast<unsigned char>(attrs[cur]))) ++cur;
        if (cur >= n || attrs[cur] != '=') {
            continue;
        }
        ++cur;
        while (cur < n && IsAsciiWS(static_cast<unsigned char>(attrs[cur]))) ++cur;
        if (cur >= n) return std::nullopt;

        const char q = attrs[cur];
        if (q == '"' || q == '\'') {
            const size_t valStart = cur + 1;
            const size_t valEnd = attrs.find(q, valStart);
            if (valEnd == std::string_view::npos) return std::nullopt;
            if (EqualsI(name, lowerAttrName)) {
                return attrs.substr(valStart, valEnd - valStart);
            }
            cur = valEnd + 1;
        } else {
            const size_t valStart = cur;
            while (cur < n && !IsAsciiWS(static_cast<unsigned char>(attrs[cur])) &&
                   attrs[cur] != '/' && attrs[cur] != '>') {
                ++cur;
            }
            if (EqualsI(name, lowerAttrName)) {
                return attrs.substr(valStart, cur - valStart);
            }
        }
    }
    return std::nullopt;
}

// Finds the exact byte offset of an attribute name (followed by '=') respecting lexical boundaries and quoted values.
size_t FindAttrNamePosI(std::string_view attrs, std::string_view lowerAttrName) noexcept {
    const size_t n = attrs.size();
    size_t cur = 0;
    while (cur < n) {
        while (cur < n && IsAsciiWS(static_cast<unsigned char>(attrs[cur]))) ++cur;
        if (cur >= n || attrs[cur] == '/' || attrs[cur] == '>') break;

        const size_t nameStart = cur;
        while (cur < n && !IsAsciiWS(static_cast<unsigned char>(attrs[cur])) &&
               attrs[cur] != '=' && attrs[cur] != '/' && attrs[cur] != '>') {
            ++cur;
        }
        const std::string_view name = attrs.substr(nameStart, cur - nameStart);
        if (name.empty()) {
            ++cur;
            continue;
        }

        while (cur < n && IsAsciiWS(static_cast<unsigned char>(attrs[cur]))) ++cur;
        if (cur >= n || attrs[cur] != '=') {
            continue;
        }
        if (EqualsI(name, lowerAttrName)) {
            return nameStart;
        }
        ++cur;
        while (cur < n && IsAsciiWS(static_cast<unsigned char>(attrs[cur]))) ++cur;
        if (cur >= n) break;

        const char q = attrs[cur];
        if (q == '"' || q == '\'') {
            const size_t valEnd = attrs.find(q, cur + 1);
            if (valEnd == std::string_view::npos) break;
            cur = valEnd + 1;
        } else {
            while (cur < n && !IsAsciiWS(static_cast<unsigned char>(attrs[cur])) &&
                   attrs[cur] != '/' && attrs[cur] != '>') {
                ++cur;
            }
        }
    }
    return std::string_view::npos;
}

size_t FindCloseTagByLocalNameI(std::string_view hay, size_t from,
                                std::string_view lowerLocalName) noexcept {
    const size_t n = hay.size();
    size_t pos = from;
    while (pos + 2 < n) {
        const size_t lt = hay.find("</", pos);
        if (lt == std::string_view::npos) return std::string_view::npos;
        size_t cur = lt + 2;
        while (cur < n && IsAsciiWS(static_cast<unsigned char>(hay[cur]))) ++cur;
        const size_t nameStart = cur;
        while (cur < n && !IsAsciiWS(static_cast<unsigned char>(hay[cur])) &&
               hay[cur] != '>' && hay[cur] != '/') {
            ++cur;
        }
        const std::string_view name = hay.substr(nameStart, cur - nameStart);
        const size_t colon = name.rfind(':');
        const std::string_view local =
            (colon != std::string_view::npos) ? name.substr(colon + 1) : name;
        if (EqualsI(local, lowerLocalName) &&
            (cur == n || hay[cur] == '>' || IsAsciiWS(static_cast<unsigned char>(hay[cur])))) {
            return lt;
        }
        pos = lt + 2;
    }
    return std::string_view::npos;
}

// Parses optional numeric attribute (allows optional "px" suffix). Returns false if present but invalid.
bool TryParseOptionalPxAttr(std::string_view attrs, std::string_view lowerAttrName,
                            double defaultVal, double& outVal, bool& outPresent) noexcept {
    auto valOpt = ExtractAttrValI(attrs, lowerAttrName);
    if (!valOpt.has_value()) {
        outVal = defaultVal;
        outPresent = false;
        return true;
    }
    outPresent = true;
    std::string_view sv = TrimWS(*valOpt);
    if (sv.empty() || sv.size() >= 64) return false;
    char buf[64];
    for (size_t i = 0; i < sv.size(); ++i) buf[i] = sv[i];
    buf[sv.size()] = '\0';
    char* endPtr = nullptr;
    const double parsed = std::strtod(buf, &endPtr);
    if (endPtr == buf || !std::isfinite(parsed)) return false;
    std::string_view rem = TrimWS(std::string_view(endPtr));
    if (!rem.empty() && !EqualsI(rem, "px")) return false;
    outVal = parsed;
    return true;
}

constexpr bool IsIdentChar(unsigned char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-';
}

// Scans a CSS snippet (from <style> body or inline style="...") for animation rules,
// ignoring /* ... */ comments and quoted string literals.
bool HasCssAnimationInSlice(std::string_view css) noexcept {
    const size_t n = css.size();
    for (size_t i = 0; i < n;) {
        const unsigned char c = static_cast<unsigned char>(css[i]);
        // Skip CSS /* ... */ comments
        if (c == '/' && i + 1 < n && css[i + 1] == '*') {
            const size_t end = css.find("*/", i + 2);
            if (end == std::string_view::npos) return false;
            i = end + 2;
            continue;
        }
        // Skip quoted strings ('...' or "...")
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
        if (lower == '@') {
            if (StartsWithI(css, i, "@keyframes")) {
                const size_t after = i + 10;
                if (after >= n || !IsIdentChar(static_cast<unsigned char>(css[after]))) {
                    return true;
                }
            }
        } else if (lower == 'a') {
            const bool atBoundary = (i == 0) || !IsIdentChar(static_cast<unsigned char>(css[i - 1]));
            if (atBoundary) {
                size_t matchLen = 0;
                if (StartsWithI(css, i, "animation-name")) {
                    matchLen = 14;
                } else if (StartsWithI(css, i, "animation")) {
                    matchLen = 9;
                }
                if (matchLen > 0) {
                    size_t cur = i + matchLen;
                    while (cur < n && IsAsciiWS(static_cast<unsigned char>(css[cur]))) ++cur;
                    if (cur < n && css[cur] == ':') {
                        return true;
                    }
                }
            }
        }
        ++i;
    }
    return false;
}

// Single-pass, zero-allocation XML-aware scanner.
// Skips XML comments, processing instructions, CDATA in regular text, and text node content
// so literal substrings inside <desc>/<title>/comments never trigger false positives.
bool ScanSvgFeatures(std::string_view svg, bool includePattern, bool breakingOnly) noexcept {
    const size_t n = svg.size();
    size_t i = 0;

    while (i < n) {
        const size_t lt = svg.find('<', i);
        if (lt == std::string_view::npos) break;
        i = lt;

        if (i + 1 >= n) break;

        // 1. XML comments <!-- ... -->
        if (StartsWithI(svg, i, "<!--")) {
            const size_t end = svg.find("-->", i + 4);
            if (end == std::string_view::npos) break;
            i = end + 3;
            continue;
        }

        // 2. CDATA outside <style> (ordinary text content)
        if (StartsWithI(svg, i, "<![cdata[")) {
            const size_t end = svg.find("]]>", i + 9);
            if (end == std::string_view::npos) break;
            i = end + 3;
            continue;
        }

        // 3. Declarations <!...> and processing instructions <?...?>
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
        size_t nameStart = i + 1;
        while (nameStart < n && IsAsciiWS(static_cast<unsigned char>(svg[nameStart]))) ++nameStart;
        size_t nameEnd = nameStart;
        while (nameEnd < n && !IsTagDelimiter(static_cast<unsigned char>(svg[nameEnd]))) ++nameEnd;
        const std::string_view tagName = svg.substr(nameStart, nameEnd - nameStart);

        // Strip optional namespace prefix (e.g. "svg:text" -> "text")
        const size_t colon = tagName.rfind(':');
        const std::string_view localTag =
            (colon != std::string_view::npos) ? tagName.substr(colon + 1) : tagName;

        if (breakingOnly) {
            if (EqualsI(localTag, "mask") ||
                EqualsI(localTag, "filter") ||
                EqualsI(localTag, "pattern")) {
                return true;
            }
        } else {
            if (EqualsI(localTag, "foreignobject") ||
                EqualsI(localTag, "filter") ||
                EqualsI(localTag, "mask") ||
                (includePattern && EqualsI(localTag, "pattern")) ||
                EqualsI(localTag, "set") ||
                EqualsI(localTag, "script") ||
                EqualsI(localTag, "text") ||
                EqualsI(localTag, "tspan") ||
                EqualsI(localTag, "textpath") ||
                StartsWithI(localTag, 0, "animate")) {
                return true;
            }
        }

        const bool isStyleTag = EqualsI(localTag, "style");

        // Parse attributes up to closing '>' while respecting quoted values
        size_t cur = nameEnd;
        bool selfClosing = false;
        bool foundTagEnd = false;
        while (cur < n) {
            while (cur < n && IsAsciiWS(static_cast<unsigned char>(svg[cur]))) ++cur;
            if (cur >= n) break;
            if (svg[cur] == '>') {
                selfClosing = (cur > nameStart && svg[cur - 1] == '/');
                ++cur;
                foundTagEnd = true;
                break;
            }
            if (svg[cur] == '/') {
                selfClosing = true;
                ++cur;
                if (cur < n && svg[cur] == '>') {
                    ++cur;
                    foundTagEnd = true;
                    break;
                }
                continue;
            }

            const size_t attrStart = cur;
            while (cur < n && !IsAsciiWS(static_cast<unsigned char>(svg[cur])) &&
                   svg[cur] != '=' && svg[cur] != '>' && svg[cur] != '/') {
                ++cur;
            }
            const std::string_view attrName = svg.substr(attrStart, cur - attrStart);
            if (attrName.empty()) {
                ++cur;
                continue;
            }

            while (cur < n && IsAsciiWS(static_cast<unsigned char>(svg[cur]))) ++cur;
            if (cur >= n || svg[cur] != '=') {
                continue;
            }
            ++cur; // skip '='
            while (cur < n && IsAsciiWS(static_cast<unsigned char>(svg[cur]))) ++cur;
            if (cur >= n) break;

            std::string_view attrVal;
            const char q = svg[cur];
            if (q == '"' || q == '\'') {
                const size_t valStart = ++cur;
                const size_t valEnd = svg.find(q, valStart);
                if (valEnd == std::string_view::npos) {
                    cur = n;
                    break;
                }
                attrVal = svg.substr(valStart, valEnd - valStart);
                cur = valEnd + 1;
            } else {
                const size_t valStart = cur;
                while (cur < n && !IsAsciiWS(static_cast<unsigned char>(svg[cur])) &&
                       svg[cur] != '>' && svg[cur] != '/') {
                    ++cur;
                }
                attrVal = svg.substr(valStart, cur - valStart);
            }

            if (!breakingOnly) {
                if (EqualsI(attrName, "begin") ||
                    EqualsI(attrName, "repeatcount") ||
                    EqualsI(attrName, "repeatdur")) {
                    return true;
                }
                if (EqualsI(attrName, "style") && HasCssAnimationInSlice(attrVal)) {
                    return true;
                }
            }
        }

        if (!foundTagEnd) break;

        if (isStyleTag && !selfClosing) {
            const size_t closeStyle = FindCloseTagByLocalNameI(svg, cur, "style");
            const size_t styleEnd = (closeStyle != std::string_view::npos) ? closeStyle : n;
            if (!breakingOnly) {
                const std::string_view styleBody = svg.substr(cur, styleEnd - cur);
                if (HasCssAnimationInSlice(styleBody)) {
                    return true;
                }
            }
            if (closeStyle == std::string_view::npos) break;
            const size_t closeGt = svg.find('>', closeStyle);
            if (closeGt == std::string_view::npos) break;
            i = closeGt + 1;
            continue;
        }

        i = cur;
    }

    return false;
}

bool HasNonPatternFallbackFeatures(std::string_view svgContent) noexcept {
    return ScanSvgFeatures(svgContent, /*includePattern=*/false, /*breakingOnly=*/false);
}

// Checks whether url(...) at urlPos references #<patternId>.
bool IsMatchingUrlRef(std::string_view svg, size_t urlPos, std::string_view patternId) noexcept {
    size_t cur = urlPos + 4; // skip "url("
    while (cur < svg.size() && IsAsciiWS(static_cast<unsigned char>(svg[cur]))) ++cur;
    char quote = 0;
    if (cur < svg.size() && (svg[cur] == '\'' || svg[cur] == '"')) {
        quote = svg[cur++];
    }
    if (cur >= svg.size() || svg[cur] != '#') return false;
    ++cur;
    if (cur + patternId.size() > svg.size()) return false;
    if (svg.substr(cur, patternId.size()) != patternId) return false;
    cur += patternId.size();
    if (quote) {
        if (cur >= svg.size() || svg[cur] != quote) return false;
        ++cur;
    }
    while (cur < svg.size() && IsAsciiWS(static_cast<unsigned char>(svg[cur]))) ++cur;
    return cur < svg.size() && svg[cur] == ')';
}

} // namespace

bool OffscreenWebView2::NeedsFallback(std::string_view svgContent) noexcept {
    // D2D native SVG lacks text/tspan/textPath, filters/masks/patterns/foreignObject,
    // and has no SMIL/CSS/JS animation support.
    return ScanSvgFeatures(svgContent, /*includePattern=*/true, /*breakingOnly=*/false);
}

bool OffscreenWebView2::HasD2dBreakingFeatures(std::string_view svgContent) noexcept {
    return ScanSvgFeatures(svgContent, /*includePattern=*/true, /*breakingOnly=*/true);
}

std::optional<std::string> OffscreenWebView2::TryUnwrapSimplePatternImageSvg(std::string_view svgContent) {
    const size_t patStart = FindTagI(svgContent, 0, "<pattern");
    if (patStart == std::string_view::npos) return std::nullopt;
    // Must be a single <pattern> and have no other D2D-incompatible features.
    if (FindTagI(svgContent, patStart + 8, "<pattern") != std::string_view::npos) {
        return std::nullopt;
    }
    if (HasNonPatternFallbackFeatures(svgContent)) return std::nullopt;

    const size_t patOpenEnd = svgContent.find('>', patStart);
    if (patOpenEnd == std::string_view::npos || patOpenEnd <= patStart + 8) return std::nullopt;
    if (svgContent[patOpenEnd - 1] == '/') return std::nullopt; // empty self-closing pattern

    const size_t patCloseStart = FindTagI(svgContent, patOpenEnd + 1, "</pattern");
    if (patCloseStart == std::string_view::npos) return std::nullopt;
    const size_t patCloseEnd = svgContent.find('>', patCloseStart);
    if (patCloseEnd == std::string_view::npos) return std::nullopt;
    const size_t patElemEnd = patCloseEnd + 1;

    const std::string_view patAttrs = svgContent.substr(patStart + 8, patOpenEnd - (patStart + 8));
    if (FindI(patAttrs, 0, "patterntransform") != std::string_view::npos ||
        FindI(patAttrs, 0, "objectboundingbox") != std::string_view::npos) {
        return std::nullopt;
    }
    if (auto patUnits = ExtractAttrValI(patAttrs, "patternunits")) {
        if (!EqualsI(TrimWS(*patUnits), "userspaceonuse")) return std::nullopt;
    }
    auto patIdOpt = ExtractAttrValI(patAttrs, "id");
    if (!patIdOpt.has_value() || patIdOpt->empty()) return std::nullopt;
    const std::string_view patId = *patIdOpt;

    double patX = 0.0, patY = 0.0, patW = 0.0, patH = 0.0;
    bool hasPatX = false, hasPatY = false, hasPatW = false, hasPatH = false;
    if (!TryParseOptionalPxAttr(patAttrs, "x", 0.0, patX, hasPatX) ||
        !TryParseOptionalPxAttr(patAttrs, "y", 0.0, patY, hasPatY) ||
        !TryParseOptionalPxAttr(patAttrs, "width", 0.0, patW, hasPatW) ||
        !TryParseOptionalPxAttr(patAttrs, "height", 0.0, patH, hasPatH)) {
        return std::nullopt;
    }

    // <pattern> body must consist solely of one <image .../> (or <image ...></image>).
    const std::string_view patBody = TrimWS(svgContent.substr(patOpenEnd + 1, patCloseStart - (patOpenEnd + 1)));
    if (!MatchTagI(patBody, 0, "<image")) return std::nullopt;
    const size_t imgOpenEnd = patBody.find('>');
    if (imgOpenEnd == std::string_view::npos || imgOpenEnd <= 6) return std::nullopt;
    const bool imgSelfClosing = (patBody[imgOpenEnd - 1] == '/');
    if (imgSelfClosing) {
        if (imgOpenEnd + 1 != patBody.size()) return std::nullopt;
    } else {
        const std::string_view rem = TrimWS(patBody.substr(imgOpenEnd + 1));
        if (!EqualsI(rem, "</image>")) return std::nullopt;
    }

    const size_t imgAttrEnd = imgSelfClosing ? (imgOpenEnd - 1) : imgOpenEnd;
    const std::string_view imgAttrs = patBody.substr(6, imgAttrEnd - 6);
    if (FindI(imgAttrs, 0, "data:image/") == std::string_view::npos ||
        FindI(imgAttrs, 0, ";base64,") == std::string_view::npos) {
        return std::nullopt;
    }

    const bool hasXlinkHref = ExtractAttrValI(imgAttrs, "xlink:href").has_value();
    const bool hasBareHref = !hasXlinkHref && ExtractAttrValI(imgAttrs, "href").has_value();
    if (!hasXlinkHref && !hasBareHref) return std::nullopt;
    if (hasBareHref && FindI(svgContent.substr(0, patStart), 0, "xmlns:xlink") == std::string_view::npos) {
        return std::nullopt;
    }

    double imgX = 0.0, imgY = 0.0, imgW = 0.0, imgH = 0.0;
    bool hasImgX = false, hasImgY = false, hasImgW = false, hasImgH = false;
    if (!TryParseOptionalPxAttr(imgAttrs, "x", 0.0, imgX, hasImgX) ||
        !TryParseOptionalPxAttr(imgAttrs, "y", 0.0, imgY, hasImgY) ||
        !TryParseOptionalPxAttr(imgAttrs, "width", 0.0, imgW, hasImgW) ||
        !TryParseOptionalPxAttr(imgAttrs, "height", 0.0, imgH, hasImgH)) {
        return std::nullopt;
    }

    // Find all url(#patId) references outside the <pattern>...</pattern> block.
    size_t matchUrlPos = std::string_view::npos;
    size_t urlCount = 0;
    size_t searchPos = 0;
    while (searchPos < svgContent.size()) {
        const size_t u = FindI(svgContent, searchPos, "url(");
        if (u == std::string_view::npos) break;
        if (u >= patStart && u < patElemEnd) {
            searchPos = patElemEnd;
            continue;
        }
        if (IsMatchingUrlRef(svgContent, u, patId)) {
            matchUrlPos = u;
            ++urlCount;
            if (urlCount > 1) return std::nullopt;
        }
        searchPos = u + 4;
    }
    if (urlCount != 1 || matchUrlPos == std::string_view::npos) return std::nullopt;

    // Locate the enclosing <rect ...> element.
    const size_t rectStart = svgContent.rfind('<', matchUrlPos);
    if (rectStart == std::string_view::npos || !MatchTagI(svgContent, rectStart, "<rect")) {
        return std::nullopt;
    }
    const size_t rectOpenEnd = svgContent.find('>', matchUrlPos);
    if (rectOpenEnd == std::string_view::npos || rectOpenEnd <= rectStart + 5) return std::nullopt;

    size_t rectElemEnd = rectOpenEnd + 1;
    const bool rectSelfClosing = (svgContent[rectOpenEnd - 1] == '/');
    if (!rectSelfClosing) {
        size_t after = rectOpenEnd + 1;
        while (after < svgContent.size() && IsAsciiWS(static_cast<unsigned char>(svgContent[after]))) ++after;
        if (!MatchTagI(svgContent, after, "</rect")) return std::nullopt;
        const size_t closeGt = svgContent.find('>', after);
        if (closeGt == std::string_view::npos) return std::nullopt;
        rectElemEnd = closeGt + 1;
    }

    const size_t rectAttrEnd = rectSelfClosing ? (rectOpenEnd - 1) : rectOpenEnd;
    const std::string_view rectAttrs = svgContent.substr(rectStart + 5, rectAttrEnd - (rectStart + 5));
    if (FindI(rectAttrs, 0, "transform") != std::string_view::npos ||
        FindI(rectAttrs, 0, "clip-path") != std::string_view::npos ||
        ExtractAttrValI(rectAttrs, "style").has_value() ||
        ExtractAttrValI(rectAttrs, "class").has_value()) {
        return std::nullopt;
    }
    auto isNonOpaqueAttr = [&](std::string_view attrName) noexcept -> bool {
        auto val = ExtractAttrValI(rectAttrs, attrName);
        if (!val.has_value()) return false;
        std::string_view v = TrimWS(*val);
        if (v.empty()) return true;
        bool isPercent = false;
        if (v.back() == '%') {
            isPercent = true;
            v.remove_suffix(1);
            v = TrimWS(v);
        }
        double num = 0.0;
        const auto res = std::from_chars(v.data(), v.data() + v.size(), num);
        if (res.ec != std::errc{} || res.ptr != v.data() + v.size()) return true;
        const double normalized = isPercent ? (num / 100.0) : num;
        return std::abs(normalized - 1.0) > 1e-4;
    };
    if (isNonOpaqueAttr("opacity") || isNonOpaqueAttr("fill-opacity")) {
        return std::nullopt;
    }
    if (auto strokeVal = ExtractAttrValI(rectAttrs, "stroke")) {
        if (!EqualsI(TrimWS(*strokeVal), "none")) return std::nullopt;
    }

    double rx = 0.0, ry = 0.0;
    bool hasRx = false, hasRy = false;
    if (!TryParseOptionalPxAttr(rectAttrs, "rx", 0.0, rx, hasRx) ||
        !TryParseOptionalPxAttr(rectAttrs, "ry", 0.0, ry, hasRy)) {
        return std::nullopt;
    }
    if ((hasRx && std::abs(rx) > 1e-4) || (hasRy && std::abs(ry) > 1e-4)) {
        return std::nullopt;
    }

    double rectX = 0.0, rectY = 0.0, rectW = 0.0, rectH = 0.0;
    bool hasRectX = false, hasRectY = false, hasRectW = false, hasRectH = false;
    if (!TryParseOptionalPxAttr(rectAttrs, "x", 0.0, rectX, hasRectX) ||
        !TryParseOptionalPxAttr(rectAttrs, "y", 0.0, rectY, hasRectY) ||
        !TryParseOptionalPxAttr(rectAttrs, "width", 0.0, rectW, hasRectW) ||
        !TryParseOptionalPxAttr(rectAttrs, "height", 0.0, rectH, hasRectH)) {
        return std::nullopt;
    }

    const double effW = (hasPatW && patW > 0.0) ? patW : (hasImgW ? imgW : 0.0);
    const double effH = (hasPatH && patH > 0.0) ? patH : (hasImgH ? imgH : 0.0);
    if (!hasRectW || !hasRectH || !hasImgW || !hasImgH ||
        rectW <= 0.0 || rectH <= 0.0 || effW <= 0.0 || effH <= 0.0) {
        return std::nullopt;
    }
    if (std::abs(patX) > 1e-4 || std::abs(patY) > 1e-4) {
        return std::nullopt;
    }
    if (hasPatW && hasImgW && std::abs(imgW - patW) > 1.0) {
        return std::nullopt;
    }
    if (hasPatH && hasImgH && std::abs(imgH - patH) > 1.0) {
        return std::nullopt;
    }
    if (std::abs(rectW - effW) > 1.0 || std::abs(rectH - effH) > 1.0 ||
        std::abs(rectX - (patX + imgX)) > 1.0 || std::abs(rectY - (patY + imgY)) > 1.0) {
        return std::nullopt;
    }

    // Build replacement self-closing <image .../> element.
    std::string replacementImg;
    replacementImg.reserve(imgAttrs.size() + 16);
    replacementImg.append("<image");
    if (hasBareHref) {
        const size_t hrefPos = FindAttrNamePosI(imgAttrs, "href");
        if (hrefPos != std::string_view::npos) {
            replacementImg.append(imgAttrs.substr(0, hrefPos));
            replacementImg.append("xlink:href");
            replacementImg.append(imgAttrs.substr(hrefPos + 4));
        } else {
            replacementImg.append(imgAttrs);
        }
    } else {
        replacementImg.append(imgAttrs);
    }
    replacementImg.append("/>");

    std::string rebuilt;
    rebuilt.reserve(svgContent.size());
    if (patElemEnd <= rectStart) {
        rebuilt.append(svgContent.substr(0, patStart));
        rebuilt.append(svgContent.substr(patElemEnd, rectStart - patElemEnd));
        rebuilt.append(replacementImg);
        rebuilt.append(svgContent.substr(rectElemEnd));
    } else if (rectElemEnd <= patStart) {
        rebuilt.append(svgContent.substr(0, rectStart));
        rebuilt.append(replacementImg);
        rebuilt.append(svgContent.substr(rectElemEnd, patStart - rectElemEnd));
        rebuilt.append(svgContent.substr(patElemEnd));
    } else {
        return std::nullopt;
    }

    if (NeedsFallback(rebuilt)) return std::nullopt;
    return rebuilt;
}

} // namespace QuickView
