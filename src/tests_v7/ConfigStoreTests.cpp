#include <gtest/gtest.h>
#include "qv_core/config_store.h"
#include "qv_pal/platform.h"
#include <windows.h>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

std::span<const uint8_t> AsBytes(std::string_view s) noexcept {
    return {reinterpret_cast<const uint8_t*>(s.data()), s.size()};
}

std::string MakeUniqueTempDirUtf8(std::string_view tag) {
    wchar_t base[MAX_PATH]{};
    const DWORD n = ::GetTempPathW(MAX_PATH, base);
    std::string dir = qv::pal::Utf16ToUtf8(
        std::u16string_view(reinterpret_cast<const char16_t*>(base), n));
    if (!dir.empty() && dir.back() != '\\' && dir.back() != '/') {
        dir.push_back('\\');
    }
    static uint32_t s_seq = 0;
    dir.append("qv7_cfg_");
    dir.append(tag);
    dir.push_back('_');
    dir.append(std::to_string(::GetCurrentProcessId()));
    dir.push_back('_');
    dir.append(std::to_string(++s_seq));

    const std::u16string wdir = qv::pal::Utf8ToUtf16(dir);
    ::CreateDirectoryW(reinterpret_cast<const wchar_t*>(wdir.c_str()), nullptr);
    return dir;
}

void RemoveTempDirRecursive(std::string_view dir_utf8) {
    const std::u16string wdir = qv::pal::Utf8ToUtf16(dir_utf8);
    const std::u16string pattern = wdir + u"\\*";
    WIN32_FIND_DATAW fd{};
    HANDLE h = ::FindFirstFileW(reinterpret_cast<const wchar_t*>(pattern.c_str()), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            const std::u16string name(reinterpret_cast<const char16_t*>(fd.cFileName));
            if (name == u"." || name == u"..") continue;
            const std::string child = std::string(dir_utf8) + "\\" + qv::pal::Utf16ToUtf8(name);
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                RemoveTempDirRecursive(child);
            } else {
                const std::u16string wchild = qv::pal::Utf8ToUtf16(child);
                ::DeleteFileW(reinterpret_cast<const wchar_t*>(wchild.c_str()));
            }
        } while (::FindNextFileW(h, &fd));
        ::FindClose(h);
    }
    ::RemoveDirectoryW(reinterpret_cast<const wchar_t*>(wdir.c_str()));
}

} // namespace

TEST(ConfigStoreTests, DefaultValuesAndNewLiquidGlassFields) {
    qv::core::ConfigStore store;
    const auto& c = store.Config();

    // New v7 Liquid Glass fields (zero v6 GeekGlass legacy keys).
    EXPECT_TRUE(c.glass_enabled);
    EXPECT_EQ(c.glass_preset, 0);
    EXPECT_FLOAT_EQ(c.glass_refraction, 1.0f);
    EXPECT_FLOAT_EQ(c.glass_dispersion, 0.25f);
    EXPECT_FLOAT_EQ(c.glass_frost, 1.0f);
    EXPECT_FLOAT_EQ(c.glass_tint_density, 1.0f);
    EXPECT_FLOAT_EQ(c.glass_specular, 1.0f);
    EXPECT_FLOAT_EQ(c.glass_shadow, 1.0f);
    EXPECT_TRUE(c.glass_animations);
    EXPECT_TRUE(c.glass_show_borders);
    EXPECT_TRUE(c.glass_ambient_dimmer);
    EXPECT_EQ(c.glass_tint_mode, 0);
    EXPECT_FLOAT_EQ(c.glass_custom_tint_r, 0.5f);
    EXPECT_FLOAT_EQ(c.glass_custom_tint_g, 0.5f);
    EXPECT_FLOAT_EQ(c.glass_custom_tint_b, 0.5f);

    // Key theme / controls / app defaults.
    EXPECT_EQ(c.theme_icon_stroke_weight, 0);
    EXPECT_TRUE(c.disable_edge_nav_in_compare);
    EXPECT_TRUE(c.single_instance);
    EXPECT_EQ(c.language_bcp47, "auto");
    EXPECT_TRUE(c.cms_enabled);
    EXPECT_TRUE(c.hdr_enabled);
    EXPECT_FLOAT_EQ(c.zoom_step, 1.15f);
    EXPECT_TRUE(store.CanSaveToDisk());
    EXPECT_EQ(store.Epoch(), 1u);
}

TEST(ConfigStoreTests, OutOfRangeClampingAndNaNGuards) {
    qv::core::ConfigStore store;
    store.Mutate(qv::core::kDomGlass | qv::core::kDomGallery | qv::core::kDomGeneral,
                 [](qv::core::AppConfig& c) {
                     c.glass_preset = 99;
                     c.glass_refraction = 5.0f;
                     c.glass_dispersion = -2.0f;
                     c.glass_frost = std::numeric_limits<float>::quiet_NaN();
                     c.glass_tint_density = std::numeric_limits<float>::infinity();
                     c.glass_specular = -1.0f;
                     c.glass_shadow = 9.0f;
                     c.glass_custom_tint_r = 2.5f;
                     c.glass_custom_tint_g = -0.3f;
                     c.glass_custom_tint_b = std::numeric_limits<float>::quiet_NaN();
                     c.theme_icon_stroke_weight = 5;
                     c.gallery_backdrop_opacity = 5; // (0, 10) -> clamps to 10
                     c.gallery_thumbnail_size = 40;  // (0, 80) -> clamps to 80
                     c.language_bcp47.clear();
                     c.window_geometry.width = 50;
                     c.window_geometry.height = 100000;
                 });

    const auto& c = store.Config();
    EXPECT_EQ(c.glass_preset, 2);
    EXPECT_FLOAT_EQ(c.glass_refraction, 1.5f);
    EXPECT_FLOAT_EQ(c.glass_dispersion, 0.0f);
    EXPECT_FLOAT_EQ(c.glass_frost, 1.0f);
    EXPECT_FLOAT_EQ(c.glass_tint_density, 1.0f);
    EXPECT_FLOAT_EQ(c.glass_specular, 0.0f);
    EXPECT_FLOAT_EQ(c.glass_shadow, 2.0f);
    EXPECT_FLOAT_EQ(c.glass_custom_tint_r, 1.0f);
    EXPECT_FLOAT_EQ(c.glass_custom_tint_g, 0.0f);
    EXPECT_FLOAT_EQ(c.glass_custom_tint_b, 0.5f);
    EXPECT_EQ(c.theme_icon_stroke_weight, 1);
    EXPECT_FLOAT_EQ(c.gallery_backdrop_opacity, 0.0f);
    EXPECT_EQ(c.gallery_thumbnail_size, 80);
    EXPECT_EQ(c.language_bcp47, "auto");
    EXPECT_EQ(c.window_geometry.width, 1280);
    EXPECT_EQ(c.window_geometry.height, 16384);
}

TEST(ConfigStoreTests, ConfigEpochAndSelectiveDomainIsolation) {
    qv::core::ConfigStore store;
    const uint64_t e0 = store.Epoch();
    const uint32_t g0 = store.DomainEpoch(qv::core::kDomGlass);
    const uint32_t t0 = store.DomainEpoch(qv::core::kDomTheme);
    const uint32_t v0 = store.DomainEpoch(qv::core::kDomView);

    store.Mutate(qv::core::kDomGlass, [](qv::core::AppConfig& c) {
        c.glass_refraction = 1.25f;
    });

    EXPECT_EQ(store.Epoch(), e0 + 1u);
    EXPECT_EQ(store.DomainEpoch(qv::core::kDomGlass), g0 + 1u);
    EXPECT_EQ(store.DomainEpoch(qv::core::kDomTheme), t0);
    EXPECT_EQ(store.DomainEpoch(qv::core::kDomView), v0);

    store.Mutate(qv::core::kDomTheme | qv::core::kDomView, [](qv::core::AppConfig& c) {
        c.theme_icon_stroke_weight = 1;
        c.zoom_step = 1.30f;
    });

    EXPECT_EQ(store.Epoch(), e0 + 2u);
    EXPECT_EQ(store.DomainEpoch(qv::core::kDomGlass), g0 + 1u);
    EXPECT_EQ(store.DomainEpoch(qv::core::kDomTheme), t0 + 1u);
    EXPECT_EQ(store.DomainEpoch(qv::core::kDomView), v0 + 1u);
}

TEST(ConfigStoreTests, FullJsonRoundTripIncludingStructuredConfigs) {
    qv::core::ConfigStore src;
    src.Mutate(qv::core::kDomAll, [](qv::core::AppConfig& c) {
        c.language_bcp47 = "zh-CN";
        c.theme_mode = 2;
        c.theme_icon_stroke_weight = 1;
        c.glass_enabled = false;
        c.glass_preset = 2;
        c.glass_refraction = 1.35f;
        c.glass_dispersion = 0.72f;
        c.glass_frost = 1.65f;
        c.glass_tint_density = 0.6f;
        c.glass_specular = 1.8f;
        c.glass_shadow = 0.4f;
        c.glass_animations = false;
        c.glass_show_borders = false;
        c.glass_ambient_dimmer = false;
        c.glass_tint_mode = 1;
        c.glass_custom_tint_r = 0.15f;
        c.glass_custom_tint_g = 0.45f;
        c.glass_custom_tint_b = 0.85f;
        c.disable_edge_nav_in_compare = false;
        c.bg_mode = 4;
        c.bg_color_rgba8 = 0x112233FFu;
        c.zoom_step = 1.25f;
        c.last_open_dir_utf8 = "D:/Photos/Test";

        c.window_geometry = {250, 180, 1600, 960, true, false};
        c.geometry_dirty = true;

        auto& m0 = c.toolbar_layouts.modes[0];
        m0.count = 4;
        m0.order[0] = 3;
        m0.order[1] = 1;
        m0.order[2] = 5;
        m0.order[3] = 2;
        m0.hidden_mask = (1ULL << 1); // NormalizePartition moves hidden ID 1 to tail

        c.context_menu_layout.top_count = 3;
        c.context_menu_layout.items.count = 3;
        c.context_menu_layout.items.order[0] = 7;
        c.context_menu_layout.items.order[1] = 2;
        c.context_menu_layout.items.order[2] = 9;
        c.context_menu_layout.items.hidden_mask = (1ULL << 2);

        c.mouse_gestures = {{1, 0, 2, 14}, {2, 1, 3, 27}};
        c.hotkey_rules = {{5, 0x46u, 1u}, {12, 0x20u, 0u}};
        c.gesture_wheel_actions4 = {1, 2, 3, 4};
        c.gesture_wheel_actions8 = {10, 11, 12, 13, 14, 15, 16, 17};
    });

    const std::string json = src.SerializeToJsonUtf8();
    ASSERT_FALSE(json.empty());
    EXPECT_NE(json.find("\"schema_version\": 1"), std::string::npos);

    qv::core::ConfigStore dst;
    ASSERT_TRUE(dst.LoadFromJsonBytes(AsBytes(json)));

    const auto& a = src.Config();
    const auto& b = dst.Config();
    EXPECT_EQ(b.language_bcp47, "zh-CN");
    EXPECT_EQ(b.theme_mode, 2);
    EXPECT_EQ(b.theme_icon_stroke_weight, 1);
    EXPECT_FALSE(b.glass_enabled);
    EXPECT_EQ(b.glass_preset, 2);
    EXPECT_NEAR(b.glass_refraction, 1.35f, 1e-4f);
    EXPECT_NEAR(b.glass_dispersion, 0.72f, 1e-4f);
    EXPECT_NEAR(b.glass_frost, 1.65f, 1e-4f);
    EXPECT_NEAR(b.glass_tint_density, 0.6f, 1e-4f);
    EXPECT_NEAR(b.glass_specular, 1.8f, 1e-4f);
    EXPECT_NEAR(b.glass_shadow, 0.4f, 1e-4f);
    EXPECT_FALSE(b.glass_animations);
    EXPECT_FALSE(b.glass_show_borders);
    EXPECT_FALSE(b.glass_ambient_dimmer);
    EXPECT_EQ(b.glass_tint_mode, 1);
    EXPECT_NEAR(b.glass_custom_tint_r, 0.15f, 1e-4f);
    EXPECT_NEAR(b.glass_custom_tint_g, 0.45f, 1e-4f);
    EXPECT_NEAR(b.glass_custom_tint_b, 0.85f, 1e-4f);
    EXPECT_FALSE(b.disable_edge_nav_in_compare);
    EXPECT_EQ(b.bg_color_rgba8, 0x112233FFu);
    EXPECT_EQ(b.last_open_dir_utf8, "D:/Photos/Test");
    EXPECT_EQ(b.window_geometry, a.window_geometry);
    EXPECT_EQ(b.toolbar_layouts, a.toolbar_layouts);
    EXPECT_EQ(b.context_menu_layout, a.context_menu_layout);
    EXPECT_EQ(b.mouse_gestures, a.mouse_gestures);
    EXPECT_EQ(b.hotkey_rules, a.hotkey_rules);
    EXPECT_EQ(b.gesture_wheel_actions4, a.gesture_wheel_actions4);
    EXPECT_EQ(b.gesture_wheel_actions8, a.gesture_wheel_actions8);
    // Verify NormalizePartition moved hidden ID 1 to the end of mode 0.
    EXPECT_EQ(b.toolbar_layouts.modes[0].order[3], 1u);
}

TEST(ConfigStoreTests, MalformedJsonGracefullyFallsBackToDefaults) {
    qv::core::ConfigStore store;
    EXPECT_FALSE(store.LoadFromJsonBytes({}));
    EXPECT_FALSE(store.LoadFromJsonBytes(AsBytes("{truncated")));
    EXPECT_FALSE(store.LoadFromJsonBytes(AsBytes("[1, 2, 3]")));
    EXPECT_EQ(store.Config().language_bcp47, "auto");
    EXPECT_TRUE(store.Config().glass_enabled);

    // Valid JSON with wrong field types should ignore bad fields and keep valid ones.
    const std::string mixed = R"({
        "schema_version": 1,
        "glass": { "refraction": "not_a_number", "preset": 1 },
        "general": { "single_instance": false }
    })";
    ASSERT_TRUE(store.LoadFromJsonBytes(AsBytes(mixed)));
    EXPECT_FLOAT_EQ(store.Config().glass_refraction, 1.0f);
    EXPECT_EQ(store.Config().glass_preset, 1);
    EXPECT_FALSE(store.Config().single_instance);
}

TEST(ConfigStoreTests, Contract1WindowGeometryAntiClobber) {
    qv::core::ConfigStore disk_store;
    disk_store.Mutate(qv::core::kDomLocal, [](qv::core::AppConfig& c) {
        c.window_geometry = {400, 300, 1920, 1080, true, false};
    });
    const std::string disk_json = disk_store.SerializeToJsonUtf8();

    qv::core::ConfigStore mem_store;
    mem_store.Mutate(qv::core::kDomGlass, [](qv::core::AppConfig& c) {
        c.glass_refraction = 1.4f;
        c.window_geometry = {10, 20, 800, 600, false, false};
        c.geometry_dirty = false;
    });

    // geometry_dirty == false -> must preserve disk window_geometry.
    const std::string merged = mem_store.SerializeMergedWithDiskJson(AsBytes(disk_json));
    qv::core::ConfigStore reloaded;
    ASSERT_TRUE(reloaded.LoadFromJsonBytes(AsBytes(merged)));
    EXPECT_NEAR(reloaded.Config().glass_refraction, 1.4f, 1e-4f);
    EXPECT_EQ(reloaded.Config().window_geometry, disk_store.Config().window_geometry);

    // geometry_dirty == true -> must overwrite disk window_geometry with memory value.
    mem_store.Config().geometry_dirty = true;
    const std::string overwritten = mem_store.SerializeMergedWithDiskJson(AsBytes(disk_json));
    ASSERT_TRUE(reloaded.LoadFromJsonBytes(AsBytes(overwritten)));
    EXPECT_EQ(reloaded.Config().window_geometry, mem_store.Config().window_geometry);
}

TEST(ConfigStoreTests, Contract2PortableImportIsolationAndMsixInvariants) {
    qv::core::ConfigStore exporter;
    exporter.Mutate(qv::core::kDomAll, [](qv::core::AppConfig& c) {
        c.glass_dispersion = 0.88f;
        c.language_bcp47 = "ja-JP";
        c.last_open_dir_utf8 = "C:/Secret/LocalDir"; // Local
        c.window_geometry = {50, 60, 1440, 900, false, true}; // Local
        c.portable_mode = true; // Local
    });

    const std::string portable_json = exporter.ExportPortableJsonUtf8();
    EXPECT_EQ(portable_json.find("\"window_geometry\""), std::string::npos);
    EXPECT_EQ(portable_json.find("\"last_open_dir\""), std::string::npos);

    // Craft a malicious import JSON that also injects Local fields.
    const std::string injected_import = R"({
        "schema_version": 1,
        "general": { "language": "fr-FR", "check_updates": true },
        "glass": { "dispersion": 0.66 },
        "local": {
            "portable_mode": true,
            "last_open_dir": "X:/Injected",
            "window_geometry": { "x": 1, "y": 2, "width": 500, "height": 500 }
        }
    })";

    qv::core::ConfigStore msix_host;
    msix_host.Mutate(qv::core::kDomLocal, [](qv::core::AppConfig& c) {
        c.msix_packaged = true;
        c.last_open_dir_utf8 = "D:/KeepMe";
        c.window_geometry = {320, 240, 1280, 720, false, false};
    });
    ASSERT_TRUE(msix_host.ImportPortableJson(AsBytes(injected_import)));

    // Portable fields imported:
    EXPECT_EQ(msix_host.Config().language_bcp47, "fr-FR");
    EXPECT_NEAR(msix_host.Config().glass_dispersion, 0.66f, 1e-4f);
    // Local fields strictly preserved:
    EXPECT_EQ(msix_host.Config().last_open_dir_utf8, "D:/KeepMe");
    EXPECT_EQ(msix_host.Config().window_geometry.x, 320);
    // MSIX invariants strictly locked:
    EXPECT_FALSE(msix_host.Config().portable_mode);
    EXPECT_FALSE(msix_host.Config().check_updates);

    // Portable mode invariant: file_assoc_auto_repair forced false.
    qv::core::ConfigStore portable_host;
    portable_host.Mutate(qv::core::kDomLocal | qv::core::kDomGeneral, [](qv::core::AppConfig& c) {
        c.msix_packaged = false;
        c.portable_mode = true;
        c.file_assoc_auto_repair = true;
    });
    EXPECT_TRUE(portable_host.Config().portable_mode);
    EXPECT_FALSE(portable_host.Config().file_assoc_auto_repair);
}

TEST(ConfigStoreTests, Contract3BenchModeBlocksDiskSave) {
    qv::core::ConfigStore store;
    EXPECT_TRUE(store.CanSaveToDisk());
    store.SetBenchMode(true);
    EXPECT_TRUE(store.IsBenchMode());
    EXPECT_FALSE(store.CanSaveToDisk());
    store.SetBenchMode(false);
    EXPECT_TRUE(store.CanSaveToDisk());
}

TEST(ConfigStoreTests, PalWriteFileAtomicAndConfigPathResolution) {
    const std::string tmp_dir = MakeUniqueTempDirUtf8("atomic");
    const std::string nested_cfg = tmp_dir + "\\nested\\sub\\config.json";

    const std::string v1 = R"({"schema_version":1,"glass":{"preset":0}})";
    ASSERT_TRUE(qv::pal::WriteFileAtomic(nested_cfg, AsBytes(v1)));

    std::vector<uint8_t> read_back;
    ASSERT_TRUE(qv::pal::ReadWholeFileBytes(nested_cfg, read_back));
    EXPECT_EQ(std::string(read_back.begin(), read_back.end()), v1);

    // Atomic overwrite replacement.
    const std::string v2 = R"({"schema_version":1,"glass":{"preset":2}})";
    ASSERT_TRUE(qv::pal::WriteFileAtomic(nested_cfg, AsBytes(v2)));
    read_back.clear();
    ASSERT_TRUE(qv::pal::ReadWholeFileBytes(nested_cfg, read_back));
    EXPECT_EQ(std::string(read_back.begin(), read_back.end()), v2);

    // Verify zero leftover .tmp.* files in target directory.
    const std::u16string pattern = qv::pal::Utf8ToUtf16(tmp_dir + "\\nested\\sub\\*.tmp.*");
    WIN32_FIND_DATAW fd{};
    HANDLE h = ::FindFirstFileW(reinterpret_cast<const wchar_t*>(pattern.c_str()), &fd);
    EXPECT_EQ(h, INVALID_HANDLE_VALUE);
    if (h != INVALID_HANDLE_VALUE) {
        ::FindClose(h);
    }

    // Portable config.json detection vs MSIX isolation.
    const std::string portable_cfg = tmp_dir + "\\config.json";
    ASSERT_TRUE(qv::pal::WriteFileAtomic(portable_cfg, AsBytes(v2)));

    bool is_portable = false;
    const std::string resolved_portable =
        qv::pal::ResolveConfigJsonPathUtf8(false, tmp_dir, &is_portable);
    EXPECT_TRUE(is_portable);
    EXPECT_EQ(resolved_portable, portable_cfg);

    bool is_portable_msix = true;
    const std::string resolved_msix =
        qv::pal::ResolveConfigJsonPathUtf8(true, tmp_dir, &is_portable_msix);
    EXPECT_FALSE(is_portable_msix);
    EXPECT_NE(resolved_msix, portable_cfg);

    RemoveTempDirRecursive(tmp_dir);
}
