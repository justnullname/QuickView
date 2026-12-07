#include "qv_core/str_util.h"
#include <charconv>
#include <cstdio>

namespace qv::core {

namespace {

constexpr bool IsAsciiSpace(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

constexpr bool IsAsciiDigit(char c) noexcept {
    return c >= '0' && c <= '9';
}

constexpr char ToLowerChar(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

void AppendUtf8CodePoint(std::string& out, uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.append("\xEF\xBF\xBD"); // U+FFFD replacement
    }
}

} // namespace

std::string_view TrimAscii(std::string_view s) noexcept {
    size_t start = 0;
    while (start < s.size() && IsAsciiSpace(s[start])) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && IsAsciiSpace(s[end - 1])) {
        --end;
    }
    return s.substr(start, end - start);
}

bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (ToLowerChar(a[i]) != ToLowerChar(b[i])) return false;
    }
    return true;
}

bool StartsWithIgnoreCaseAscii(std::string_view s, std::string_view prefix) noexcept {
    if (s.size() < prefix.size()) return false;
    return EqualsIgnoreCaseAscii(s.substr(0, prefix.size()), prefix);
}

std::string ToLowerAscii(std::string_view s) {
    std::string out;
    out.resize(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        out[i] = ToLowerChar(s[i]);
    }
    return out;
}

int NaturalCompareUtf8(std::string_view a, std::string_view b) noexcept {
    size_t ia = 0;
    size_t ib = 0;
    while (ia < a.size() && ib < b.size()) {
        if (IsAsciiDigit(a[ia]) && IsAsciiDigit(b[ib])) {
            const size_t start_a = ia;
            const size_t start_b = ib;
            while (ia < a.size() && a[ia] == '0') ++ia;
            while (ib < b.size() && b[ib] == '0') ++ib;

            const size_t sig_a = ia;
            const size_t sig_b = ib;
            while (ia < a.size() && IsAsciiDigit(a[ia])) ++ia;
            while (ib < b.size() && IsAsciiDigit(b[ib])) ++ib;

            const size_t len_a = ia - sig_a;
            const size_t len_b = ib - sig_b;
            if (len_a != len_b) {
                return (len_a < len_b) ? -1 : 1;
            }
            for (size_t k = 0; k < len_a; ++k) {
                if (a[sig_a + k] != b[sig_b + k]) {
                    return (a[sig_a + k] < b[sig_b + k]) ? -1 : 1;
                }
            }
            // Tie-break on leading zeros (fewer leading zeros sorts first)
            const size_t zeros_a = sig_a - start_a;
            const size_t zeros_b = sig_b - start_b;
            if (zeros_a != zeros_b) {
                return (zeros_a < zeros_b) ? -1 : 1;
            }
            continue;
        }

        const unsigned char ca = static_cast<unsigned char>(ToLowerChar(a[ia]));
        const unsigned char cb = static_cast<unsigned char>(ToLowerChar(b[ib]));
        if (ca != cb) {
            return (ca < cb) ? -1 : 1;
        }
        ++ia;
        ++ib;
    }
    if (ia == a.size() && ib == b.size()) return 0;
    return (ia == a.size()) ? -1 : 1;
}

std::string_view PathFileName(std::string_view path_utf8) noexcept {
    const size_t pos = path_utf8.find_last_of("/\\");
    return (pos == std::string_view::npos) ? path_utf8 : path_utf8.substr(pos + 1);
}

std::string_view PathParentDir(std::string_view path_utf8) noexcept {
    const size_t pos = path_utf8.find_last_of("/\\");
    if (pos == std::string_view::npos) return {};
    return path_utf8.substr(0, pos);
}

std::string_view PathStem(std::string_view path_utf8) noexcept {
    const std::string_view name = PathFileName(path_utf8);
    const size_t dot = name.find_last_of('.');
    if (dot == std::string_view::npos || dot == 0) return name;
    return name.substr(0, dot);
}

std::string NormalizeSlashes(std::string_view path_utf8) {
    std::string out(path_utf8);
    for (char& c : out) {
        if (c == '\\') c = '/';
    }
    return out;
}

std::optional<int32_t> ParseInt32(std::string_view s) noexcept {
    s = TrimAscii(s);
    if (s.empty()) return std::nullopt;
    int32_t val = 0;
    const auto res = std::from_chars(s.data(), s.data() + s.size(), val);
    if (res.ec != std::errc{} || res.ptr != s.data() + s.size()) {
        return std::nullopt;
    }
    return val;
}

std::optional<uint32_t> ParseUInt32(std::string_view s) noexcept {
    s = TrimAscii(s);
    if (s.empty()) return std::nullopt;
    int base = 10;
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16;
        s.remove_prefix(2);
    }
    uint32_t val = 0;
    const auto res = std::from_chars(s.data(), s.data() + s.size(), val, base);
    if (res.ec != std::errc{} || res.ptr != s.data() + s.size()) {
        return std::nullopt;
    }
    return val;
}

std::optional<float> ParseFloat(std::string_view s) noexcept {
    s = TrimAscii(s);
    if (s.empty()) return std::nullopt;
    float val = 0.0f;
    const auto res = std::from_chars(s.data(), s.data() + s.size(), val);
    if (res.ec != std::errc{} || res.ptr != s.data() + s.size()) {
        return std::nullopt;
    }
    return val;
}

std::optional<bool> ParseBool(std::string_view s) noexcept {
    s = TrimAscii(s);
    if (s == "1" || EqualsIgnoreCaseAscii(s, "true") || EqualsIgnoreCaseAscii(s, "yes")) {
        return true;
    }
    if (s == "0" || EqualsIgnoreCaseAscii(s, "false") || EqualsIgnoreCaseAscii(s, "no")) {
        return false;
    }
    return std::nullopt;
}

std::string_view FormatBadgeCount(uint32_t count, char (&out_buf)[8]) noexcept {
    if (count == 0) {
        out_buf[0] = '\0';
        return {};
    }
    if (count > 99) {
        out_buf[0] = '9';
        out_buf[1] = '9';
        out_buf[2] = '+';
        out_buf[3] = '\0';
        return std::string_view(out_buf, 3);
    }
    const int len = std::snprintf(out_buf, sizeof(out_buf), "%u", count);
    if (len <= 0) {
        out_buf[0] = '\0';
        return {};
    }
    return std::string_view(out_buf, static_cast<size_t>(len));
}

std::string Utf16LeToUtf8(const uint8_t* bytes, size_t byte_len) {
    std::string out;
    if (!bytes || byte_len < 2) return out;

    size_t i = 0;
    // Skip UTF-16 LE BOM (FF FE) if present.
    if (bytes[0] == 0xFFu && bytes[1] == 0xFEu) {
        i = 2;
    }
    out.reserve(byte_len / 2);

    while (i + 1 < byte_len) {
        const uint16_t u1 = static_cast<uint16_t>(bytes[i]) |
                            (static_cast<uint16_t>(bytes[i + 1]) << 8);
        i += 2;
        if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
            if (i + 1 < byte_len) {
                const uint16_t u2 = static_cast<uint16_t>(bytes[i]) |
                                    (static_cast<uint16_t>(bytes[i + 1]) << 8);
                if (u2 >= 0xDC00u && u2 <= 0xDFFFu) {
                    i += 2;
                    const uint32_t cp = 0x10000u +
                                        ((static_cast<uint32_t>(u1 - 0xD800u) << 10) |
                                         static_cast<uint32_t>(u2 - 0xDC00u));
                    AppendUtf8CodePoint(out, cp);
                    continue;
                }
            }
            AppendUtf8CodePoint(out, 0xFFFDu);
        } else if (u1 >= 0xDC00u && u1 <= 0xDFFFu) {
            AppendUtf8CodePoint(out, 0xFFFDu);
        } else {
            AppendUtf8CodePoint(out, u1);
        }
    }
    return out;
}

} // namespace qv::core
