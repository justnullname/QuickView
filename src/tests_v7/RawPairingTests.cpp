#include <gtest/gtest.h>
#include "qv_core/raw_pairing.h"
#include <string>
#include <vector>

namespace {

qv::core::NavItem MakeItem(const char* full_path, const char* ext_lower, uint64_t exif_ts = 0u) {
    qv::core::NavItem it{};
    it.full_path_utf8 = full_path;
    it.ext_lower = ext_lower;
    it.exif_timestamp = exif_ts;
    return it;
}

TEST(RawPairingTests, StrictAndRelaxedCaptureTimeVerification) {
    const std::vector<qv::core::NavItem> items = {
        MakeItem("D:/Photos/IMG_0001.JPG", ".jpg", 1000u),
        MakeItem("D:/Photos/IMG_0001.CR2", ".cr2", 1000u), // matching ts
        MakeItem("D:/Photos/IMG_0002.JPG", ".jpg", 2000u),
        MakeItem("D:/Photos/IMG_0002.CR2", ".cr2", 9999u), // mismatching ts
        MakeItem("D:/Photos/IMG_0003.JPG", ".jpg", 3000u),
        MakeItem("D:/Photos/IMG_0003.CR2", ".cr2", 0u),    // missing RAW ts
    };

    // Relaxed: folds 0001 (match) and 0003 (missing ts), unfolds 0002 (disagree).
    {
        auto pol = qv::core::RawPairingPolicy::Default();
        pol.verify_mode = qv::core::PairVerifyMode::Relaxed;
        auto res = qv::core::ApplyRawJpegPairing(items, pol);
        EXPECT_EQ(res.pairs.size(), 2u);
        EXPECT_EQ(res.visible_items.size(), 4u);
        EXPECT_EQ(res.ResolveFoldedRawToRendered("D:/Photos/IMG_0001.CR2"), "D:/Photos/IMG_0001.JPG");
        EXPECT_EQ(res.ResolveFoldedRawToRendered("D:/Photos/IMG_0003.CR2"), "D:/Photos/IMG_0003.JPG");
        EXPECT_TRUE(res.ResolveFoldedRawToRendered("D:/Photos/IMG_0002.CR2").empty());
        const auto* p = res.FindPairForRendered("D:/Photos/IMG_0001.JPG");
        ASSERT_NE(p, nullptr);
        EXPECT_EQ(p->raw_ext_badge, "+CR2");
    }

    // Strict: folds ONLY 0001 (both present and equal).
    {
        auto pol = qv::core::RawPairingPolicy::Default();
        pol.verify_mode = qv::core::PairVerifyMode::Strict;
        auto res = qv::core::ApplyRawJpegPairing(items, pol);
        EXPECT_EQ(res.pairs.size(), 1u);
        EXPECT_EQ(res.visible_items.size(), 5u);
        EXPECT_EQ(res.ResolveFoldedRawToRendered("D:/Photos/IMG_0001.CR2"), "D:/Photos/IMG_0001.JPG");
    }

    // FilenameOnly: folds all 3.
    {
        auto pol = qv::core::RawPairingPolicy::Default();
        pol.verify_mode = qv::core::PairVerifyMode::FilenameOnly;
        auto res = qv::core::ApplyRawJpegPairing(items, pol);
        EXPECT_EQ(res.pairs.size(), 3u);
        EXPECT_EQ(res.visible_items.size(), 3u);
    }
}

TEST(RawPairingTests, MultiMatchPoliciesArchiveDisableAndShortNameGuard) {
    // 1. Multi-match: PriorityBest picks .jpg over .heic; StrictSingle leaves unfolded.
    {
        const std::vector<qv::core::NavItem> multi = {
            MakeItem("D:/Photos/DSC0001.HEIC", ".heic"),
            MakeItem("D:/Photos/DSC0001.JPG", ".jpg"),
            MakeItem("D:/Photos/DSC0001.ARW", ".arw"),
        };
        auto best_pol = qv::core::RawPairingPolicy::FromExtensionCsv(".jpg,.heic",
            qv::core::PairVerifyMode::FilenameOnly, qv::core::PairMultiMatchMode::PriorityBest);
        auto best_res = qv::core::ApplyRawJpegPairing(multi, best_pol);
        ASSERT_EQ(best_res.pairs.size(), 1u);
        EXPECT_EQ(best_res.pairs[0].rendered_path_utf8, "D:/Photos/DSC0001.JPG");

        auto strict_pol = best_pol;
        strict_pol.multi_match = qv::core::PairMultiMatchMode::StrictSingle;
        auto strict_res = qv::core::ApplyRawJpegPairing(multi, strict_pol);
        EXPECT_TRUE(strict_res.pairs.empty());
        EXPECT_EQ(strict_res.visible_items.size(), 3u);
    }

    // 2. Archive virtual paths MUST NOT be paired.
    {
        const std::vector<qv::core::NavItem> arc_items = {
            MakeItem("D:/pack.zip|0|IMG_0001.JPG", ".jpg"),
            MakeItem("D:/pack.zip|1|IMG_0001.CR2", ".cr2"),
        };
        auto res = qv::core::ApplyRawJpegPairing(arc_items, qv::core::RawPairingPolicy::Default());
        EXPECT_TRUE(res.pairs.empty());
        EXPECT_EQ(res.visible_items.size(), 2u);
    }

    // 3. Audit 01 #19: 8.3 short-name / prefix-similar stems never collide.
    {
        const std::vector<qv::core::NavItem> short_items = {
            MakeItem("D:/Photos/IMG_00~1.JPG", ".jpg"),
            MakeItem("D:/Photos/IMG_0001.CR2", ".cr2"),
            MakeItem("D:/Photos/IMG_0001_edit.JPG", ".jpg"),
        };
        auto res = qv::core::ApplyRawJpegPairing(short_items, qv::core::RawPairingPolicy::Default());
        EXPECT_TRUE(res.pairs.empty());
        EXPECT_EQ(res.visible_items.size(), 3u);
    }
}

} // namespace
