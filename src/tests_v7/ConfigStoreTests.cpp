#include <gtest/gtest.h>
#include "qv_core/config_store.h"
#include "qv_core/hotkey_table.h"
#include "qv_core/mouse_gesture_table.h"
#include "qv_pal/platform.h"
#include "viewer_config_bridge.h"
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
        m0.order = {
            "core.transform.rotate_right",
            "core.nav.next",
            "core.toolbar.separator",
            "core.view.zoom_100",
            "ext.ocr.capture"
        };
        m0.hidden = {"core.nav.next"}; // NormalizePartition moves hidden ID to tail

        c.context_menu_layout.top_count = 3;
        c.context_menu_layout.items.order = {"core.view.gallery", "core.transform.rotate_left", "core.view.minimap"};
        c.context_menu_layout.items.hidden = {"core.transform.rotate_left"};

        c.mouse_gestures = {{1, 0, 2, "core.view.smart_zoom"}, {2, 1, 3, "ext.ocr.capture"}};
        c.hotkey_rules = {{"core.view.fit", 0x46u, 1u}, {"core.nav.next", 0x20u, 0u}};
        c.gesture_wheel_actions4 = {"core.nav.prev", "core.nav.next", "core.view.zoom_100", "core.view.fit"};
        c.gesture_wheel_actions8 = {
            "core.nav.prev", "core.nav.next", "core.view.zoom_100", "core.view.fit",
            "core.transform.rotate_left", "core.transform.rotate_right", "core.view.info", "ext.ocr.capture"
        };
    });

    const std::string json = src.SerializeToJsonUtf8();
    ASSERT_FALSE(json.empty());
    EXPECT_NE(json.find("\"schema_version\": 1"), std::string::npos);
    EXPECT_NE(json.find("\"ext.ocr.capture\""), std::string::npos);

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
    // Verify NormalizePartition moved hidden "core.nav.next" to the end of mode 0.
    ASSERT_EQ(b.toolbar_layouts.modes[0].order.size(), 5u);
    EXPECT_EQ(b.toolbar_layouts.modes[0].order[4], "core.nav.next");
}

TEST(ConfigStoreTests, DualReadMigratesLegacyIntegerJsonAndPreservesSeparators) {
    const std::string legacy_json = R"({
        "schema_version": 1,
        "layouts": {
            "toolbar_modes": [
                { "order": [254, 5, 254, 254, 8, 254, 10, 254], "hidden_mask": 256 },
                { "order": [0, 2, 6], "hidden_mask": 1 }
            ],
            "context_menu": { "order": [7, 2, 9], "hidden_mask": 4, "top_count": 3 }
        },
        "input": {
            "mouse_gestures": [
                { "mod1": 1, "mod2": 0, "trigger": 2, "action": 1002 },
                { "mod1": 0, "mod2": 0, "trigger": 3, "action": 2016 }
            ],
            "hotkey_rules": [
                { "action": 1003, "vk": 39, "modifiers": 0 },
                { "action": 1004, "vk": 37, "modifiers": 0 }
            ],
            "gesture_wheel_4": [1004, 1003, 1002, 0],
            "gesture_wheel_8": [1004, 1003, 1002, 2016, 2104, 2105, 0, 0]
        }
    })";

    qv::core::ConfigStore store;
    ASSERT_TRUE(store.LoadFromJsonBytes(AsBytes(legacy_json)));
    const auto& c = store.Config();

    // Mode 0: leading/consecutive/trailing separators collapsed, hidden bit 8 (view.info) moved to tail.
    const auto& m0 = c.toolbar_layouts.modes[0];
    ASSERT_EQ(m0.order.size(), 4u);
    EXPECT_EQ(m0.order[0], "core.view.zoom_100");
    EXPECT_EQ(m0.order[1], "core.toolbar.separator");
    EXPECT_EQ(m0.order[2], "core.toolbar.pin");
    EXPECT_EQ(m0.order[3], "core.view.info");
    EXPECT_TRUE(m0.IsHidden("core.view.info"));

    // Mode 1: animated indices mapped and hidden bit 0 (nav.prev) partitioned to tail.
    const auto& m1 = c.toolbar_layouts.modes[1];
    ASSERT_EQ(m1.order.size(), 3u);
    EXPECT_EQ(m1.order[0], "core.anim.toggle_play");
    EXPECT_EQ(m1.order[1], "core.toolbar.pin");
    EXPECT_EQ(m1.order[2], "core.nav.prev");

    // Multiple non-consecutive separators are preserved (exempt from deduplication).
    qv::core::OrderedCommandList multi_sep{};
    multi_sep.order = {
        "core.toolbar.separator", "core.nav.prev", "core.toolbar.separator",
        "core.toolbar.separator", "core.view.zoom_100", "core.toolbar.separator",
        "core.toolbar.pin", "core.toolbar.separator"
    };
    multi_sep.NormalizePartition();
    ASSERT_EQ(multi_sep.order.size(), 5u);
    EXPECT_EQ(multi_sep.order[1], "core.toolbar.separator");
    EXPECT_EQ(multi_sep.order[3], "core.toolbar.separator");

    // Legacy integer actions migrated to canonical "core.*" strings.
    ASSERT_EQ(c.mouse_gestures.size(), 2u);
    EXPECT_EQ(c.mouse_gestures[0].action_id, "core.view.smart_zoom");
    EXPECT_EQ(c.mouse_gestures[1].action_id, "core.sys.exit");
    ASSERT_EQ(c.hotkey_rules.size(), 2u);
    EXPECT_EQ(c.hotkey_rules[0].action_id, "core.nav.next");
    EXPECT_EQ(c.hotkey_rules[1].action_id, "core.nav.prev");
    EXPECT_EQ(c.gesture_wheel_actions4[0], "core.nav.prev");
    EXPECT_EQ(c.gesture_wheel_actions4[3], "");
    EXPECT_EQ(c.gesture_wheel_actions8[4], "core.view.zoom_100");

    // Re-serializing writes canonical strings under schema_version = 1 (no hidden_mask).
    const std::string saved = store.SerializeToJsonUtf8();
    EXPECT_NE(saved.find("\"schema_version\": 1"), std::string::npos);
    EXPECT_NE(saved.find("\"core.view.smart_zoom\""), std::string::npos);
    EXPECT_EQ(saved.find("\"hidden_mask\""), std::string::npos);
}

TEST(ConfigStoreTests, MalformedJsonGracefullyFallsBackToDefaults) {
    qv::core::ConfigStore store;
    EXPECT_FALSE(store.LoadFromJsonBytes({}));
    EXPECT_FALSE(store.LoadFromJsonBytes(AsBytes("{truncated")));
    EXPECT_FALSE(store.LoadFromJsonBytes(AsBytes("[1, 2, 3]")));
    EXPECT_EQ(store.Config().language_bcp47, "auto");
    EXPECT_TRUE(store.Config().glass_enabled);

    // Default 4-way and 8-way gesture wheel arrays are pre-populated with canonical registered keys.
    EXPECT_EQ(store.Config().gesture_wheel_actions4[0], "core.view.fullscreen");
    EXPECT_EQ(store.Config().gesture_wheel_actions4[1], "core.nav.next");
    EXPECT_EQ(store.Config().gesture_wheel_actions4[2], "core.view.gallery");
    EXPECT_EQ(store.Config().gesture_wheel_actions4[3], "core.nav.prev");
    EXPECT_EQ(store.Config().gesture_wheel_actions8[0], "core.view.fullscreen");
    EXPECT_EQ(store.Config().gesture_wheel_actions8[1], "core.transform.rotate_right");
    EXPECT_EQ(store.Config().gesture_wheel_actions8[3], "core.view.zoom_100");
    EXPECT_EQ(store.Config().gesture_wheel_actions8[5], "core.view.fit");
    EXPECT_EQ(store.Config().gesture_wheel_actions8[7], "core.transform.rotate_left");

    // All-empty gesture arrays from older config.json auto-recover to defaults;
    // partial user customization preserves explicit empty slots.
    const std::string all_empty_gw = R"({"schema_version":1,"input":{"gesture_wheel_4":["","","",""],"gesture_wheel_8":["","","","","","","",""]}})";
    ASSERT_TRUE(store.LoadFromJsonBytes(AsBytes(all_empty_gw)));
    EXPECT_EQ(store.Config().gesture_wheel_actions4[0], "core.view.fullscreen");
    EXPECT_EQ(store.Config().gesture_wheel_actions8[1], "core.transform.rotate_right");

    const std::string partial_gw = R"({"schema_version":1,"input":{"gesture_wheel_4":["core.nav.prev","","",""],"gesture_wheel_8":["","","core.view.fit","","","","",""]}})";
    ASSERT_TRUE(store.LoadFromJsonBytes(AsBytes(partial_gw)));
    EXPECT_EQ(store.Config().gesture_wheel_actions4[0], "core.nav.prev");
    EXPECT_EQ(store.Config().gesture_wheel_actions4[1], "");
    EXPECT_EQ(store.Config().gesture_wheel_actions8[2], "core.view.fit");
    EXPECT_EQ(store.Config().gesture_wheel_actions8[0], "");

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

TEST(ConfigStoreTests, ViewerConfigBridgeHotReloadDebounceAndShutdownFlush) {
    const std::string tmp_dir = MakeUniqueTempDirUtf8("cfg_bridge");
    const std::string cfg_path = tmp_dir + "\\config.json";

    // Pre-seed disk config with another window's saved geometry (Contract #1 preservation test).
    {
        qv::core::ConfigStore seed;
        seed.Mutate(qv::core::kDomLocal, [](qv::core::AppConfig& c) {
            c.window_geometry = {320, 180, 1440, 900, false, false};
            c.geometry_dirty = true;
        });
        const std::string j = seed.SerializeToJsonUtf8();
        ASSERT_TRUE(qv::pal::WriteFileAtomic(cfg_path, AsBytes(j)));
    }

    qv::core::ConfigStore store;
    qv::core::SystemThemeSnapshot sys{};
    sys.system_is_dark = true;

    qv::app::ViewerConfigBridge bridge;
    bridge.Initialize(store, nullptr, nullptr, cfg_path, 1.0f,
                      true, qv::core::ThemeMode::Light, 1.0f, "ja-JP", &sys);
    EXPECT_FALSE(bridge.Palette().is_dark);
    EXPECT_TRUE(bridge.Tokens().is_cjk_locale);
    EXPECT_FLOAT_EQ(bridge.Tokens().font_body_dip, 13.0f);

    // Rapid mutations within 500ms debounce window coalesce into a single atomic disk write.
    store.Mutate(qv::core::kDomGlass, [](qv::core::AppConfig& c) { c.glass_preset = 1; });
    const auto r1 = bridge.SyncHotUpdates(1000u, 1.0f, false, &sys);
    EXPECT_TRUE(r1.tokens_changed);
    EXPECT_TRUE(r1.save_scheduled);
    EXPECT_EQ(bridge.Tokens().glass_preset, 1);
    EXPECT_FALSE(bridge.PollDebouncedSave(1400u, false));

    store.Mutate(qv::core::kDomGlass, [](qv::core::AppConfig& c) { c.glass_preset = 2; c.glass_shadow = 0.6f; });
    (void)bridge.SyncHotUpdates(1300u, 1.0f, false, &sys);
    EXPECT_FALSE(bridge.PollDebouncedSave(1700u, false));
    EXPECT_TRUE(bridge.PollDebouncedSave(1850u, false));
    EXPECT_EQ(bridge.SaveCountForTesting(), 1u);

    // Contract #1: disk geometry (320, 180, 1440, 900) preserved despite non-geometry save.
    std::vector<uint8_t> raw;
    ASSERT_TRUE(qv::pal::ReadWholeFileBytes(cfg_path, raw));
    qv::core::ConfigStore reloaded;
    ASSERT_TRUE(reloaded.LoadFromJsonBytes(raw));
    EXPECT_EQ(reloaded.Config().glass_preset, 2);
    EXPECT_NEAR(reloaded.Config().glass_shadow, 0.6f, 0.001f);
    EXPECT_EQ(reloaded.Config().window_geometry.x, 320);
    EXPECT_EQ(reloaded.Config().window_geometry.width, 1440);

    // Mutate again without waiting 500ms, then flush synchronously on shutdown.
    store.Mutate(qv::core::kDomGlass, [](qv::core::AppConfig& c) { c.glass_enabled = false; });
    EXPECT_TRUE(bridge.FlushOnShutdown(nullptr));
    EXPECT_EQ(bridge.SaveCountForTesting(), 2u);

    raw.clear();
    ASSERT_TRUE(qv::pal::ReadWholeFileBytes(cfg_path, raw));
    qv::core::ConfigStore final_cfg;
    ASSERT_TRUE(final_cfg.LoadFromJsonBytes(raw));
    EXPECT_FALSE(final_cfg.Config().glass_enabled);

    RemoveTempDirRecursive(tmp_dir);
}

TEST(ConfigStoreTests, ViewerConfigBridgeBenchModeNeverWritesDisk) {
    const std::string tmp_dir = MakeUniqueTempDirUtf8("cfg_bench");
    const std::string cfg_path = tmp_dir + "\\bench_config.json";

    qv::core::ConfigStore store;
    store.SetBenchMode(true);
    qv::core::SystemThemeSnapshot sys{};
    qv::app::ViewerConfigBridge bridge;
    bridge.Initialize(store, nullptr, nullptr, cfg_path, 1.0f, false, qv::core::ThemeMode::System, 1.0f, "en-US", &sys);

    store.Mutate(qv::core::kDomGlass, [](qv::core::AppConfig& c) { c.glass_enabled = false; });
    const auto r = bridge.SyncHotUpdates(1000u, 1.0f, false, &sys);
    EXPECT_TRUE(r.tokens_changed);
    EXPECT_FALSE(r.save_scheduled);
    EXPECT_FALSE(bridge.PollDebouncedSave(2000u, false));
    EXPECT_FALSE(bridge.FlushOnShutdown(nullptr));
    EXPECT_EQ(bridge.SaveCountForTesting(), 0u);

    std::vector<uint8_t> raw;
    EXPECT_FALSE(qv::pal::ReadWholeFileBytes(cfg_path, raw));

    RemoveTempDirRecursive(tmp_dir);
}

TEST(ConfigStoreTests, ViewerConfigBridgeRejectedAsyncSubmitNoDoubleFreeAndGateRespect) {
    class RejectingJobScheduler final : public qv::core::JobScheduler {
    public:
        uint64_t BumpGeneration(qv::core::JobLane) noexcept override { return 1u; }
        bool Submit(const qv::core::JobDesc& job) override {
            ++submit_calls;
            if (job.cleanup_fn) {
                job.cleanup_fn(job.ctx);
                ++cleanup_calls;
            }
            return false;
        }
        void CancelLane(qv::core::JobLane) noexcept override {}
        void SetStorageIsSsd(char, bool) noexcept override {}
        bool IsLaneIdle(qv::core::JobLane) const noexcept override { return true; }
        void WaitAllIdle() noexcept override {}
        qv::core::JobSchedulerStats GetStats() const noexcept override { return {}; }

        uint32_t submit_calls = 0u;
        uint32_t cleanup_calls = 0u;
    };

    const std::string tmp_dir = MakeUniqueTempDirUtf8("cfg_reject");
    const std::string cfg_path = tmp_dir + "\\reject_config.json";

    qv::core::ConfigStore store;
    qv::core::SystemThemeSnapshot sys{};
    RejectingJobScheduler sched;
    qv::app::ViewerConfigBridge bridge;
    bridge.Initialize(store, nullptr, &sched, cfg_path, 1.0f,
                      false, qv::core::ThemeMode::System, 1.0f, "en-US", &sys);

    // Rejected async submit must invoke cleanup_fn once (no double-free) and fall back to sync save.
    store.Mutate(qv::core::kDomGlass, [](qv::core::AppConfig& c) { c.glass_preset = 2; });
    (void)bridge.SyncHotUpdates(1000u, 1.0f, false, &sys);
    EXPECT_TRUE(bridge.PollDebouncedSave(1600u, true));
    EXPECT_EQ(sched.submit_calls, 1u);
    EXPECT_EQ(sched.cleanup_calls, 1u);
    EXPECT_EQ(bridge.SaveCountForTesting(), 1u);

    std::vector<uint8_t> raw;
    ASSERT_TRUE(qv::pal::ReadWholeFileBytes(cfg_path, raw));
    qv::core::ConfigStore reloaded;
    ASSERT_TRUE(reloaded.LoadFromJsonBytes(raw));
    EXPECT_EQ(reloaded.Config().glass_preset, 2);

    // After FlushOnShutdown closes save_gate_, a rejected async PollDebouncedSave must not double-free
    // and must skip the synchronous fallback write.
    store.Mutate(qv::core::kDomGlass, [](qv::core::AppConfig& c) { c.glass_enabled = false; });
    EXPECT_TRUE(bridge.FlushOnShutdown(nullptr));
    EXPECT_EQ(bridge.SaveCountForTesting(), 2u);

    store.Mutate(qv::core::kDomGlass, [](qv::core::AppConfig& c) { c.glass_preset = 0; });
    (void)bridge.SyncHotUpdates(2000u, 1.0f, false, &sys);
    EXPECT_FALSE(bridge.PollDebouncedSave(2600u, true));
    EXPECT_EQ(sched.submit_calls, 2u);
    EXPECT_EQ(sched.cleanup_calls, 2u);
    EXPECT_EQ(bridge.SaveCountForTesting(), 2u);

    raw.clear();
    ASSERT_TRUE(qv::pal::ReadWholeFileBytes(cfg_path, raw));
    qv::core::ConfigStore final_cfg;
    ASSERT_TRUE(final_cfg.LoadFromJsonBytes(raw));
    EXPECT_EQ(final_cfg.Config().glass_preset, 2);
    EXPECT_FALSE(final_cfg.Config().glass_enabled);

    RemoveTempDirRecursive(tmp_dir);
}

TEST(ConfigStoreTests, HotkeyTableDefaultsResolveConflictFormatAndUnboundJson) {
    qv::core::ConfigStore store;
    const auto defs = qv::core::DefaultHotkeyTable();
    EXPECT_EQ(defs.size(), 26u);
    EXPECT_EQ(store.Config().hotkey_rules.size(), defs.size());

    // ResolveHotkeyAction handles both core.* and future ext.* commands, ignores vk==0.
    EXPECT_EQ(qv::core::ResolveHotkeyAction(store.Config().hotkey_rules, 'R', 0u), "core.transform.rotate_right");
    EXPECT_EQ(qv::core::ResolveHotkeyAction(store.Config().hotkey_rules, 'R', qv::core::kHkModShift), "core.transform.rotate_left");
    EXPECT_EQ(qv::core::ResolveHotkeyAction(store.Config().hotkey_rules, qv::core::kVkOemComma, qv::core::kHkModCtrl), "core.sys.settings");
    EXPECT_EQ(qv::core::ResolveHotkeyAction(store.Config().hotkey_rules, 0u, 0u), "");

    auto ext_res = qv::core::SetHotkeyBinding(store.Config().hotkey_rules, "ext.demo.run", 'J', qv::core::kHkModCtrl | qv::core::kHkModAlt);
    EXPECT_TRUE(ext_res.changed);
    EXPECT_FALSE(ext_res.cleared_conflict);
    EXPECT_EQ(qv::core::ResolveHotkeyAction(store.Config().hotkey_rules, 'J', qv::core::kHkModCtrl | qv::core::kHkModAlt), "ext.demo.run");

    // Rebinding core.view.fullscreen to 'R' clears conflict on core.transform.rotate_right.
    auto conf = qv::core::SetHotkeyBinding(store.Config().hotkey_rules, "core.view.fullscreen", 'R', 0u);
    EXPECT_TRUE(conf.changed);
    EXPECT_TRUE(conf.cleared_conflict);
    EXPECT_EQ(conf.conflicted_action, "core.transform.rotate_right");
    EXPECT_EQ(qv::core::ResolveHotkeyAction(store.Config().hotkey_rules, 'R', 0u), "core.view.fullscreen");
    const auto* old_rot = qv::core::FindHotkeyRuleByAction(store.Config().hotkey_rules, "core.transform.rotate_right");
    ASSERT_NE(old_rot, nullptr);
    EXPECT_EQ(old_rot->vk, 0u);

    // Modifier-only detection and zero-alloc formatting.
    EXPECT_TRUE(qv::core::IsModifierOnlyVk(qv::core::kVkShift));
    EXPECT_TRUE(qv::core::IsModifierOnlyVk(qv::core::kVkLControl));
    EXPECT_TRUE(qv::core::IsModifierOnlyVk(qv::core::kVkLWin));
    EXPECT_FALSE(qv::core::IsModifierOnlyVk('R'));
    char buf[48]{};
    EXPECT_EQ(qv::core::FormatHotkeyLabel('O', qv::core::kHkModCtrl | qv::core::kHkModShift, buf), "Ctrl+Shift+O");
    EXPECT_EQ(qv::core::FormatHotkeyLabel(qv::core::kVkOemComma, qv::core::kHkModCtrl, buf), "Ctrl+,");
    EXPECT_EQ(qv::core::FormatHotkeyLabel(qv::core::kVkF11, 0u, buf), "F11");
    EXPECT_EQ(qv::core::FormatHotkeyLabel(qv::core::kVkDelete, 0u, buf), "Del");
    EXPECT_EQ(qv::core::FormatHotkeyLabel(qv::core::kVkEscape, 0u, buf), "Esc");
    EXPECT_EQ(qv::core::FormatHotkeyLabel(qv::core::kVkLeft, 0u, buf), "Left");
    EXPECT_EQ(qv::core::FormatHotkeyLabel(qv::core::kVkRight, 0u, buf), "Right");
    EXPECT_EQ(qv::core::FormatHotkeyLabel(0u, 0u, buf), "");

    // JSON round-trip preserves intentional vk==0 unbind; empty array recovers defaults.
    const std::string json = store.SerializeToJsonUtf8();
    qv::core::ConfigStore reloaded;
    ASSERT_TRUE(reloaded.LoadFromJsonBytes(AsBytes(json)));
    const auto* r_rot = qv::core::FindHotkeyRuleByAction(reloaded.Config().hotkey_rules, "core.transform.rotate_right");
    ASSERT_NE(r_rot, nullptr);
    EXPECT_EQ(r_rot->vk, 0u);

    const std::string empty_hk = R"({"schema_version":1,"input":{"hotkey_rules":[]}})";
    qv::core::ConfigStore recovered;
    ASSERT_TRUE(recovered.LoadFromJsonBytes(AsBytes(empty_hk)));
    EXPECT_EQ(recovered.Config().hotkey_rules.size(), defs.size());
}

TEST(ConfigStoreTests, MultiHotkeyBindingsConflictStripTombstoneAndReset) {
    qv::core::ConfigStore store;
    auto& rules = store.Config().hotkey_rules;
    EXPECT_FALSE(qv::core::IsActionHotkeysModified(rules, "core.transform.rotate_right"));

    // Add 2nd, 3rd, 4th combo; duplicates are ignored.
    EXPECT_TRUE(qv::core::AddHotkeyBinding(rules, "core.transform.rotate_right", 'E', 0u).changed);
    EXPECT_FALSE(qv::core::AddHotkeyBinding(rules, "core.transform.rotate_right", 'E', 0u).changed);
    EXPECT_TRUE(qv::core::AddHotkeyBinding(rules, "core.transform.rotate_right", 'K', 0u).changed);
    EXPECT_TRUE(qv::core::AddHotkeyBinding(rules, "core.transform.rotate_right", 'L', 0u).changed);
    EXPECT_TRUE(qv::core::IsActionHotkeysModified(rules, "core.transform.rotate_right"));

    qv::core::HotkeyRule list[qv::core::kMaxHotkeysPerAction]{};
    EXPECT_EQ(qv::core::CollectHotkeysForAction(rules, "core.transform.rotate_right", list), 4u);
    EXPECT_EQ(qv::core::ResolveHotkeyAction(rules, 'R', 0u), "core.transform.rotate_right");
    EXPECT_EQ(qv::core::ResolveHotkeyAction(rules, 'E', 0u), "core.transform.rotate_right");
    EXPECT_EQ(qv::core::ResolveHotkeyAction(rules, 'L', 0u), "core.transform.rotate_right");

    // 5th combo replaces the 4th ('L' -> 'P').
    EXPECT_TRUE(qv::core::AddHotkeyBinding(rules, "core.transform.rotate_right", 'P', 0u).changed);
    EXPECT_EQ(qv::core::CollectHotkeysForAction(rules, "core.transform.rotate_right", list), 4u);
    EXPECT_EQ(qv::core::ResolveHotkeyAction(rules, 'L', 0u), "");
    EXPECT_EQ(qv::core::ResolveHotkeyAction(rules, 'P', 0u), "core.transform.rotate_right");

    // Conflict strip removes only the conflicting combo from a multi-bound action.
    auto conf = qv::core::AddHotkeyBinding(rules, "core.view.fit", 'E', 0u);
    EXPECT_TRUE(conf.cleared_conflict);
    EXPECT_EQ(conf.conflicted_action, "core.transform.rotate_right");
    EXPECT_EQ(qv::core::ResolveHotkeyAction(rules, 'E', 0u), "core.view.fit");
    EXPECT_EQ(qv::core::CollectHotkeysForAction(rules, "core.transform.rotate_right", list), 3u);

    // Removing one keeps others; removing last leaves vk=0 tombstone preserved across JSON round-trip.
    EXPECT_TRUE(qv::core::RemoveHotkeyBinding(rules, "core.view.fit", 'E', 0u));
    EXPECT_TRUE(qv::core::RemoveHotkeyBinding(rules, "core.view.fit", 'F', 0u));
    const auto* fit_tomb = qv::core::FindHotkeyRuleByAction(rules, "core.view.fit");
    ASSERT_NE(fit_tomb, nullptr);
    EXPECT_EQ(fit_tomb->vk, 0u);
    const std::string json = store.SerializeToJsonUtf8();
    qv::core::ConfigStore reloaded;
    ASSERT_TRUE(reloaded.LoadFromJsonBytes(AsBytes(json)));
    EXPECT_EQ(qv::core::FindHotkeyRuleByAction(reloaded.Config().hotkey_rules, "core.view.fit")->vk, 0u);
    EXPECT_EQ(qv::core::ResolveHotkeyAction(reloaded.Config().hotkey_rules, 'P', 0u), "core.transform.rotate_right");

    // ResetActionHotkeysToDefault restores canonical single default binding.
    EXPECT_TRUE(qv::core::ResetActionHotkeysToDefault(rules, "core.transform.rotate_right"));
    EXPECT_FALSE(qv::core::IsActionHotkeysModified(rules, "core.transform.rotate_right"));
    EXPECT_EQ(qv::core::CollectHotkeysForAction(rules, "core.transform.rotate_right", list), 1u);
    EXPECT_EQ(list[0].vk, static_cast<uint16_t>('R'));
}

TEST(ConfigStoreTests, MouseGestureTablePresetsCompatibilityResolveAndJsonRoundTrip) {
    qv::core::ConfigStore store;
    EXPECT_EQ(qv::core::DetectMouseGesturePreset(store.Config().mouse_gestures), 0);

    std::vector<qv::core::MouseGestureRule> rules;
    qv::core::PopulateMouseGesturePreset(qv::core::MouseGesturePreset::StandardViewer, rules);
    EXPECT_EQ(qv::core::DetectMouseGesturePreset(rules), 1);
    qv::core::PopulateMouseGesturePreset(qv::core::MouseGesturePreset::MinimalBrowser, rules);
    EXPECT_EQ(qv::core::DetectMouseGesturePreset(rules), 2);

    // Compatibility guards reject physical self-conflicts and mismatched action kinds.
    EXPECT_FALSE(qv::core::IsMouseModCompatibleWithTrigger(
        static_cast<uint8_t>(qv::core::MouseMod::HoldLeft), static_cast<uint8_t>(qv::core::MouseTrig::LeftDrag)));
    EXPECT_FALSE(qv::core::IsMouseModCompatibleWithTrigger(
        static_cast<uint8_t>(qv::core::MouseMod::HoldRight), static_cast<uint8_t>(qv::core::MouseTrig::RightClick)));
    EXPECT_FALSE(qv::core::IsMouseModCompatibleWithTrigger(
        static_cast<uint8_t>(qv::core::MouseMod::HoldMiddle), static_cast<uint8_t>(qv::core::MouseTrig::MiddleClick)));
    EXPECT_FALSE(qv::core::IsMouseModCompatibleWithTrigger(
        static_cast<uint8_t>(qv::core::MouseMod::HoldX1), static_cast<uint8_t>(qv::core::MouseTrig::X1Drag)));
    EXPECT_FALSE(qv::core::IsMouseModCompatibleWithTrigger(
        static_cast<uint8_t>(qv::core::MouseMod::HoldX2), static_cast<uint8_t>(qv::core::MouseTrig::X2Click)));
    EXPECT_TRUE(qv::core::IsMouseModCompatibleWithTrigger(
        static_cast<uint8_t>(qv::core::MouseMod::HoldRight), static_cast<uint8_t>(qv::core::MouseTrig::VerticalWheel)));

    EXPECT_TRUE(qv::core::IsMouseActionCompatibleWithTrigger("core.mouse.window_drag", static_cast<uint8_t>(qv::core::MouseTrig::LeftDrag)));
    EXPECT_FALSE(qv::core::IsMouseActionCompatibleWithTrigger("core.mouse.window_drag", static_cast<uint8_t>(qv::core::MouseTrig::VerticalWheel)));
    EXPECT_TRUE(qv::core::IsMouseActionCompatibleWithTrigger("core.mouse.navigate", static_cast<uint8_t>(qv::core::MouseTrig::VerticalWheel)));
    EXPECT_FALSE(qv::core::IsMouseActionCompatibleWithTrigger("core.sys.exit", static_cast<uint8_t>(qv::core::MouseTrig::LeftDrag)));
    EXPECT_TRUE(qv::core::IsMouseActionCompatibleWithTrigger("core.sys.exit", static_cast<uint8_t>(qv::core::MouseTrig::MiddleClick)));
    EXPECT_TRUE(qv::core::IsMouseActionCompatibleWithTrigger("", static_cast<uint8_t>(qv::core::MouseTrig::LeftDrag)));

    // Exact match resolution including Ctrl+Wheel, legacy RightHoldWheel, MiddleClick, X1/X2.
    qv::core::PopulateMouseGesturePreset(qv::core::MouseGesturePreset::Default, rules);
    EXPECT_EQ(qv::core::ResolveMouseGesture(rules, qv::core::MouseModMask::kCtrl,
        static_cast<uint8_t>(qv::core::MouseTrig::VerticalWheel)), "core.mouse.zoom_lock_window");
    EXPECT_EQ(qv::core::ResolveMouseGesture(rules, 0u,
        static_cast<uint8_t>(qv::core::MouseTrig::MiddleClick)), "core.sys.exit");
    EXPECT_EQ(qv::core::ResolveMouseGesture(rules, 0u,
        static_cast<uint8_t>(qv::core::MouseTrig::X1Click)), "core.nav.prev");
    EXPECT_EQ(qv::core::ResolveMouseGesture(rules, 0u,
        static_cast<uint8_t>(qv::core::MouseTrig::X2Click)), "core.nav.next");

    rules.push_back({0u, 0u, static_cast<uint8_t>(qv::core::MouseTrig::RightHoldWheel), "core.mouse.navigate"});
    qv::core::NormalizeMouseGestureRules(rules);
    EXPECT_EQ(qv::core::ResolveMouseGesture(rules, qv::core::MouseModMask::kHoldRight,
        static_cast<uint8_t>(qv::core::MouseTrig::VerticalWheel)), "core.mouse.navigate");
    EXPECT_EQ(qv::core::DetectMouseGesturePreset(rules), 3); // Custom

    // AddUnusedMouseGestureRule appends compatible empty rule; SyncWheelZoomModeRule updates unmodified V-Wheel.
    const size_t before_add = rules.size();
    EXPECT_TRUE(qv::core::AddUnusedMouseGestureRule(rules));
    EXPECT_EQ(rules.size(), before_add + 1u);
    qv::core::SyncWheelZoomModeRule(rules, false);
    EXPECT_EQ(qv::core::ResolveMouseGesture(rules, 0u,
        static_cast<uint8_t>(qv::core::MouseTrig::VerticalWheel)), "core.mouse.navigate");

    store.Config().mouse_gestures = rules;
    const std::string json = store.SerializeToJsonUtf8();
    qv::core::ConfigStore reloaded;
    ASSERT_TRUE(reloaded.LoadFromJsonBytes(AsBytes(json)));
    EXPECT_EQ(reloaded.Config().mouse_gestures, rules);
}
