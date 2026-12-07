#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace qv::core {

std::string_view TrimAscii(std::string_view s) noexcept;
bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept;
bool StartsWithIgnoreCaseAscii(std::string_view s, std::string_view prefix) noexcept;
std::string ToLowerAscii(std::string_view s);

// Natural sort comparison (e.g., "img2.jpg" < "img10.jpg", case-insensitive ASCII).
int NaturalCompareUtf8(std::string_view a, std::string_view b) noexcept;

// Path utilities (UTF-8, handles both '/' and '\\').
std::string_view PathFileName(std::string_view path_utf8) noexcept;
std::string_view PathParentDir(std::string_view path_utf8) noexcept;
std::string_view PathStem(std::string_view path_utf8) noexcept;
std::string NormalizeSlashes(std::string_view path_utf8);

// Allocation-free numeric parsing via std::from_chars.
std::optional<int32_t> ParseInt32(std::string_view s) noexcept;
std::optional<uint32_t> ParseUInt32(std::string_view s) noexcept;
std::optional<float> ParseFloat(std::string_view s) noexcept;
std::optional<bool> ParseBool(std::string_view s) noexcept;

// Badge count formatting: 0 -> "", 1..99 -> "N", >99 -> "99+".
std::string_view FormatBadgeCount(uint32_t count, char (&out_buf)[8]) noexcept;

// Convert UTF-16 LE byte stream to UTF-8 without Win32 APIs (pure C++23).
std::string Utf16LeToUtf8(const uint8_t* bytes, size_t byte_len);

} // namespace qv::core
