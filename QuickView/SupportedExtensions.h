#pragma once
#include <algorithm>
#include <string_view>
#include <array>
#include <span>
#include <string>
#include <cstdint>

namespace QuickView {

// ============================================================================
// Extension lists — single source of truth
// ============================================================================
// Every extension appears in EXACTLY ONE segment below. The public lists
// (SUPPORTED_EXTENSIONS, RAW_EXTENSIONS) are assembled from the segments at
// compile time via consteval concatenation, so the segments can never drift
// apart. All helpers are constexpr and allocation-free (zero-cost: they
// compile down to the same comparisons the old hand-written checks did).
// Extensions are ASCII by definition, so case folding is a constexpr A-Z map.

namespace detail {

template <std::size_t... Ns>
consteval auto Concat(const std::array<std::wstring_view, Ns>&... lists) {
    std::array<std::wstring_view, (Ns + ...)> result{};
    std::size_t i = 0;
    (([&] { for (const auto& e : lists) result[i++] = e; }()), ...);
    return result;
}

// Standard raster formats
inline constexpr std::array<std::wstring_view, 13> STANDARD_EXTENSIONS = {
    L".jpg", L".jpeg", L".jpe", L".jfif", L".png", L".bmp", L".dib", L".gif",
    L".tif", L".tiff", L".ico", L".cur", L".ani"
};

// Web / Modern formats
inline constexpr std::array<std::wstring_view, 9> WEB_MODERN_EXTENSIONS = {
    L".webp", L".avif", L".avifs", L".heic", L".heif", L".svg", L".svgz", L".jxl", L".apng"
};

// Professional / HDR / Legacy formats
inline constexpr std::array<std::wstring_view, 27> PRO_LEGACY_EXTENSIONS = {
    L".exr", L".hdr", L".pic", L".psd", L".psb", L".tga", L".icb", L".vda", L".vst", L".pcx", L".qoi",
    L".wbmp", L".pam", L".pbm", L".pgm", L".ppm", L".pnm", L".wdp", L".hdp", L".jxr", L".hif",
    L".wmf", L".emf", L".wmz", L".emz", L".dds", L".eps"
};

// Camera RAW formats that QuickView browses (LibRaw-decoded, part of
// SUPPORTED_EXTENSIONS and Shell Thumbnail default RAW group)
inline constexpr std::array<std::wstring_view, 39> CAMERA_RAW_EXTENSIONS = {
    L".arw", L".cr2", L".cr3", L".crw", L".dng", L".nef", L".orf", L".raf", L".rw2", L".srw", L".x3f",
    L".mrw", L".mos", L".kdc", L".dcr", L".sr2", L".pef", L".erf", L".3fr", L".mef", L".mfw", L".nrw", L".raw",
    L".bay", L".dcs", L".drf", L".eip", L".fff", L".gpr", L".iiq", L".k25", L".mdc", L".obm", L".ptx",
    L".pxn", L".rwl", L".rwz", L".srf", L".sti"
};

// Additional RAW extensions recognized for classification/decode-routing but
// not browsed in folder playlists (cinema video RAWs and generic extensions
// such as .data/.cap; reachable via Open dialog, drag-drop or CLI)
inline constexpr std::array<std::wstring_view, 5> EXTENDED_RAW_EXTENSIONS = {
    L".ari", L".braw", L".cap", L".data", L".r3d"
};

// Archive container formats browsed via the VFS
inline constexpr std::array<std::wstring_view, 4> ARCHIVE_EXTENSIONS_SEG = {
    L".cbz", L".zip", L".cbr", L".rar"
};

// Document formats opened explicitly directly into Multi-Page Book Mode
// (never mixed into normal folder image scans or playlists)
inline constexpr std::array<std::wstring_view, 2> DOCUMENT_EXTENSIONS_SEG = {
    L".pdf", L".ai"
};

} // namespace detail

// Everything QuickView can open from a folder scan
inline constexpr auto SUPPORTED_EXTENSIONS = detail::Concat(
    detail::STANDARD_EXTENSIONS, detail::WEB_MODERN_EXTENSIONS, detail::PRO_LEGACY_EXTENSIONS,
    detail::CAMERA_RAW_EXTENSIONS, detail::ARCHIVE_EXTENSIONS_SEG);

// Every extension QuickView can decode and associate (includes extended/cinema RAWs & documents)
inline constexpr auto ALL_ASSOCIABLE_EXTENSIONS = detail::Concat(
    detail::STANDARD_EXTENSIONS, detail::WEB_MODERN_EXTENSIONS, detail::PRO_LEGACY_EXTENSIONS,
    detail::CAMERA_RAW_EXTENSIONS, detail::EXTENDED_RAW_EXTENSIONS,
    detail::ARCHIVE_EXTENSIONS_SEG, detail::DOCUMENT_EXTENSIONS_SEG);

// Archive + document formats displayed together under the Archives/Documents category
inline constexpr auto ARCHIVE_AND_DOCUMENT_EXTENSIONS = detail::Concat(
    detail::ARCHIVE_EXTENSIONS_SEG, detail::DOCUMENT_EXTENSIONS_SEG);

// Every extension classified as camera RAW (decode-routing, RAW toggles, etc.)
inline constexpr auto RAW_EXTENSIONS = detail::Concat(
    detail::CAMERA_RAW_EXTENSIONS, detail::EXTENDED_RAW_EXTENSIONS);

// Archive container formats (VFS)
inline constexpr auto ARCHIVE_EXTENSIONS = detail::ARCHIVE_EXTENSIONS_SEG;

// Explicit-open document formats
inline constexpr auto DOCUMENT_EXTENSIONS = detail::DOCUMENT_EXTENSIONS_SEG;

// ============================================================================
// Shell Explorer Thumbnail Provider Groups — single source of truth
// ============================================================================
// Shared directly by qv_shell_thumb.cpp (COM IThumbnailProvider) and aligned
// with packaging/msix/build_msix.ps1 so Explorer thumbnail coverage never drifts.
inline constexpr std::array<std::wstring_view, 6> SHELL_THUMB_MODERN_EXTENSIONS = {
    L".jxl", L".avif", L".avifs", L".svg", L".svgz", L".apng"
};

inline constexpr std::array<std::wstring_view, 27> SHELL_THUMB_PRO_EXTENSIONS = {
    L".psd", L".psb", L".exr", L".hdr", L".pic", L".tga", L".icb", L".vda",
    L".vst", L".pcx", L".qoi", L".wbmp", L".pam", L".pbm", L".pgm", L".ppm", L".pnm",
    L".wmf", L".emf", L".wmz", L".emz", L".dds", L".eps", L".jxr", L".wdp", L".hdp",
    L".ani"
};

inline constexpr auto SHELL_THUMB_RAW_EXTENSIONS = detail::CAMERA_RAW_EXTENSIONS;

inline constexpr std::array<std::wstring_view, 2> SHELL_THUMB_COMIC_EXTENSIONS = {
    L".cbz", L".cbr"
};

inline constexpr std::array<std::wstring_view, 16> SHELL_THUMB_STANDARD_EXTENSIONS = {
    L".jpg", L".jpeg", L".jpe", L".jfif", L".png", L".bmp", L".dib",
    L".gif", L".tif", L".tiff", L".ico", L".cur", L".webp", L".heic", L".heif", L".hif"
};

inline constexpr auto SHELL_THUMB_DOCUMENT_EXTENSIONS = detail::DOCUMENT_EXTENSIONS_SEG;

enum class AssocExtCategory : uint8_t {
    Standard = 0,
    WebModern,
    ProLegacy,
    CameraRaw,
    ExtendedRaw,
    Archive,
    Count
};

// ============================================================================
// Classification helpers (constexpr, allocation-free, case-insensitive)
// ============================================================================

constexpr wchar_t ToLowerAscii(wchar_t c) {
    return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + (L'a' - L'A')) : c;
}

// Case-insensitive compare; both sides are expected to include the dot.
constexpr bool ExtEqualsIgnoreCase(std::wstring_view a, std::wstring_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (ToLowerAscii(a[i]) != ToLowerAscii(b[i])) return false;
    }
    return true;
}

// Extension of a plain or VFS path ("dir\a.CR3" -> ".CR3", "a.zip|0|b.png" ->
// ".png"), empty if none. A dot inside a directory name does not count.
constexpr std::wstring_view ExtensionOf(std::wstring_view path) {
    const std::size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring_view::npos) return {};
    const std::size_t sep = path.find_last_of(L"\\/|");
    if (sep != std::wstring_view::npos && sep > dot) return {};
    return path.substr(dot);
}

constexpr bool IsRawExtension(std::wstring_view ext) {
    for (const auto& raw : RAW_EXTENSIONS) {
        if (ExtEqualsIgnoreCase(ext, raw)) return true;
    }
    return false;
}

constexpr bool IsRawPath(std::wstring_view path) {
    return IsRawExtension(ExtensionOf(path));
}

// HEIF family (camera .hif plus .heic/.heif); the extensions live in their
// support segments above — this checks the family without a duplicate list.
constexpr bool IsHeifExtension(std::wstring_view ext) {
    return ExtEqualsIgnoreCase(ext, L".heic") || ExtEqualsIgnoreCase(ext, L".heif")
        || ExtEqualsIgnoreCase(ext, L".hif");
}

constexpr bool IsHeifPath(std::wstring_view path) {
    return IsHeifExtension(ExtensionOf(path));
}

constexpr bool IsArchiveExtension(std::wstring_view ext) {
    for (const auto& a : ARCHIVE_EXTENSIONS) {
        if (ExtEqualsIgnoreCase(ext, a)) return true;
    }
    return false;
}

constexpr bool IsArchivePath(std::wstring_view path) {
    return IsArchiveExtension(ExtensionOf(path));
}

constexpr bool IsDocumentExtension(std::wstring_view ext) {
    for (const auto& d : DOCUMENT_EXTENSIONS) {
        if (ExtEqualsIgnoreCase(ext, d)) return true;
    }
    return false;
}

constexpr bool IsDocumentPath(std::wstring_view path) {
    return IsDocumentExtension(ExtensionOf(path));
}

constexpr bool IsNonImageDocumentExtension(std::wstring_view ext) {
    return IsArchiveExtension(ext) || IsDocumentExtension(ext);
}

constexpr bool IsNonImageDocumentPath(std::wstring_view path) {
    return IsNonImageDocumentExtension(ExtensionOf(path));
}

constexpr bool IsSupportedExtension(std::wstring_view ext) {
    for (const auto& s : SUPPORTED_EXTENSIONS) {
        if (ExtEqualsIgnoreCase(ext, s)) return true;
    }
    return false;
}

// Folder slideshow playlist: every browsable image except archive containers
constexpr bool IsPlaylistImageExtension(std::wstring_view ext) {
    return IsSupportedExtension(ext) && !IsArchiveExtension(ext);
}

// ============================================================================
// RAW+JPEG pairing policy
// ============================================================================
// The out-of-camera *rendered* stills that legitimately sit next to a RAW (the
// visible half of a RAW+JPEG pair). Deliberately a curated WHITELIST of what
// cameras actually write, NOT "everything that isn't RAW": no camera writes a
// .png/.psd/.svg beside a RAW, so a same-name file of such a type comes from
// some other software (an export, an edit, a generated file) and a RAW must
// never be hidden behind it.
// JPEG family: every camera writes .JPG; .JPEG appears via software.
// HEIF family: Canon/Nikon/Sony/Fujifilm write .HIF to the card; Apple and
// newer Panasonic use .HEIC; .HEIF covers generic/Hasselblad HEIF. Excluded on
// purpose: TIFF (no modern camera captures it -- it only appears via in-camera
// RAW development, so a same-name .tif is a RAW-derived export) and Panasonic
// HLG .HSP (not in SUPPORTED_EXTENSIONS, so QuickView cannot display it).
inline constexpr std::array<std::wstring_view, 5> RENDERED_PAIR_EXTENSIONS = {
    L".jpg", L".jpeg", L".heic", L".heif", L".hif"
};

// Can this extension be the visible (rendered) half of a RAW+JPEG pair?
constexpr bool IsRenderedPairExtension(std::wstring_view ext) {
    for (const auto& r : RENDERED_PAIR_EXTENSIONS) {
        if (ExtEqualsIgnoreCase(ext, r)) return true;
    }
    return false;
}

// Compile-time regression tests (zero runtime cost)
static_assert(SUPPORTED_EXTENSIONS.size() == 92);
static_assert(ALL_ASSOCIABLE_EXTENSIONS.size() == 99);
static_assert(RAW_EXTENSIONS.size() == 44);
static_assert(SHELL_THUMB_MODERN_EXTENSIONS.size() + SHELL_THUMB_PRO_EXTENSIONS.size() +
              SHELL_THUMB_RAW_EXTENSIONS.size() + SHELL_THUMB_COMIC_EXTENSIONS.size() +
              SHELL_THUMB_STANDARD_EXTENSIONS.size() + SHELL_THUMB_DOCUMENT_EXTENSIONS.size() == 92);
static_assert(IsRawExtension(L".crw"));   // was missing from main.cpp's IsRawFile
static_assert(IsRawExtension(L".CR3"));   // case-insensitive
static_assert(IsRawExtension(L".mfw"));
static_assert(IsRawExtension(L".iiq"));
static_assert(IsRawExtension(L".fff"));
static_assert(IsRawExtension(L".ptx"));
static_assert(IsRawExtension(L".srf"));
static_assert(IsSupportedExtension(L".ani"));
static_assert(IsSupportedExtension(L".eps"));
static_assert(IsSupportedExtension(L".dds"));
static_assert(IsSupportedExtension(L".iiq"));
static_assert(IsSupportedExtension(L".mfw"));
static_assert(!IsRawExtension(L".jpg"));
static_assert(!IsRawExtension(L""));
static_assert(IsRawPath(L"C:\\Photos\\IMG_0001.NEF"));
static_assert(!IsRawPath(L"C:\\dir.raw\\readme"));
static_assert(ExtensionOf(L"C:\\a\\manga.cbz|12|page01.png") == L".png");
static_assert(IsHeifExtension(L".HIF"));
static_assert(IsArchivePath(L"C:\\comics\\manga.CBZ"));
static_assert(IsRenderedPairExtension(L".JPG"));
static_assert(!IsRenderedPairExtension(L".tif"));  // TIFF is a RAW-derived export
static_assert(!IsRenderedPairExtension(L".png")); // not camera-written beside a RAW
static_assert(IsPlaylistImageExtension(L".JPG"));
static_assert(IsPlaylistImageExtension(L".CR3"));
static_assert(!IsPlaylistImageExtension(L".zip"));
static_assert(IsDocumentExtension(L".PDF"));
static_assert(IsDocumentPath(L"C:\\docs\\manual.pdf"));
static_assert(!IsPlaylistImageExtension(L".pdf"));
static_assert(!IsSupportedExtension(L".pdf"));

constexpr std::span<const std::wstring_view> GetExtensionsByCategory(AssocExtCategory cat) {
    switch (cat) {
        case AssocExtCategory::Standard:    return detail::STANDARD_EXTENSIONS;
        case AssocExtCategory::WebModern:   return detail::WEB_MODERN_EXTENSIONS;
        case AssocExtCategory::ProLegacy:   return detail::PRO_LEGACY_EXTENSIONS;
        case AssocExtCategory::CameraRaw:   return detail::CAMERA_RAW_EXTENSIONS;
        case AssocExtCategory::ExtendedRaw: return detail::EXTENDED_RAW_EXTENSIONS;
        case AssocExtCategory::Archive:     return ARCHIVE_AND_DOCUMENT_EXTENSIONS;
        default:                            return {};
    }
}

constexpr bool IsAssociableExtension(std::wstring_view ext) {
    for (const auto& s : ALL_ASSOCIABLE_EXTENSIONS) {
        if (ExtEqualsIgnoreCase(ext, s)) return true;
    }
    return false;
}

constexpr AssocExtCategory GetCategoryOfExtension(std::wstring_view ext) {
    for (const auto& s : detail::STANDARD_EXTENSIONS)      if (ExtEqualsIgnoreCase(ext, s)) return AssocExtCategory::Standard;
    for (const auto& s : detail::WEB_MODERN_EXTENSIONS)    if (ExtEqualsIgnoreCase(ext, s)) return AssocExtCategory::WebModern;
    for (const auto& s : detail::PRO_LEGACY_EXTENSIONS)    if (ExtEqualsIgnoreCase(ext, s)) return AssocExtCategory::ProLegacy;
    for (const auto& s : detail::CAMERA_RAW_EXTENSIONS)    if (ExtEqualsIgnoreCase(ext, s)) return AssocExtCategory::CameraRaw;
    for (const auto& s : detail::EXTENDED_RAW_EXTENSIONS)  if (ExtEqualsIgnoreCase(ext, s)) return AssocExtCategory::ExtendedRaw;
    for (const auto& s : detail::ARCHIVE_EXTENSIONS_SEG)   if (ExtEqualsIgnoreCase(ext, s)) return AssocExtCategory::Archive;
    for (const auto& s : detail::DOCUMENT_EXTENSIONS_SEG)  if (ExtEqualsIgnoreCase(ext, s)) return AssocExtCategory::Archive;
    return AssocExtCategory::Count;
}

static_assert(GetCategoryOfExtension(L".JPG") == AssocExtCategory::Standard);
static_assert(GetCategoryOfExtension(L".braw") == AssocExtCategory::ExtendedRaw);
static_assert(GetCategoryOfExtension(L".zip") == AssocExtCategory::Archive);
static_assert(IsAssociableExtension(L".r3d"));

namespace detail {
inline void AppendCommaSeparatedExts(std::wstring& out, std::span<const std::wstring_view> exts) {
    for (const auto& e : exts) {
        if (!out.empty()) out.push_back(L',');
        out.append(e);
    }
}
} // namespace detail

// Safe recommended preset: standard + web/modern formats (22 formats, excludes .zip/.rar)
inline std::wstring GetRecommendedAssocExtensionsString() {
    std::wstring result;
    result.reserve(160);
    detail::AppendCommaSeparatedExts(result, detail::STANDARD_EXTENSIONS);
    detail::AppendCommaSeparatedExts(result, detail::WEB_MODERN_EXTENSIONS);
    return result;
}

// All image, RAW & comic archive formats (95 formats: 93 images/RAW + .cbz/.cbr, excludes .zip/.rar)
inline std::wstring GetAllImagesAssocExtensionsString() {
    std::wstring result;
    result.reserve(540);
    detail::AppendCommaSeparatedExts(result, detail::STANDARD_EXTENSIONS);
    detail::AppendCommaSeparatedExts(result, detail::WEB_MODERN_EXTENSIONS);
    detail::AppendCommaSeparatedExts(result, detail::PRO_LEGACY_EXTENSIONS);
    detail::AppendCommaSeparatedExts(result, detail::CAMERA_RAW_EXTENSIONS);
    detail::AppendCommaSeparatedExts(result, detail::EXTENDED_RAW_EXTENSIONS);
    static constexpr std::array<std::wstring_view, 2> kComicArchives = { L".cbz", L".cbr" };
    detail::AppendCommaSeparatedExts(result, kComicArchives);
    return result;
}

// Photo + Camera RAW preset (Standard + WebModern + CameraRaw + ExtendedRaw)
inline std::wstring GetPhotoAndRawAssocExtensionsString() {
    std::wstring result;
    result.reserve(384);
    detail::AppendCommaSeparatedExts(result, detail::STANDARD_EXTENSIONS);
    detail::AppendCommaSeparatedExts(result, detail::WEB_MODERN_EXTENSIONS);
    detail::AppendCommaSeparatedExts(result, detail::CAMERA_RAW_EXTENSIONS);
    detail::AppendCommaSeparatedExts(result, detail::EXTENDED_RAW_EXTENSIONS);
    return result;
}

// Generate the COMDLG double-null-terminated filter string directly from
// ALL_ASSOCIABLE_EXTENSIONS, AssocExtCategory, and optional active plugin
// decoder extensions (single source of truth).
inline std::wstring GetSupportedExtensionsFilter(
    std::span<const wchar_t* const> categoryLabels = {},
    const wchar_t* allSupportedLabel = L"All Supported Files",
    const wchar_t* allFilesLabel = L"All Files",
    std::span<const std::wstring> extraPluginExtensions = {}) {
    static constexpr std::array<const wchar_t*, static_cast<size_t>(AssocExtCategory::Count)> kDefaultCatLabels = {
        L"Standard Raster",
        L"Modern & Vector",
        L"Pro / HDR / Legacy",
        L"Camera RAW",
        L"Extended / Cinema RAW",
        L"Documents, Comics & Archives",
    };

    // Deduplicate plugin-provided extensions against built-in ALL_ASSOCIABLE_EXTENSIONS.
    // Store {offset, length} pairs while growing extraNormalizedBuf, then materialize views after growth ends.
    std::wstring extraNormalizedBuf;
    struct ExtraSlice { size_t offset; size_t len; };
    std::array<ExtraSlice, 32> extraSlices{};
    std::array<std::wstring_view, 32> extraUnique{};
    size_t extraCount = 0;
    if (!extraPluginExtensions.empty()) {
        size_t totalChars = 0;
        for (const auto& pe : extraPluginExtensions) totalChars += pe.size() + 1;
        extraNormalizedBuf.reserve(totalChars);
        for (const auto& pe : extraPluginExtensions) {
            if (pe.size() < 2 || pe[0] != L'.') continue;
            if (IsAssociableExtension(pe)) continue;
            bool dup = false;
            for (size_t k = 0; k < extraCount; ++k) {
                const std::wstring_view existing(extraNormalizedBuf.data() + extraSlices[k].offset, extraSlices[k].len);
                if (ExtEqualsIgnoreCase(existing, pe)) { dup = true; break; }
            }
            if (dup || extraCount >= extraSlices.size()) continue;
            const size_t start = extraNormalizedBuf.size();
            for (wchar_t c : pe) extraNormalizedBuf.push_back(ToLowerAscii(c));
            extraSlices[extraCount++] = { start, pe.size() };
        }
        for (size_t k = 0; k < extraCount; ++k) {
            extraUnique[k] = std::wstring_view(extraNormalizedBuf.data() + extraSlices[k].offset, extraSlices[k].len);
        }
    }

    std::wstring filter;
    filter.reserve(1792);

    auto appendFilterGroup = [&](const wchar_t* label,
                                 std::span<const std::wstring_view> exts,
                                 std::span<const std::wstring_view> extraExts = {}) {
        const size_t total = exts.size() + extraExts.size();
        if (!label || !*label || total == 0) return;
        constexpr size_t kMaxPreviewExts = 6u;
        filter.append(label);
        filter.append(L" (");
        const size_t previewCount = (std::min)(total, kMaxPreviewExts);
        for (size_t i = 0; i < previewCount; ++i) {
            if (i > 0) filter.append(L"; ");
            filter.push_back(L'*');
            filter.append(i < exts.size() ? exts[i] : extraExts[i - exts.size()]);
        }
        if (total > kMaxPreviewExts) {
            filter.append(L"; ...");
        }
        filter.push_back(L')');
        filter.push_back(L'\0');
        for (size_t i = 0; i < total; ++i) {
            if (i > 0) filter.push_back(L';');
            filter.push_back(L'*');
            filter.append(i < exts.size() ? exts[i] : extraExts[i - exts.size()]);
        }
        filter.push_back(L'\0');
    };

    const std::span<const std::wstring_view> extraSpan(extraUnique.data(), extraCount);
    appendFilterGroup((allSupportedLabel && *allSupportedLabel) ? allSupportedLabel : L"All Supported Files",
                      ALL_ASSOCIABLE_EXTENSIONS, extraSpan);

    for (size_t ci = 0; ci < static_cast<size_t>(AssocExtCategory::Count); ++ci) {
        const auto cat = static_cast<AssocExtCategory>(ci);
        const wchar_t* label = (ci < categoryLabels.size() && categoryLabels[ci] && *categoryLabels[ci])
            ? categoryLabels[ci]
            : kDefaultCatLabels[ci];
        if (cat == AssocExtCategory::Archive && !extraSpan.empty()) {
            appendFilterGroup(label, GetExtensionsByCategory(cat), extraSpan);
        } else {
            appendFilterGroup(label, GetExtensionsByCategory(cat));
        }
    }

    filter.append((allFilesLabel && *allFilesLabel) ? allFilesLabel : L"All Files");
    filter.push_back(L'\0');
    filter.append(L"*.*");
    filter.push_back(L'\0');
    filter.push_back(L'\0');

    return filter;
}

}
