#include "qv_core/str_util.h"
#include "qv_core/supported_extensions.h"
#include "qv_pal/platform.h"
#include <gtest/gtest.h>

namespace {

TEST(StrUtilAndExtTests, NaturalCompareOrdersDigitsNumerically) {
    EXPECT_LT(qv::core::NaturalCompareUtf8("img2.jpg", "img10.jpg"), 0);
    EXPECT_GT(qv::core::NaturalCompareUtf8("IMG10.JPG", "img2.jpg"), 0);
    EXPECT_EQ(qv::core::NaturalCompareUtf8("Photo_01.png", "photo_01.PNG"), 0);
    EXPECT_LT(qv::core::NaturalCompareUtf8("a1b2", "a1b10"), 0);
}

TEST(StrUtilAndExtTests, SupportedExtensionTablesMatchContractCounts) {
    // 13 std + 9 web/modern + 27 pro/legacy + 39 camera raw + 4 archive = 92
    EXPECT_EQ(qv::core::kSupportedExtensions.size(), 92u);
    // 39 camera raw + 5 extended raw = 44
    EXPECT_EQ(qv::core::kRawExtensions.size(), 44u);
    EXPECT_EQ(qv::core::kArchiveExtensions.size(), 4u);
    EXPECT_EQ(qv::core::kDocumentExtensions.size(), 2u);

    EXPECT_TRUE(qv::core::IsSupportedExtension(".JXL"));
    EXPECT_TRUE(qv::core::IsRawExtension(".CR3"));
    EXPECT_TRUE(qv::core::IsArchiveExtension(".CBZ"));
    EXPECT_TRUE(qv::core::IsDocumentExtension(".PDF"));
    EXPECT_FALSE(qv::core::IsSupportedExtension(".pdf"));
    EXPECT_TRUE(qv::core::IsAssociableExtension(".pdf"));
    EXPECT_EQ(qv::core::ExtractExtensionUtf8("D:\\Photos\\sample.avif"), ".avif");
}

TEST(StrUtilAndExtTests, Win32Utf8RoundTripPreservesCjkAndEmoji) {
    const std::string original = "D:/图库/测试_QuickView_🚀.jxl";
    const std::u16string wide = qv::pal::Utf8ToUtf16(original);
    const std::string back = qv::pal::Utf16ToUtf8(wide);
    EXPECT_EQ(back, original);
}

} // namespace
