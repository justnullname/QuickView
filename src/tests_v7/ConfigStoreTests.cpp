#include "qv_core/config_store.h"
#include <gtest/gtest.h>
#include <cstdint>
#include <string>
#include <vector>

namespace {

std::vector<uint8_t> ToBytes(std::string_view s) {
    return std::vector<uint8_t>(s.begin(), s.end());
}

std::vector<uint8_t> ToUtf16LeWithBom(std::u16string_view s) {
    std::vector<uint8_t> out;
    out.push_back(0xFFu);
    out.push_back(0xFEu);
    for (char16_t ch : s) {
        out.push_back(static_cast<uint8_t>(ch & 0xFFu));
        out.push_back(static_cast<uint8_t>((ch >> 8) & 0xFFu));
    }
    return out;
}

TEST(ConfigStoreTests, SinglePassUtf8AndBomParse) {
    const std::string ini =
        "\xEF\xBB\xBF"
        "; comment line\n"
        "[Window]\n"
        "X = 250\n"
        "Y = 180\n"
        "Width = 1600\n"
        "Height = 900\n"
        "Maximized = 1\n"
        "[General]\n"
        "SingleInstance = false\n"
        "GlassEnabled = true\n"
        "BgColor = 0xFF202020\n"
        "ZoomStep = 1.25\n"
        "Language = zh-CN\n";

    qv::core::ConfigStore store;
    ASSERT_TRUE(store.LoadFromIniBytes(ToBytes(ini)));

    const auto& c = store.Config();
    EXPECT_EQ(c.window_geometry.x, 250);
    EXPECT_EQ(c.window_geometry.y, 180);
    EXPECT_EQ(c.window_geometry.width, 1600);
    EXPECT_EQ(c.window_geometry.height, 900);
    EXPECT_TRUE(c.window_geometry.maximized);
    EXPECT_FALSE(c.single_instance);
    EXPECT_TRUE(c.glass_enabled);
    EXPECT_EQ(c.bg_color_rgba8, 0xFF202020u);
    EXPECT_FLOAT_EQ(c.zoom_step, 1.25f);
    EXPECT_EQ(c.language_bcp47, "zh-CN");
}

TEST(ConfigStoreTests, Utf16LeBomCompatibility) {
    const std::u16string ini16 =
        u"[Window]\r\nWidth=1440\r\nHeight=960\r\n"
        u"[General]\r\nLanguage=ja-JP\r\nHdrEnabled=0\r\n";

    qv::core::ConfigStore store;
    ASSERT_TRUE(store.LoadFromIniBytes(ToUtf16LeWithBom(ini16)));
    EXPECT_EQ(store.Config().window_geometry.width, 1440);
    EXPECT_EQ(store.Config().window_geometry.height, 960);
    EXPECT_EQ(store.Config().language_bcp47, "ja-JP");
    EXPECT_FALSE(store.Config().hdr_enabled);
}

TEST(ConfigStoreTests, DiskGeometryReadBackNotClobberedWhenClean) {
    // Contract 06#1: Saving non-geometry preference preserves disk window geometry.
    const std::string disk_ini =
        "[Window]\nX=400\nY=300\nWidth=1920\nHeight=1080\nMaximized=1\n"
        "[General]\nGlassEnabled=1\n";

    qv::core::ConfigStore store;
    store.Config().window_geometry = {10, 20, 800, 600, false};
    store.Config().geometry_dirty = false;
    store.Config().glass_enabled = false;

    const std::string merged = store.SerializeMergedWithDiskIni(ToBytes(disk_ini));

    qv::core::ConfigStore reloaded;
    ASSERT_TRUE(reloaded.LoadFromIniBytes(ToBytes(merged)));
    EXPECT_EQ(reloaded.Config().window_geometry.x, 400);
    EXPECT_EQ(reloaded.Config().window_geometry.width, 1920);
    EXPECT_TRUE(reloaded.Config().window_geometry.maximized);
    EXPECT_FALSE(reloaded.Config().glass_enabled);

    // When geometry_dirty is true, local geometry overwrites disk geometry.
    store.Config().geometry_dirty = true;
    const std::string dirty_out = store.SerializeMergedWithDiskIni(ToBytes(disk_ini));
    qv::core::ConfigStore reloaded_dirty;
    ASSERT_TRUE(reloaded_dirty.LoadFromIniBytes(ToBytes(dirty_out)));
    EXPECT_EQ(reloaded_dirty.Config().window_geometry.x, 10);
    EXPECT_EQ(reloaded_dirty.Config().window_geometry.width, 800);
}

TEST(ConfigStoreTests, CrossFormImportIsolatesLocalFields) {
    // Contract 06#2: Importing config must NOT overwrite window geometry, LastOpenDir, or Portable/MSIX flags.
    qv::core::ConfigStore store;
    store.Config().window_geometry = {50, 60, 1200, 700, false};
    store.Config().last_open_dir_utf8 = "D:/MyPhotos";
    store.Config().portable_mode = true;
    store.Config().msix_packaged = false;
    store.Config().theme_mode = 1;

    const std::string foreign_ini =
        "[Window]\nX=999\nY=888\nWidth=3840\nHeight=2160\nMaximized=1\n"
        "[Local]\nLastOpenDir=C:/OtherMachine\nPortableMode=0\nMsixPackaged=1\n"
        "[General]\nThemeMode=2\nGlassEnabled=0\nLanguage=de-DE\n";

    ASSERT_TRUE(store.ImportPortablePreferences(ToBytes(foreign_ini)));
    // Local fields remain untouched:
    EXPECT_EQ(store.Config().window_geometry.x, 50);
    EXPECT_EQ(store.Config().window_geometry.width, 1200);
    EXPECT_EQ(store.Config().last_open_dir_utf8, "D:/MyPhotos");
    EXPECT_TRUE(store.Config().portable_mode);
    EXPECT_FALSE(store.Config().msix_packaged);
    // Portable user preferences are imported:
    EXPECT_EQ(store.Config().theme_mode, 2u);
    EXPECT_FALSE(store.Config().glass_enabled);
    EXPECT_EQ(store.Config().language_bcp47, "de-DE");
}

TEST(ConfigStoreTests, BenchModeForbidsDiskSave) {
    // Contract 06#3
    qv::core::ConfigStore store;
    EXPECT_TRUE(store.CanSaveToDisk());
    store.SetBenchMode(true);
    EXPECT_TRUE(store.IsBenchMode());
    EXPECT_FALSE(store.CanSaveToDisk());
}

} // namespace
