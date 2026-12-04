#include <gtest/gtest.h>
#include "SupportedExtensions.h"

#include <set>
#include <string>

using namespace QuickView;

// The compile-time behavior is already pinned by the static_asserts in
// SupportedExtensions.h; these tests cover list integrity and runtime edges.

TEST(SupportedExtensionsTest, NoDuplicateExtensionsAcrossSegments) {
    // Every extension must appear exactly once across SUPPORTED + EXTENDED_RAW
    // (single source of truth: segments must not overlap).
    std::set<std::wstring> seen;
    for (const auto& e : SUPPORTED_EXTENSIONS) {
        EXPECT_TRUE(seen.insert(std::wstring(e)).second)
            << "duplicate in SUPPORTED_EXTENSIONS: " << std::string(e.begin(), e.end());
    }
    for (const auto& e : detail::EXTENDED_RAW_EXTENSIONS) {
        EXPECT_TRUE(seen.insert(std::wstring(e)).second)
            << "extended RAW ext duplicates a supported ext: " << std::string(e.begin(), e.end());
    }
}

TEST(SupportedExtensionsTest, AllListedExtensionsAreLowercaseWithDot) {
    auto check = [](std::wstring_view e) {
        ASSERT_GE(e.size(), 2u);
        EXPECT_EQ(e[0], L'.');
        for (wchar_t c : e.substr(1)) {
            EXPECT_TRUE((c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9'));
        }
    };
    for (const auto& e : SUPPORTED_EXTENSIONS) check(e);
    for (const auto& e : RAW_EXTENSIONS) check(e);
}

TEST(SupportedExtensionsTest, EveryBrowsableRawIsClassifiedAsRaw) {
    // Regression guard for the .crw class of bug: anything QuickView browses
    // as camera RAW must also classify as RAW.
    for (const auto& e : detail::CAMERA_RAW_EXTENSIONS) {
        EXPECT_TRUE(IsRawExtension(e)) << std::string(e.begin(), e.end());
    }
}

TEST(SupportedExtensionsTest, IsRawExtensionCases) {
    EXPECT_TRUE(IsRawExtension(L".crw"));  // was missing from the old IsRawFile
    EXPECT_TRUE(IsRawExtension(L".cr3"));
    EXPECT_TRUE(IsRawExtension(L".NEF"));  // case-insensitive
    EXPECT_TRUE(IsRawExtension(L".braw")); // extended (non-browsable) RAW
    EXPECT_FALSE(IsRawExtension(L".jpg"));
    EXPECT_FALSE(IsRawExtension(L".tif")); // TIFF is deliberately not RAW
    EXPECT_FALSE(IsRawExtension(L""));
    EXPECT_FALSE(IsRawExtension(L"arw")); // missing dot is not an extension
}

TEST(SupportedExtensionsTest, ExtensionOfEdgeCases) {
    EXPECT_EQ(ExtensionOf(L"C:\\photos\\IMG_0001.NEF"), L".NEF");
    EXPECT_EQ(ExtensionOf(L"IMG_0001.jpg"), L".jpg");
    EXPECT_EQ(ExtensionOf(L"noextension"), L"");
    EXPECT_EQ(ExtensionOf(L""), L"");
    EXPECT_EQ(ExtensionOf(L"C:\\dir.raw\\readme"), L"");          // dot only in directory
    EXPECT_EQ(ExtensionOf(L"C:\\a\\manga.cbz|12|page01.png"), L".png"); // VFS virtual path
    EXPECT_EQ(ExtensionOf(L".arw"), L".arw");                     // bare dotfile
    EXPECT_EQ(ExtensionOf(L"photo.bak.jpg"), L".jpg");            // last dot wins
}

TEST(SupportedExtensionsTest, IsRawPathCases) {
    EXPECT_TRUE(IsRawPath(L"C:\\Photos\\IMG_0001.NEF"));
    EXPECT_TRUE(IsRawPath(L"C:\\Photos\\img_0001.cr3"));
    EXPECT_FALSE(IsRawPath(L"C:\\Photos\\IMG_0001.JPG"));
    EXPECT_FALSE(IsRawPath(L"C:\\dir.nef\\file"));
}

TEST(SupportedExtensionsTest, HeifAndArchiveHelpers) {
    EXPECT_TRUE(IsHeifExtension(L".heic"));
    EXPECT_TRUE(IsHeifExtension(L".HIF"));
    EXPECT_FALSE(IsHeifExtension(L".jpg"));
    EXPECT_TRUE(IsHeifPath(L"C:\\x\\IMG_1234.HEIC"));

    EXPECT_TRUE(IsArchiveExtension(L".cbz"));
    EXPECT_TRUE(IsArchivePath(L"C:\\comics\\manga.CBZ"));
    EXPECT_FALSE(IsArchivePath(L"C:\\comics\\page.png"));
}

TEST(SupportedExtensionsTest, PlaylistImageExcludesArchives) {
    EXPECT_TRUE(IsSupportedExtension(L".JPG"));
    EXPECT_TRUE(IsSupportedExtension(L".zip"));
    EXPECT_TRUE(IsPlaylistImageExtension(L".jpg"));
    EXPECT_TRUE(IsPlaylistImageExtension(L".CR3"));
    EXPECT_FALSE(IsPlaylistImageExtension(L".zip"));
    EXPECT_FALSE(IsPlaylistImageExtension(L".cbz"));
    EXPECT_FALSE(IsPlaylistImageExtension(L".txt"));
}

TEST(SupportedExtensionsTest, RenderedPairWhitelist) {
    // Camera-rendered stills that may pair with a RAW
    EXPECT_TRUE(IsRenderedPairExtension(L".jpg"));
    EXPECT_TRUE(IsRenderedPairExtension(L".JPEG"));
    EXPECT_TRUE(IsRenderedPairExtension(L".hif"));  // Canon/Nikon/Sony/Fuji HEIF
    EXPECT_TRUE(IsRenderedPairExtension(L".heic")); // Apple / newer Panasonic
    EXPECT_TRUE(IsRenderedPairExtension(L".heif"));
    // Never pair a RAW behind these
    EXPECT_FALSE(IsRenderedPairExtension(L".png"));  // not camera-written beside a RAW
    EXPECT_FALSE(IsRenderedPairExtension(L".psd"));  // edit
    EXPECT_FALSE(IsRenderedPairExtension(L".tif"));  // RAW-derived export
    EXPECT_FALSE(IsRenderedPairExtension(L".svg"));
    EXPECT_FALSE(IsRenderedPairExtension(L".dng"));  // RAW itself
    // Every whitelist entry must be a browsable supported extension
    for (const auto& e : RENDERED_PAIR_EXTENSIONS) {
        bool supported = false;
        for (const auto& s : SUPPORTED_EXTENSIONS) supported |= (e == s);
        EXPECT_TRUE(supported) << std::string(e.begin(), e.end());
        EXPECT_FALSE(IsRawExtension(e));
    }
}

TEST(SupportedExtensionsTest, FilterStringIsWellFormed) {
    const std::wstring filter = GetSupportedExtensionsFilter();
    EXPECT_NE(filter.find(L"*.jpg"), std::wstring::npos);
    EXPECT_NE(filter.find(L"*.crw"), std::wstring::npos);
    EXPECT_NE(filter.find(L"*.rar"), std::wstring::npos);
    EXPECT_NE(filter.find(L"*.wmf"), std::wstring::npos);
    EXPECT_NE(filter.find(L"*.emf"), std::wstring::npos);
    EXPECT_NE(filter.find(L"*.wmz"), std::wstring::npos);
    EXPECT_NE(filter.find(L"*.emz"), std::wstring::npos);
    EXPECT_NE(filter.find(L"*.pdf"), std::wstring::npos);
    EXPECT_NE(filter.find(L"*.ai"), std::wstring::npos);
    EXPECT_NE(filter.find(L"*.braw"), std::wstring::npos);
    EXPECT_NE(filter.find(L"All Supported Files (*.jpg; "), std::wstring::npos);
    EXPECT_NE(filter.find(L"Standard Raster (*.jpg; "), std::wstring::npos);
    EXPECT_NE(filter.find(L"Camera RAW (*.arw; "), std::wstring::npos);
    EXPECT_NE(filter.find(L"; ...)"), std::wstring::npos);
    EXPECT_NE(filter.find(L"Documents, Comics & Archives (*.cbz; "), std::wstring::npos);
    ASSERT_GE(filter.size(), 2u);
    EXPECT_EQ(filter[filter.size() - 1], L'\0');
    EXPECT_EQ(filter[filter.size() - 2], L'\0');

    const wchar_t* customLabels[static_cast<size_t>(AssocExtCategory::Count)] = {
        L"CustomStd", L"CustomMod", L"CustomPro", L"CustomRaw", L"CustomExtRaw", L"CustomDoc"
    };
    const std::wstring customFilter = GetSupportedExtensionsFilter(customLabels, L"CustomAll", L"CustomAny");
    EXPECT_NE(customFilter.find(L"CustomAll (*.jpg; "), std::wstring::npos);
    EXPECT_NE(customFilter.find(L"CustomStd (*.jpg; "), std::wstring::npos);
    EXPECT_NE(customFilter.find(L"CustomRaw (*.arw; "), std::wstring::npos);
    EXPECT_NE(customFilter.find(L"CustomDoc (*.cbz; "), std::wstring::npos);
    EXPECT_NE(customFilter.find(L"CustomAny"), std::wstring::npos);
    EXPECT_EQ(customFilter.find(L"Standard Raster"), std::wstring::npos);

    // Extra plugin extensions merge into All Supported & Documents/Archives with deduplication
    const std::wstring pluginExts[] = { L".epub", L".MOBI", L".pdf", L".epub" };
    const std::wstring withPlugins = GetSupportedExtensionsFilter(
        customLabels, L"CustomAll", L"CustomAny", pluginExts);
    EXPECT_NE(withPlugins.find(L"*.epub"), std::wstring::npos);
    EXPECT_NE(withPlugins.find(L"*.mobi"), std::wstring::npos);
    // Built-in .pdf should not be duplicated in the All Supported pattern
    const size_t firstPdf = withPlugins.find(L"*.pdf");
    ASSERT_NE(firstPdf, std::wstring::npos);
    const size_t firstNullAfterAll = withPlugins.find(L'\0', firstPdf);
    EXPECT_EQ(withPlugins.find(L"*.pdf", firstPdf + 5), withPlugins.find(L"*.pdf", firstNullAfterAll + 1));
}

TEST(SupportedExtensionsTest, ShellThumbGroupsAreDisjointAndCoverAllEligibleFormats) {
    std::set<std::wstring> covered;
    auto addGroup = [&](auto span) {
        for (const auto& e : span) {
            EXPECT_TRUE(IsAssociableExtension(e)) << std::string(e.begin(), e.end());
            EXPECT_TRUE(covered.insert(std::wstring(e)).second)
                << "duplicate shell thumb ext: " << std::string(e.begin(), e.end());
        }
    };
    addGroup(SHELL_THUMB_MODERN_EXTENSIONS);
    addGroup(SHELL_THUMB_PRO_EXTENSIONS);
    addGroup(SHELL_THUMB_RAW_EXTENSIONS);
    addGroup(SHELL_THUMB_COMIC_EXTENSIONS);
    addGroup(SHELL_THUMB_STANDARD_EXTENSIONS);
    addGroup(SHELL_THUMB_DOCUMENT_EXTENSIONS);

    // Explicitly verify newly requested formats are covered in default-enabled groups
    EXPECT_TRUE(covered.count(L".ani") == 1u);
    EXPECT_TRUE(covered.count(L".eps") == 1u);
    EXPECT_TRUE(covered.count(L".dds") == 1u);
    EXPECT_TRUE(covered.count(L".hdp") == 1u);
    EXPECT_TRUE(covered.count(L".ai") == 1u);
    EXPECT_TRUE(covered.count(L".mfw") == 1u);
    EXPECT_TRUE(covered.count(L".iiq") == 1u);
    EXPECT_TRUE(covered.count(L".fff") == 1u);
    EXPECT_TRUE(covered.count(L".ptx") == 1u);
    EXPECT_TRUE(covered.count(L".srf") == 1u);

    // The only associable formats intentionally excluded from Shell thumbnails are
    // generic archives (.zip/.rar) and cinema/generic EXTENDED_RAW_EXTENSIONS.
    std::set<std::wstring> expectedExcluded = { L".zip", L".rar" };
    for (const auto& e : detail::EXTENDED_RAW_EXTENSIONS) {
        expectedExcluded.insert(std::wstring(e));
    }

    for (const auto& e : ALL_ASSOCIABLE_EXTENSIONS) {
        const std::wstring s(e);
        if (expectedExcluded.count(s)) {
            EXPECT_FALSE(covered.count(s)) << "should not register shell thumb for: " << std::string(e.begin(), e.end());
        } else {
            EXPECT_TRUE(covered.count(s)) << "missing from shell thumb groups: " << std::string(e.begin(), e.end());
        }
    }
}
