#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace qv::core {

enum class AssocExtCategory : uint8_t {
    Standard = 0,
    WebModern,
    ProLegacy,
    CameraRaw,
    ExtendedRaw,
    Archive,
    Count
};

enum class BuiltInDecodeTier : uint8_t {
    Unknown = 0,
    FastBuiltIn,
    HeavyBuiltIn,
    SlowOsFallback
};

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

inline constexpr std::array<std::string_view, 26> kFastBuiltInExtensions = {
    ".jpg", ".jpeg", ".jpe", ".jfif", ".png", ".apng", ".bmp", ".dib", ".gif", ".webp",
    ".ico", ".cur", ".ani", ".qoi", ".tga", ".icb", ".vda", ".vst", ".pcx", ".wbmp",
    ".pam", ".pbm", ".pgm", ".ppm", ".pnm", ".dds"
};

inline constexpr std::array<std::string_view, 8> kSlowOsFallbackExtensions = {
    ".heic", ".heif", ".hif", ".jxr", ".wdp", ".hdp", ".pdf", ".ai"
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

inline constexpr auto kArchiveAndDocumentExtensions = detail::ConcatExt(
    detail::kArchiveExtensions, detail::kDocumentExtensions);

inline constexpr auto kRawExtensions = detail::ConcatExt(
    detail::kCameraRawExtensions, detail::kExtendedRawExtensions);

inline constexpr auto kArchiveExtensions = detail::kArchiveExtensions;
inline constexpr auto kDocumentExtensions = detail::kDocumentExtensions;

// RAW+JPEG out-of-camera rendered pairing whitelist (v6 contract).
inline constexpr std::array<std::string_view, 5> kRenderedPairExtensions = {
    ".jpg", ".jpeg", ".heic", ".heif", ".hif"
};

// Shell Explorer Thumbnail Provider Groups (6 groups totaling 92 formats; single source of truth).
inline constexpr std::array<std::string_view, 6> kShellThumbModernExtensions = {
    ".jxl", ".avif", ".avifs", ".svg", ".svgz", ".apng"
};

inline constexpr std::array<std::string_view, 27> kShellThumbProExtensions = {
    ".psd", ".psb", ".exr", ".hdr", ".pic", ".tga", ".icb", ".vda",
    ".vst", ".pcx", ".qoi", ".wbmp", ".pam", ".pbm", ".pgm", ".ppm", ".pnm",
    ".wmf", ".emf", ".wmz", ".emz", ".dds", ".eps", ".jxr", ".wdp", ".hdp",
    ".ani"
};

inline constexpr auto kShellThumbRawExtensions = detail::kCameraRawExtensions;

inline constexpr std::array<std::string_view, 2> kShellThumbComicExtensions = {
    ".cbz", ".cbr"
};

inline constexpr std::array<std::string_view, 16> kShellThumbStandardExtensions = {
    ".jpg", ".jpeg", ".jpe", ".jfif", ".png", ".bmp", ".dib",
    ".gif", ".tif", ".tiff", ".ico", ".cur", ".webp", ".heic", ".heif", ".hif"
};

inline constexpr auto kShellThumbDocumentExtensions = detail::kDocumentExtensions;

// VFS-aware extension extraction ("dir/a.CR3" -> ".CR3", "a.cbz|12|p.png" -> ".png").
constexpr std::string_view ExtractExtensionUtf8(std::string_view path_utf8) noexcept {
    const std::size_t sep = path_utf8.find_last_of("/\\|");
    const std::size_t dot = path_utf8.find_last_of('.');
    if (dot == std::string_view::npos) return {};
    if (sep != std::string_view::npos && sep > dot) return {};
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

constexpr bool IsRenderedPairExtension(std::string_view ext_utf8) noexcept {
    return detail::ContainsExt(kRenderedPairExtensions, ext_utf8);
}

constexpr bool IsPlaylistImageExtension(std::string_view ext_utf8) noexcept {
    return IsSupportedExtension(ext_utf8) && !IsArchiveExtension(ext_utf8);
}

constexpr std::span<const std::string_view> GetExtensionsByCategory(AssocExtCategory cat) noexcept {
    switch (cat) {
        case AssocExtCategory::Standard:    return detail::kStandardExtensions;
        case AssocExtCategory::WebModern:   return detail::kWebModernExtensions;
        case AssocExtCategory::ProLegacy:   return detail::kProLegacyExtensions;
        case AssocExtCategory::CameraRaw:   return detail::kCameraRawExtensions;
        case AssocExtCategory::ExtendedRaw: return detail::kExtendedRawExtensions;
        case AssocExtCategory::Archive:     return kArchiveAndDocumentExtensions;
        default:                            return {};
    }
}

constexpr AssocExtCategory GetCategoryOfExtension(std::string_view ext_utf8) noexcept {
    if (detail::ContainsExt(detail::kStandardExtensions, ext_utf8))     return AssocExtCategory::Standard;
    if (detail::ContainsExt(detail::kWebModernExtensions, ext_utf8))    return AssocExtCategory::WebModern;
    if (detail::ContainsExt(detail::kProLegacyExtensions, ext_utf8))    return AssocExtCategory::ProLegacy;
    if (detail::ContainsExt(detail::kCameraRawExtensions, ext_utf8))    return AssocExtCategory::CameraRaw;
    if (detail::ContainsExt(detail::kExtendedRawExtensions, ext_utf8))  return AssocExtCategory::ExtendedRaw;
    if (detail::ContainsExt(detail::kArchiveExtensions, ext_utf8))      return AssocExtCategory::Archive;
    if (detail::ContainsExt(detail::kDocumentExtensions, ext_utf8))     return AssocExtCategory::Archive;
    return AssocExtCategory::Count;
}

constexpr BuiltInDecodeTier GetBuiltInDecodeTier(std::string_view ext_utf8) noexcept {
    if (ext_utf8.empty()) return BuiltInDecodeTier::Unknown;
    if (detail::ContainsExt(detail::kFastBuiltInExtensions, ext_utf8))    return BuiltInDecodeTier::FastBuiltIn;
    if (detail::ContainsExt(detail::kSlowOsFallbackExtensions, ext_utf8)) return BuiltInDecodeTier::SlowOsFallback;
    if (IsAssociableExtension(ext_utf8))                                  return BuiltInDecodeTier::HeavyBuiltIn;
    return BuiltInDecodeTier::Unknown;
}

// Compile-time regression tests (zero runtime cost, v6 parity).
static_assert(kSupportedExtensions.size() == 92u);
static_assert(kAllAssociableExtensions.size() == 99u);
static_assert(kRawExtensions.size() == 44u);
static_assert(kShellThumbModernExtensions.size() + kShellThumbProExtensions.size() +
              kShellThumbRawExtensions.size() + kShellThumbComicExtensions.size() +
              kShellThumbStandardExtensions.size() + kShellThumbDocumentExtensions.size() == 92u);
static_assert(ExtractExtensionUtf8("C:\\a\\manga.cbz|12|page01.png") == ".png");
static_assert(ExtractExtensionUtf8("C:\\dir.raw\\readme").empty());
static_assert(IsRenderedPairExtension(".JPG"));
static_assert(!IsRenderedPairExtension(".tif"));
static_assert(!IsRenderedPairExtension(".png"));
static_assert(IsPlaylistImageExtension(".CR3"));
static_assert(!IsPlaylistImageExtension(".zip"));
static_assert(!IsPlaylistImageExtension(".pdf"));
static_assert(GetCategoryOfExtension(".JPG") == AssocExtCategory::Standard);
static_assert(GetCategoryOfExtension(".braw") == AssocExtCategory::ExtendedRaw);
static_assert(GetCategoryOfExtension(".zip") == AssocExtCategory::Archive);
static_assert(GetBuiltInDecodeTier(".jpg") == BuiltInDecodeTier::FastBuiltIn);
static_assert(GetBuiltInDecodeTier(".jxl") == BuiltInDecodeTier::HeavyBuiltIn);
static_assert(GetBuiltInDecodeTier(".heic") == BuiltInDecodeTier::SlowOsFallback);
static_assert(GetBuiltInDecodeTier(".pdf") == BuiltInDecodeTier::SlowOsFallback);
static_assert(GetBuiltInDecodeTier(".epub") == BuiltInDecodeTier::Unknown);

} // namespace qv::core
