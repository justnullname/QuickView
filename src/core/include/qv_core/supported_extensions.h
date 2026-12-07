#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace qv::core {

namespace detail {

template <std::size_t... Ns>
consteval auto ConcatExt(const std::array<std::string_view, Ns>&... lists) {
    std::array<std::string_view, (Ns + ...)> result{};
    std::size_t idx = 0;
    (([&] {
        for (const auto& e : lists) {
            result[idx++] = e;
        }
    }()), ...);
    return result;
}

inline constexpr std::array<std::string_view, 13> kStandardExtensions = {
    ".jpg", ".jpeg", ".jpe", ".jfif", ".png", ".bmp", ".dib", ".gif",
    ".tif", ".tiff", ".ico", ".cur", ".ani"
};

inline constexpr std::array<std::string_view, 9> kWebModernExtensions = {
    ".webp", ".avif", ".avifs", ".heic", ".heif", ".svg", ".svgz", ".jxl", ".apng"
};

inline constexpr std::array<std::string_view, 27> kProLegacyExtensions = {
    ".exr", ".hdr", ".pic", ".psd", ".psb", ".tga", ".icb", ".vda", ".vst", ".pcx", ".qoi",
    ".wbmp", ".pam", ".pbm", ".pgm", ".ppm", ".pnm", ".wdp", ".hdp", ".jxr", ".hif",
    ".wmf", ".emf", ".wmz", ".emz", ".dds", ".eps"
};

inline constexpr std::array<std::string_view, 39> kCameraRawExtensions = {
    ".arw", ".cr2", ".cr3", ".crw", ".dng", ".nef", ".orf", ".raf", ".rw2", ".srw", ".x3f",
    ".mrw", ".mos", ".kdc", ".dcr", ".sr2", ".pef", ".erf", ".3fr", ".mef", ".mfw", ".nrw", ".raw",
    ".bay", ".dcs", ".drf", ".eip", ".fff", ".gpr", ".iiq", ".k25", ".mdc", ".obm", ".ptx",
    ".pxn", ".rwl", ".rwz", ".srf", ".sti"
};

inline constexpr std::array<std::string_view, 5> kExtendedRawExtensions = {
    ".ari", ".braw", ".cap", ".data", ".r3d"
};

inline constexpr std::array<std::string_view, 4> kArchiveExtensions = {
    ".cbz", ".zip", ".cbr", ".rar"
};

inline constexpr std::array<std::string_view, 2> kDocumentExtensions = {
    ".pdf", ".ai"
};

constexpr char AsciiLower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

constexpr bool AsciiEqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (AsciiLower(a[i]) != AsciiLower(b[i])) return false;
    }
    return true;
}

template <std::size_t N>
constexpr bool ContainsExt(const std::array<std::string_view, N>& list, std::string_view ext) noexcept {
    if (ext.empty()) return false;
    for (const auto& candidate : list) {
        if (AsciiEqualsIgnoreCase(candidate, ext)) return true;
    }
    return false;
}

} // namespace detail

inline constexpr auto kSupportedExtensions = detail::ConcatExt(
    detail::kStandardExtensions, detail::kWebModernExtensions, detail::kProLegacyExtensions,
    detail::kCameraRawExtensions, detail::kArchiveExtensions);

inline constexpr auto kAllAssociableExtensions = detail::ConcatExt(
    detail::kStandardExtensions, detail::kWebModernExtensions, detail::kProLegacyExtensions,
    detail::kCameraRawExtensions, detail::kExtendedRawExtensions,
    detail::kArchiveExtensions, detail::kDocumentExtensions);

inline constexpr auto kRawExtensions = detail::ConcatExt(
    detail::kCameraRawExtensions, detail::kExtendedRawExtensions);

inline constexpr auto kArchiveExtensions = detail::kArchiveExtensions;
inline constexpr auto kDocumentExtensions = detail::kDocumentExtensions;

constexpr std::string_view ExtractExtensionUtf8(std::string_view path_utf8) noexcept {
    const std::size_t slash = path_utf8.find_last_of("/\\");
    const std::size_t dot = path_utf8.find_last_of('.');
    if (dot == std::string_view::npos) return {};
    if (slash != std::string_view::npos && dot < slash) return {};
    return path_utf8.substr(dot);
}

constexpr bool IsSupportedExtension(std::string_view ext_utf8) noexcept {
    return detail::ContainsExt(kSupportedExtensions, ext_utf8);
}

constexpr bool IsRawExtension(std::string_view ext_utf8) noexcept {
    return detail::ContainsExt(kRawExtensions, ext_utf8);
}

constexpr bool IsArchiveExtension(std::string_view ext_utf8) noexcept {
    return detail::ContainsExt(kArchiveExtensions, ext_utf8);
}

constexpr bool IsDocumentExtension(std::string_view ext_utf8) noexcept {
    return detail::ContainsExt(kDocumentExtensions, ext_utf8);
}

constexpr bool IsAssociableExtension(std::string_view ext_utf8) noexcept {
    return detail::ContainsExt(kAllAssociableExtensions, ext_utf8);
}

} // namespace qv::core
