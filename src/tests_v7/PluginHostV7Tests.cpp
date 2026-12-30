#include "qv_core/command_bus.h"
#include "qv_core/config_store.h"
#include "qv_core/format_registry.h"
#include "qv_core/hotkey_table.h"
#include "qv_core/mouse_gesture_table.h"
#include "qv_core/plugin_host.h"
#include "qv_pal/platform.h"
#include "qv_ui/canvas_overlay.h"
#include "qv_ui/icon_library.h"
#include "qv_ui/info_panel.h"
#include "qv_ui/settings_view.h"
#include "qv_ui/toolbar_view.h"
#include "viewer_book_mode.h"
#include "viewer_context_menu.h"
#include "viewer_media_bridge.h"
#include "viewer_ocr_bridge.h"
#include "viewer_plugin_bridge.h"
#include "viewer_plugin_decoder.h"
#include "viewer_session.h"
#include "viewer_ui_bridge.h"
#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

static_assert(QVX_HOST_SERVICES_V3_0_SIZE == offsetof(QVX_HostServices, show_osd));
static_assert(QVX_PLUGIN_HEADER_V3_0_SIZE == offsetof(QVX_PluginHeader, execute_command));
static_assert(offsetof(QVX_HostServices, host_ctx) < offsetof(QVX_HostServices, show_osd));

void WriteTextFile(const fs::path& p, std::string_view text) {
    fs::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
}

std::string MakeMockManifest(std::string_view id, std::string_view ver,
                             std::string_view abi, std::string_view entry_rel,
                             bool with_contributes = true) {
    std::string s = "{\n"
                    "  \"schema_version\": 3,\n"
                    "  \"abi_version\": \"" + std::string(abi) + "\",\n"
                    "  \"id\": \"" + std::string(id) + "\",\n"
                    "  \"version\": \"" + std::string(ver) + "\",\n"
                    "  \"entry\": \"" + std::string(entry_rel) + "\",\n"
                    "  \"arch\": \"x64\",\n"
                    "  \"interfaces\": [\"decoder\"],\n"
                    "  \"i18n\": { \"en-US\": { \"name\": \"Mock EN\", \"desc\": \"Mock desc\" }, "
                    "\"zh-CN\": { \"name\": \"模拟插件\", \"desc\": \"测试描述\" } }";
    if (with_contributes) {
        s += ",\n  \"decoder\": { \"role\": \"document\", \"priority\": \"override\", "
             "\"caps\": [\"multipage\"], \"extensions\": [\".mock\"] },\n"
             "  \"contributes\": {\n"
             "    \"commands\": [{\n"
             "      \"id\": \"run\",\n"
             "      \"title_i18n\": { \"en-US\": \"Run Mock\", \"zh-CN\": \"运行模拟\" },\n"
             "      \"icon_svg_path\": \"M12 2L2 22h20L12 2z\",\n"
             "      \"when\": \"has_image && !compare_mode\"\n"
             "    }],\n"
             "    \"toolbar\": [{ \"command\": \"run\", \"mode\": \"standard\", \"order\": 90 }],\n"
             "    \"menus\": [{ \"command\": \"run\", \"group\": \"tools\", \"order\": 10 }],\n"
             "    \"keybindings\": [\n"
             "      { \"command\": \"run\", \"key\": \"Alt+Shift+P\" },\n"
             "      { \"command\": \"run_hijack\", \"key\": \"F11\" }\n"
             "    ],\n"
             "    \"info_rows\": [\n"
             "      { \"extensions\": [\".mock\"], \"order\": 50 }\n"
             "    ]\n"
             "  }\n";
    }
    s += "\n}\n";
    return s;
}

class SpyPluginLoader final : public qv::core::IPluginLoader {
public:
    explicit SpyPluginLoader(std::unique_ptr<qv::core::IPluginLoader> inner) : inner_(std::move(inner)) {}
    void* LoadPluginModule(std::string_view p) noexcept override { ++load_calls; return inner_->LoadPluginModule(p); }
    void* ResolveSymbol(void* m, std::string_view s) noexcept override { return inner_->ResolveSymbol(m, s); }
    void  FreePluginModule(void* m) noexcept override { ++free_calls; inner_->FreePluginModule(m); }
    void  CleanupPendingDeletes(std::string_view r) noexcept override { inner_->CleanupPendingDeletes(r); }
    bool  ReadFileLimited(std::string_view p, size_t max_b, std::vector<uint8_t>& out) const override {
        return inner_->ReadFileLimited(p, max_b, out);
    }
    bool  WriteFileBytesAtomic(std::string_view p, std::span<const uint8_t> b) noexcept override {
        return inner_->WriteFileBytesAtomic(p, b);
    }
    void  ResolvePluginRoots(std::string_view e, bool m, bool pt,
                             std::vector<qv::core::PluginRootDir>& r, std::string& d) const override {
        inner_->ResolvePluginRoots(e, m, pt, r, d);
    }
    bool  EnsureDirUtf8(std::string_view d) const noexcept override { return inner_->EnsureDirUtf8(d); }

    std::atomic<int> load_calls{0};
    std::atomic<int> free_calls{0};
    std::unique_ptr<qv::core::IPluginLoader> inner_;
};

class NullSdfBatcher final : public qv::rhi::ISdfUiBatcher {
public:
    void SetGlassBlurEnabled(bool, float) noexcept override {}
    void SetDpiScale(float) noexcept override {}
    void SetAdaptiveGlyphLuma(bool, const float*) noexcept override {}
    void PushPrimitive(const qv::rhi::SdfPrimitive& p) noexcept override {
        ++prim_count;
        if (p.glass_strength > 0.01f) ++glass_count;
    }
    void PushTexturedQuad(const qv::rhi::UiTexturedQuad&) override {}
    void PushGlyphQuad(const qv::rhi::GlyphQuad&) override { ++glyph_count; }
    void PushTextRun(std::string_view, float, float, float, float, uint32_t, std::string_view, bool) override {
        ++glyph_count;
    }
    bool RegisterVectorIcon(const qv::rhi::IconPathDesc& desc) override {
        registered_icons.emplace_back(desc.icon_id);
        return true;
    }
    bool PushVectorIcon(std::string_view, float, float, float, uint32_t) override { ++glyph_count; return true; }
    uint32_t ActiveGlassCount() const noexcept override { return glass_count; }
    uint32_t ActivePrimitiveCount() const noexcept override { return prim_count; }
    uint32_t ActiveGlyphCount() const noexcept override { return glyph_count; }
    void FlushUiPasses(void*) override {}

    uint32_t glass_count = 0u;
    uint32_t prim_count = 0u;
    uint32_t glyph_count = 0u;
    std::vector<std::string> registered_icons;
};

struct TempPluginEnv {
    fs::path root;
    fs::path app_plugins;
    fs::path user_plugins;
    fs::path data_root;

    explicit TempPluginEnv(std::string_view tag) {
        root = fs::temp_directory_path() / ("qv7_m4a_" + std::string(tag));
        std::error_code ec;
        fs::remove_all(root, ec);
        app_plugins = root / "app" / "plugins";
        user_plugins = root / "user" / "plugins";
        data_root = root / "data";
        fs::create_directories(app_plugins);
        fs::create_directories(user_plugins);
        fs::create_directories(data_root);
    }
    ~TempPluginEnv() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};

struct V30StubState {
    int init_calls = 0;
    int shutdown_calls = 0;
};
V30StubState* g_v30_state = nullptr;
bool V30Init(const QVX_HostServices* host, const QVX_PluginHeader** out_hdr) {
    if (!host || !out_hdr || !g_v30_state) return false;
    ++g_v30_state->init_calls;
    static const QVX_PluginHeader kV30Hdr = {
        static_cast<uint32_t>(QVX_PLUGIN_HEADER_V3_0_SIZE),
        QVX_ABI_VERSION,
        "com.quickview.mock.v30",
        "Legacy v3.0 Plugin",
        "Test",
        "1.0.0",
        QVX_FLAG_NONE,
        (1u << QVX_IFACE_DECODER),
        nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr
    };
    *out_hdr = &kV30Hdr;
    return true;
}
void V30Shutdown() { if (g_v30_state) ++g_v30_state->shutdown_calls; }

class HybridV30Loader final : public qv::core::IPluginLoader {
public:
    explicit HybridV30Loader(qv::core::IPluginLoader* inner) : inner_(inner) {}
    void* LoadPluginModule(std::string_view p) noexcept override {
        if (p.find("legacy_v30.qvx") != std::string_view::npos) return reinterpret_cast<void*>(0x1234);
        return inner_->LoadPluginModule(p);
    }
    void* ResolveSymbol(void* m, std::string_view s) noexcept override {
        if (m == reinterpret_cast<void*>(0x1234)) {
            if (s == "qvx_init") return reinterpret_cast<void*>(&V30Init);
            if (s == "qvx_shutdown") return reinterpret_cast<void*>(&V30Shutdown);
            return nullptr;
        }
        return inner_->ResolveSymbol(m, s);
    }
    void FreePluginModule(void* m) noexcept override { if (m != reinterpret_cast<void*>(0x1234)) inner_->FreePluginModule(m); }
    void CleanupPendingDeletes(std::string_view) noexcept override {}
    bool ReadFileLimited(std::string_view p, size_t max_b, std::vector<uint8_t>& out) const override {
        return inner_->ReadFileLimited(p, max_b, out);
    }
    bool WriteFileBytesAtomic(std::string_view p, std::span<const uint8_t> b) noexcept override {
        return inner_->WriteFileBytesAtomic(p, b);
    }
    void ResolvePluginRoots(std::string_view, bool, bool, std::vector<qv::core::PluginRootDir>&, std::string&) const override {}
    qv::core::IPluginLoader* inner_ = nullptr;
};

} // namespace

TEST(PluginHostV7Tests, StaticScanZeroLoadLibraryAndCacheReuse) {
    TempPluginEnv env("scan");
    auto p_old = env.user_plugins / "demo" / "manifest.json";
    auto p_new = env.app_plugins / "demo" / "manifest.json";
    WriteTextFile(env.user_plugins / "demo" / "demo.qvx", "stub");
    WriteTextFile(p_old, MakeMockManifest("com.quickview.demo", "1.0.0", "3.0.0", "demo.qvx", false));
    WriteTextFile(env.app_plugins / "demo" / "demo.qvx", "stub");
    WriteTextFile(p_new, MakeMockManifest("com.quickview.demo", "2.0.0", "3.3.0", "demo.qvx", true));
    // Traversal attack & incompatible ABI
    WriteTextFile(env.app_plugins / "bad_trav" / "manifest.json", MakeMockManifest("com.bad.trav", "1.0.0", "3.0.0", "../evil.qvx", false));
    WriteTextFile(env.app_plugins / "bad_abs" / "manifest.json", MakeMockManifest("com.bad.abs", "1.0.0", "3.0.0", "C:\\evil.qvx", false));
    WriteTextFile(env.app_plugins / "incompat" / "inc.qvx", "stub");
    WriteTextFile(env.app_plugins / "incompat" / "manifest.json", MakeMockManifest("com.quickview.incompat", "1.0.0", "4.0.0", "inc.qvx", false));
    // Pending delete cleanup
    WriteTextFile(env.user_plugins / "stale.qvx.pending_delete.1", "old");

    SpyPluginLoader spy(qv::pal::CreateWin32PluginLoader());
    auto wfs = qv::pal::CreateWin32FileSystem();
    qv::core::ConfigStore cfg;
    auto host = qv::core::CreatePluginHost(&spy, wfs.get(), &cfg);
    std::vector<qv::core::PluginRootDir> roots = {
        {env.app_plugins.string(), false, true, false},
        {env.user_plugins.string(), false, false, true},
    };
    ASSERT_TRUE(host->ScanManifestsStatic(roots, env.data_root.string(), "zh-CN"));
    EXPECT_EQ(spy.load_calls.load(), 0);
    EXPECT_FALSE(host->LastScanUsedCache());
    EXPECT_FALSE(fs::exists(env.user_plugins / "stale.qvx.pending_delete.1"));
    EXPECT_EQ(host->Plugins().size(), 2u);
    const auto* demo = host->FindPlugin("com.quickview.demo");
    ASSERT_NE(demo, nullptr);
    EXPECT_EQ(demo->version_str, "2.0.0");
    EXPECT_EQ(demo->display_name_utf8, "模拟插件");
    EXPECT_TRUE(host->HasAnyDecoder());
    EXPECT_TRUE(host->HasOverrideDecoder());
    const auto* inc = host->FindPlugin("com.quickview.incompat");
    ASSERT_NE(inc, nullptr);
    EXPECT_TRUE(inc->incompatible_abi);
    EXPECT_FALSE(host->EnsurePluginLoaded("com.quickview.incompat"));

    // Second scan hits plugins.cache with 0 LoadLibrary calls.
    ASSERT_TRUE(host->ScanManifestsStatic(roots, env.data_root.string(), "zh-CN"));
    EXPECT_TRUE(host->LastScanUsedCache());
    EXPECT_EQ(spy.load_calls.load(), 0);
}

TEST(PluginHostV7Tests, ContributesAutoBindingAndAntiHijack) {
    TempPluginEnv env("contrib");
    fs::path pdir = env.app_plugins / "mock";
    fs::create_directories(pdir);
    WriteTextFile(pdir / "mock.qvx", "stub");
    WriteTextFile(pdir / "manifest.json", MakeMockManifest("com.quickview.mock.contributes", "1.2.3", "3.3.0", "mock.qvx", true));

    SpyPluginLoader spy(qv::pal::CreateWin32PluginLoader());
    auto wfs = qv::pal::CreateWin32FileSystem();
    qv::core::ConfigStore cfg;
    auto host = qv::core::CreatePluginHost(&spy, wfs.get(), &cfg);
    ASSERT_TRUE(host->ScanManifestsStatic({{env.app_plugins.string(), false, true, false}}, env.data_root.string(), "en-US"));

    auto bus = qv::core::CreateCommandBus();
    EXPECT_EQ(host->BindContributesToCommandBus(*bus), 1u);
    const auto cmd_id = bus->ResolveId("ext.com.quickview.mock.contributes.run");
    EXPECT_NE(cmd_id, qv::core::kInvalidCommandId);
    EXPECT_TRUE(bus->IsEnabled(cmd_id, qv::core::WHEN_HAS_IMAGE));
    EXPECT_FALSE(bus->IsEnabled(cmd_id, qv::core::WHEN_HAS_IMAGE | qv::core::WHEN_IS_COMPARE_MODE));

    qv::ui::ToolbarLayoutConfig tb;
    const auto st = qv::app::ApplyPluginContributesToUi(*host, tb, cfg);
    EXPECT_EQ(st.toolbar_added, 1u);
    EXPECT_EQ(st.keybindings_added, 1u);
    EXPECT_EQ(st.keybindings_skipped_conflict, 1u); // F11 must NOT be hijacked!
    EXPECT_EQ(qv::core::ResolveHotkeyAction(cfg.Config().hotkey_rules, qv::core::kVkF11, 0u), "core.view.fullscreen");
    EXPECT_EQ(qv::core::ResolveHotkeyAction(cfg.Config().hotkey_rules, 'P', qv::core::kHkModAlt | qv::core::kHkModShift),
              "ext.com.quickview.mock.contributes.run");

    NullSdfBatcher batcher;
    qv::app::ViewerPluginBridge bridge;
    bridge.RegisterContributedIcons(batcher, host.get());
    ASSERT_EQ(batcher.registered_icons.size(), 1u);
    EXPECT_EQ(batcher.registered_icons[0], "ext.com.quickview.mock.contributes.run");
}

TEST(PluginHostV7Tests, V30BackwardCompatAndV33ExecuteCommand) {
    TempPluginEnv env("v30v33");
    // v3.0 manifests MUST be strictly rejected as incompatible_abi (no legacy compat, 0 LoadLibrary!).
    WriteTextFile(env.app_plugins / "v30" / "legacy_v30.qvx", "stub");
    WriteTextFile(env.app_plugins / "v30" / "manifest.json", MakeMockManifest("com.quickview.mock.v30", "1.0.0", "3.0.0", "legacy_v30.qvx", false));

    // Future min_host_version MUST be rejected as incompatible_abi.
    WriteTextFile(env.app_plugins / "future" / "future.qvx", "stub");
    WriteTextFile(env.app_plugins / "future" / "manifest.json",
                  "{\n"
                  "  \"schema_version\": 3,\n"
                  "  \"abi_version\": \"3.3.0\",\n"
                  "  \"min_host_version\": \"99.0.0\",\n"
                  "  \"id\": \"com.quickview.mock.future\",\n"
                  "  \"version\": \"1.0.0\",\n"
                  "  \"entry\": \"future.qvx\",\n"
                  "  \"arch\": \"x64\",\n"
                  "  \"interfaces\": [\"decoder\"]\n"
                  "}\n");

    const fs::path mock_src(QV_MOCK_QVX_PATH);
    ASSERT_TRUE(fs::exists(mock_src));
    fs::create_directories(env.app_plugins / "v33");
    fs::copy_file(mock_src, env.app_plugins / "v33" / "mock_contributes.qvx", fs::copy_options::overwrite_existing);
    WriteTextFile(env.app_plugins / "v33" / "manifest.json",
                  "{\n"
                  "  \"schema_version\": 3,\n"
                  "  \"abi_version\": \"3.3.0\",\n"
                  "  \"min_host_version\": \"7.0.0\",\n"
                  "  \"id\": \"com.quickview.mock.contributes\",\n"
                  "  \"version\": \"1.2.3\",\n"
                  "  \"entry\": \"mock_contributes.qvx\",\n"
                  "  \"arch\": \"x64\",\n"
                  "  \"interfaces\": [\"decoder\"],\n"
                  "  \"contributes\": {\n"
                  "    \"commands\": [{ \"id\": \"run\", \"title\": \"Run Mock\", \"when\": \"has_image\" }]\n"
                  "  }\n"
                  "}\n");

    V30StubState v30_state{};
    g_v30_state = &v30_state;
    auto real_loader = qv::pal::CreateWin32PluginLoader();
    HybridV30Loader loader(real_loader.get());
    auto wfs = qv::pal::CreateWin32FileSystem();
    qv::core::ConfigStore cfg;
    auto host = qv::core::CreatePluginHost(&loader, wfs.get(), &cfg);
    ASSERT_TRUE(host->ScanManifestsStatic({{env.app_plugins.string(), false, true, false}}, env.data_root.string(), "en-US"));

    // v3.0 is strictly rejected as incompatible_abi and NEVER loaded.
    const auto* v30d = host->FindPlugin("com.quickview.mock.v30");
    ASSERT_NE(v30d, nullptr);
    EXPECT_TRUE(v30d->incompatible_abi);
    EXPECT_FALSE(host->EnsurePluginLoaded("com.quickview.mock.v30"));
    EXPECT_EQ(v30_state.init_calls, 0);

    // min_host_version > 7.0.0 is strictly rejected as incompatible_abi and NEVER loaded.
    const auto* futd = host->FindPlugin("com.quickview.mock.future");
    ASSERT_NE(futd, nullptr);
    EXPECT_TRUE(futd->incompatible_abi);
    EXPECT_FALSE(host->EnsurePluginLoaded("com.quickview.mock.future"));

    // Round-trip QVC1 v4 cache preserves min_host_version & incompatible_abi!
    ASSERT_TRUE(host->ScanManifestsStatic({{env.app_plugins.string(), false, true, false}}, env.data_root.string(), "en-US"));
    EXPECT_TRUE(host->LastScanUsedCache());
    ASSERT_NE(host->FindPlugin("com.quickview.mock.future"), nullptr);
    EXPECT_TRUE(host->FindPlugin("com.quickview.mock.future")->incompatible_abi);
    EXPECT_EQ(host->FindPlugin("com.quickview.mock.future")->min_host_version.major, 99u);

    // v3.3 + min_host_version=7.0.0 loads cleanly and execute_command fires host->show_osd!
    std::string osd_seen;
    qv::core::PluginHostCallbacks cb{};
    cb.ctx = &osd_seen;
    cb.on_osd = [](void* c, std::string_view txt, uint32_t, float, bool) { *static_cast<std::string*>(c) = std::string(txt); };
    host->SetCallbacks(cb);
    auto bus = qv::core::CreateCommandBus();
    EXPECT_EQ(host->BindContributesToCommandBus(*bus), 1u);
    qv::core::CommandContext cctx{};
    cctx.active_when_mask = qv::core::WHEN_HAS_IMAGE;
    cctx.param_json_utf8 = "{\"k\":1}";
    EXPECT_TRUE(bus->DispatchByKey("ext.com.quickview.mock.contributes.run", cctx));
    EXPECT_EQ(osd_seen, "mock_osd_ok");
    host->ShutdownAllSafe();
    g_v30_state = nullptr;
}

TEST(PluginHostV7Tests, MalformedDecoderFrameGuardAndZeroLeak) {
    struct FreeCounter { int calls = 0; } fc;
    auto free_fn = [](void* c, uint8_t* p) { ++static_cast<FreeCounter*>(c)->calls; delete[] p; };
    auto make_bad = [&](uint32_t w, uint32_t h, uint32_t stride, QVX_PixelFormat fmt) {
        QVX_DecoderFrame f{};
        f.struct_size = sizeof(QVX_DecoderFrame);
        f.pixels = new uint8_t[16]{};
        f.icc_data = new uint8_t[8]{};
        f.gainmap_pixels = new uint8_t[8]{};
        f.width = w; f.height = h; f.stride = stride; f.format = fmt;
        return f;
    };
    EXPECT_FALSE(qv::core::ValidateQvxDecoderFrame(make_bad(0u, 4u, 16u, QVX_PIXFMT_BGRA8888), free_fn, &fc));
    EXPECT_FALSE(qv::core::ValidateQvxDecoderFrame(make_bad(70000u, 4u, 280000u, QVX_PIXFMT_BGRA8888), free_fn, &fc));
    EXPECT_FALSE(qv::core::ValidateQvxDecoderFrame(make_bad(10u, 4u, 16u, QVX_PIXFMT_BGRA8888), free_fn, &fc));
    EXPECT_FALSE(qv::core::ValidateQvxDecoderFrame(make_bad(32768u, 32768u, 131072u, QVX_PIXFMT_BGRA8888), free_fn, &fc));
    EXPECT_EQ(fc.calls, 12);
}

TEST(PluginHostV7Tests, ImmutableTwoSlotLeaseConcurrencyAndNeverHotFree) {
    TempPluginEnv env("lease");
    fs::create_directories(env.app_plugins / "mock");
    fs::copy_file(QV_MOCK_QVX_PATH, env.app_plugins / "mock" / "mock.qvx", fs::copy_options::overwrite_existing);
    WriteTextFile(env.app_plugins / "mock" / "manifest.json",
                  MakeMockManifest("com.quickview.mock.contributes", "1.2.3", "3.3.0", "mock.qvx", true));

    SpyPluginLoader spy(qv::pal::CreateWin32PluginLoader());
    auto wfs = qv::pal::CreateWin32FileSystem();
    qv::core::ConfigStore cfg;
    auto host = qv::core::CreatePluginHost(&spy, wfs.get(), &cfg);
    ASSERT_TRUE(host->ScanManifestsStatic({{env.app_plugins.string(), false, true, false}}, env.data_root.string(), "en-US"));

    auto held = host->AcquireDecoderLease("com.quickview.mock.contributes", "docA.mock", 100u, 1u);
    ASSERT_TRUE(static_cast<bool>(held));
    std::atomic<bool> stop{false};
    std::thread t1([&]() {
        for (int i = 0; i < 20 && !stop.load(); ++i) {
            auto l = host->AcquireDecoderLease("com.quickview.mock.contributes", "docB.mock", 200u, 2u);
            auto l2 = host->AcquireDecoderLease("com.quickview.mock.contributes", "docC.mock", 300u, 3u);
            (void)l; (void)l2;
        }
    });
    std::thread t2([&]() {
        for (int i = 0; i < 10; ++i) host->InvalidateDecoderCache("com.quickview.mock.contributes");
    });
    t1.join();
    t2.join();
    host->ShutdownAllSafe();
    EXPECT_TRUE(host->DidSkipShutdownForActiveLease("com.quickview.mock.contributes"));
    EXPECT_EQ(spy.free_calls.load(), 0); // NEVER FreeLibrary on initialized plugins!
    held.Reset();
    EXPECT_EQ(host->ActiveLeaseCount("com.quickview.mock.contributes"), 0);
}

TEST(PluginHostV7Tests, ConfigStorePluginParamsAndSettingsReflection) {
    qv::core::ConfigStore store;
    store.Config().SetPluginParamNumber("com.quickview.mock.contributes", "mock_float", 2.75f);
    store.Config().SetPluginParamString("com.quickview.mock.contributes", "mock_str", "custom_utf8");
    const std::string json = store.SerializeToJsonUtf8();
    qv::core::ConfigStore loaded;
    ASSERT_TRUE(loaded.LoadFromJsonBytes(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(json.data()), json.size())));
    float fv = 0.0f;
    std::string sv;
    EXPECT_TRUE(loaded.Config().GetPluginParamNumber("com.quickview.mock.contributes", "mock_float", fv));
    EXPECT_FLOAT_EQ(fv, 2.75f);
    EXPECT_TRUE(loaded.Config().GetPluginParamString("com.quickview.mock.contributes", "mock_str", sv));
    EXPECT_EQ(sv, "custom_utf8");

    TempPluginEnv env("settings");
    fs::create_directories(env.app_plugins / "mock");
    fs::copy_file(QV_MOCK_QVX_PATH, env.app_plugins / "mock" / "mock.qvx", fs::copy_options::overwrite_existing);
    WriteTextFile(env.app_plugins / "mock" / "manifest.json",
                  MakeMockManifest("com.quickview.mock.contributes", "1.2.3", "3.3.0", "mock.qvx", true));
    SpyPluginLoader spy(qv::pal::CreateWin32PluginLoader());
    auto wfs = qv::pal::CreateWin32FileSystem();
    auto host = qv::core::CreatePluginHost(&spy, wfs.get(), &loaded);
    ASSERT_TRUE(host->ScanManifestsStatic({{env.app_plugins.string(), false, true, false}}, env.data_root.string(), "en-US"));

    qv::ui::SettingsView view;
    view.SetPluginHost(host.get());
    EXPECT_EQ(view.InstalledPluginCount(), 1u);
    EXPECT_EQ(spy.load_calls.load(), 0); // Strictly lazy until expand!
    ASSERT_TRUE(view.ExpandPluginCardForTest("com.quickview.mock.contributes"));
    EXPECT_EQ(spy.load_calls.load(), 1);
    EXPECT_EQ(view.ReflectedParamCount("com.quickview.mock.contributes"), 7u);

    view.Open(qv::ui::SettingsSection::Plugins);
    qv::ui::UiTokens tok{};
    tok.dpi_scale = 1.0f;
    tok.glass_enabled = true;
    tok.surface_opacity_scale = 0.72f;
    tok.resolved_language = qv::ui::Language::EnUs;
    NullSdfBatcher batcher;
    view.Emit(batcher, tok, 1024.0f, 768.0f, loaded.Config());
    EXPECT_EQ(batcher.ActiveGlassCount(), 1u); // Strictly single AmbientCloud glass!

    // Multi-window BindContributesToCommandBus must NEVER UAF window 1's CommandBus slots!
    auto bus1 = qv::core::CreateCommandBus();
    auto bus2 = qv::core::CreateCommandBus();
    EXPECT_EQ(host->BindContributesToCommandBus(*bus1), 1u);
    EXPECT_EQ(host->BindContributesToCommandBus(*bus2), 1u);
    qv::core::CommandContext cctx{};
    cctx.active_when_mask = qv::core::WHEN_HAS_IMAGE;
    EXPECT_TRUE(bus1->DispatchByKey("ext.com.quickview.mock.contributes.run", cctx));
    EXPECT_TRUE(bus2->DispatchByKey("ext.com.quickview.mock.contributes.run", cctx));

    // Clicking top plugin bar buttons emits OpenPluginsDir / RescanPlugins cleanly!
    const qv::ui::Rect panel = view.ComputePanelRect(1024.0f, 768.0f, 1.0f);
    const float bar_cy = panel.y + qv::ui::SettingsView::kTopBarDp + 10.0f + 4.0f + 17.0f;
    const float rescan_cx = panel.Right() - 22.0f - 10.0f - 4.0f - 20.0f;
    const auto click_scan = view.OnPointerDown(rescan_cx, bar_cy, 1024.0f, 768.0f, tok, loaded.Config());
    EXPECT_EQ(click_scan.action_id, qv::ui::SettingsActionId::RescanPlugins);

    // Clicking Auto-Update toggle row AFTER PluginList in Settings must NOT be swallowed!
    // PluginList height: 34dp bar + 8dp gap + 58dp card hdr + 2*24dp groups + 7*38dp params + 12dp pad = 426dp.
    const float auto_upd_y = panel.y + qv::ui::SettingsView::kTopBarDp + 10.0f + 4.0f + 426.0f +
                             qv::ui::SettingsView::kRowHeightDp * 0.5f;
    const float auto_upd_x = panel.Right() - 22.0f - 10.0f - 8.0f - 21.0f;
    const bool prev_au = loaded.Config().auto_update_plugins;
    const auto click_au = view.OnPointerDown(auto_upd_x, auto_upd_y, 1024.0f, 768.0f, tok, loaded.Config());
    EXPECT_TRUE(click_au.config_changed);
    EXPECT_NE(loaded.Config().auto_update_plugins, prev_au);

    host->ShutdownAllSafe();
}

TEST(PluginHostV7Tests, MultiPlaneNv12AndP010AdoptAndReject) {
    // 1. Valid NV12 adopt & clean release via PluginHostFreeBuffer.
    auto make_host_buf = [](size_t n) -> uint8_t* {
        void* raw = ::operator new(n + 64u + sizeof(void*));
        const uintptr_t base = reinterpret_cast<uintptr_t>(raw) + sizeof(void*);
        const uintptr_t aligned = (base + 63u) & ~static_cast<uintptr_t>(63u);
        reinterpret_cast<void**>(aligned)[-1] = raw;
        std::memset(reinterpret_cast<void*>(aligned), 0x80, n);
        return reinterpret_cast<uint8_t*>(aligned);
    };
    QVX_DecoderFrame nv{};
    nv.struct_size = QVX_DECODER_FRAME_V3_3_SIZE;
    nv.width = 16u; nv.height = 16u; nv.stride = 16u;
    nv.format = QVX_PIXFMT_NV12;
    nv.pixels = make_host_buf(16u * 16u);
    nv.uv_pixels = make_host_buf(16u * 8u);
    nv.uv_stride = 16u;
    nv.yuv_matrix = 2u; // BT.709
    nv.yuv_full_range = 1u;
    qv::core::PixelFrame pf_nv;
    ASSERT_TRUE(qv::app::AdoptQvxDecoderFrame(nv, pf_nv, false));
    EXPECT_EQ(pf_nv.format, qv::core::PixelFormat::NV12);
    EXPECT_EQ(pf_nv.color.yuv_matrix, qv::core::YuvMatrix::BT709);
    EXPECT_TRUE(pf_nv.color.yuv_full_range);
    EXPECT_NE(pf_nv.planes[1].ptr, nullptr);
    pf_nv.Release();

    // 2. Valid P010 adopt & clean release.
    QVX_DecoderFrame p0{};
    p0.struct_size = QVX_DECODER_FRAME_V3_3_SIZE;
    p0.width = 8u; p0.height = 8u; p0.stride = 16u;
    p0.format = QVX_PIXFMT_P010;
    p0.pixels = make_host_buf(16u * 8u);
    p0.uv_pixels = make_host_buf(16u * 4u);
    p0.uv_stride = 16u;
    p0.yuv_matrix = 3u; // BT.2020
    p0.yuv_full_range = 0u;
    p0.transfer_fn = QVX_TRANSFER_PQ;
    qv::core::PixelFrame pf_p0;
    ASSERT_TRUE(qv::app::AdoptQvxDecoderFrame(p0, pf_p0, false));
    EXPECT_EQ(pf_p0.format, qv::core::PixelFormat::P010);
    EXPECT_EQ(pf_p0.color.yuv_matrix, qv::core::YuvMatrix::BT2020);
    EXPECT_FALSE(pf_p0.color.yuv_full_range);
    pf_p0.Release();

    // 3. Reject malformed NV12/P010 (missing uv_pixels, short uv_stride, old struct_size) & verify 0 leaks.
    struct FreeCnt { int calls = 0; } fc;
    auto free_cnt = [](void* c, uint8_t* p) { ++static_cast<FreeCnt*>(c)->calls; delete[] p; };
    QVX_DecoderFrame bad1{};
    bad1.struct_size = QVX_DECODER_FRAME_V3_3_SIZE;
    bad1.width = 8u; bad1.height = 8u; bad1.stride = 8u; bad1.format = QVX_PIXFMT_NV12;
    bad1.pixels = new uint8_t[64]{}; bad1.uv_pixels = nullptr;
    EXPECT_FALSE(qv::core::ValidateQvxDecoderFrame(bad1, free_cnt, &fc));
    QVX_DecoderFrame bad2{};
    bad2.struct_size = QVX_DECODER_FRAME_V3_3_SIZE;
    bad2.width = 8u; bad2.height = 8u; bad2.stride = 16u; bad2.format = QVX_PIXFMT_P010;
    bad2.pixels = new uint8_t[128]{}; bad2.uv_pixels = new uint8_t[16]{}; bad2.uv_stride = 4u;
    EXPECT_FALSE(qv::core::ValidateQvxDecoderFrame(bad2, free_cnt, &fc));
    QVX_DecoderFrame bad3{};
    bad3.struct_size = QVX_DECODER_FRAME_V3_1_SIZE;
    bad3.width = 8u; bad3.height = 8u; bad3.stride = 8u; bad3.format = QVX_PIXFMT_NV12;
    bad3.pixels = new uint8_t[64]{};
    EXPECT_FALSE(qv::core::ValidateQvxDecoderFrame(bad3, free_cnt, &fc));
    EXPECT_EQ(fc.calls, 4);
}

TEST(PluginHostV7Tests, TakeoverConfigZeroLoadLibraryShortCircuit) {
    TempPluginEnv env("takeover");
    fs::create_directories(env.app_plugins / "mock");
    fs::copy_file(QV_MOCK_QVX_PATH, env.app_plugins / "mock" / "mock.qvx", fs::copy_options::overwrite_existing);
    WriteTextFile(env.app_plugins / "mock" / "manifest.json",
                  MakeMockManifest("com.quickview.mock.contributes", "1.2.3", "3.3.0", "mock.qvx", true));

    SpyPluginLoader spy(qv::pal::CreateWin32PluginLoader());
    auto wfs = qv::pal::CreateWin32FileSystem();
    qv::core::ConfigStore cfg;
    cfg.Config().SetPluginParamNumber("com.quickview.mock.contributes", "takeover_builtin", 0.0f);
    auto host = qv::core::CreatePluginHost(&spy, wfs.get(), &cfg);
    ASSERT_TRUE(host->ScanManifestsStatic({{env.app_plugins.string(), false, true, false}}, env.data_root.string(), "en-US"));

    // Disabled takeover_builtin skips OVERRIDE with 0 LoadLibrary calls,
    // while still keeping the enabled plugin available in Pass 3 FALLBACK!
    EXPECT_EQ(host->FindDecoderForExtension(".mock", QVX_DECODER_PRIORITY_OVERRIDE, &cfg), nullptr);
    EXPECT_NE(host->FindDecoderForExtension(".mock", QVX_DECODER_PRIORITY_FALLBACK, &cfg), nullptr);
    qv::codecs::DecodeRequest req{};
    qv::core::PixelFrame pf;
    qv::app::PluginDecodeMeta meta{};
    EXPECT_FALSE(qv::app::TryDecodeWithPlugin(host.get(), &cfg, "dummy.mock", nullptr, 0u, ".mock", req,
                                              QVX_DECODER_PRIORITY_OVERRIDE, pf, meta));
    EXPECT_EQ(spy.load_calls.load(), 0);

    // Disabled plugin is skipped in BOTH OVERRIDE and FALLBACK passes.
    cfg.Config().FindOrAddPluginConfig("com.quickview.mock.contributes").enabled = false;
    EXPECT_EQ(host->FindDecoderForExtension(".mock", QVX_DECODER_PRIORITY_FALLBACK, &cfg), nullptr);
    cfg.Config().FindOrAddPluginConfig("com.quickview.mock.contributes").enabled = true;

    // Re-enabling allows OVERRIDE & native NV12 decode.
    cfg.Config().SetPluginParamNumber("com.quickview.mock.contributes", "takeover_builtin", 1.0f);
    req.allow_yuv_output = true;
    EXPECT_TRUE(qv::app::TryDecodeWithPlugin(host.get(), &cfg, "dummy.mock", nullptr, 0u, ".mock", req,
                                             QVX_DECODER_PRIORITY_OVERRIDE, pf, meta));
    EXPECT_EQ(pf.format, qv::core::PixelFormat::NV12);
    EXPECT_EQ(spy.load_calls.load(), 1);
    host->ShutdownAllSafe();
}

TEST(PluginHostV7Tests, ContributesInfoRowsL2QueryAndFree) {
    TempPluginEnv env("inforows");
    fs::create_directories(env.app_plugins / "mock");
    fs::copy_file(QV_MOCK_QVX_PATH, env.app_plugins / "mock" / "mock.qvx", fs::copy_options::overwrite_existing);
    WriteTextFile(env.app_plugins / "mock" / "manifest.json",
                  MakeMockManifest("com.quickview.mock.contributes", "1.2.3", "3.3.0", "mock.qvx", true));

    SpyPluginLoader spy(qv::pal::CreateWin32PluginLoader());
    auto wfs = qv::pal::CreateWin32FileSystem();
    qv::core::ConfigStore cfg;
    auto host = qv::core::CreatePluginHost(&spy, wfs.get(), &cfg);
    ASSERT_TRUE(host->ScanManifestsStatic({{env.app_plugins.string(), false, true, false}}, env.data_root.string(), "en-US"));

    // Cache round-trip preserves info_row_hooks (QVC1 v2)!
    ASSERT_TRUE(host->ScanManifestsStatic({{env.app_plugins.string(), false, true, false}}, env.data_root.string(), "en-US"));
    EXPECT_TRUE(host->LastScanUsedCache());

    // Non-matching extension -> 0 loads, 0 rows.
    std::vector<qv::core::PluginInfoRowCopy> rows;
    EXPECT_FALSE(host->QueryPluginInfoRows("a.png", ".png", nullptr, rows));
    EXPECT_EQ(spy.load_calls.load(), 0);

    // Matching extension -> queries row & renders in InfoPanel!
    ASSERT_TRUE(host->QueryPluginInfoRows("a.mock", ".mock", nullptr, rows));
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].key_utf8, "Prompt");
    EXPECT_EQ(rows[0].value_utf8, "a mountain sunrise");

    qv::ui::InfoPanel panel;
    qv::ui::InfoPanelData idata{};
    idata.file_name_utf8 = "a.mock";
    idata.plugin_info_rows.push_back({rows[0].key_utf8, rows[0].value_utf8, rows[0].copy_utf8});
    panel.BuildRows(idata, 220.0f, 12.0f, nullptr, 1.0f);
    bool found_row = false;
    for (const auto& r : panel.Rows()) {
        if (r.label == "Prompt" && r.value == "a mountain sunrise" && r.copy_payload == "prompt:a mountain sunrise") {
            found_row = true;
        }
    }
    EXPECT_TRUE(found_row);
    host->ShutdownAllSafe();
}

TEST(PluginHostV7Tests, RealPluginDecoderHeicNv12P010AndMuPdfSmoke) {
    const fs::path plugins_dir = fs::path("out/build/Release-LTO/plugins");
    const fs::path heic_sample = fs::path(L"Local-Files/test_img/Hdr/DJI_1_0616_D.heic");
    const fs::path pdf_sample = fs::path(L"Local-Files/test_img/\x6587\x6863\x6D4B\x8BD5/\x80A1\x7968\x9B54\x6CD5\x5E08" L"2.pdf");
    const std::string heic_u8 = qv::pal::Utf16ToUtf8(std::u16string_view(reinterpret_cast<const char16_t*>(heic_sample.c_str())));
    const std::string pdf_u8 = qv::pal::Utf16ToUtf8(std::u16string_view(reinterpret_cast<const char16_t*>(pdf_sample.c_str())));
    if (!fs::exists(plugins_dir)) {
        GTEST_SKIP() << "Release-LTO plugins directory not present";
    }
    auto loader = qv::pal::CreateWin32PluginLoader();
    auto wfs = qv::pal::CreateWin32FileSystem();
    qv::core::ConfigStore cfg;
    auto host = qv::core::CreatePluginHost(loader.get(), wfs.get(), &cfg);
    TempPluginEnv env("realsmoke");
    ASSERT_TRUE(host->ScanManifestsStatic({{plugins_dir.string(), false, true, false}}, env.data_root.string(), "en-US"));

    if (host->FindPlugin("com.quickview.decoder.media_ffmpeg") && fs::exists(heic_sample)) {
        qv::codecs::DecodeRequest req{};
        req.allow_yuv_output = true;
        qv::core::PixelFrame pf;
        qv::app::PluginDecodeMeta meta{};
        ASSERT_TRUE(qv::app::TryDecodeWithPlugin(host.get(), &cfg, heic_u8, nullptr, 0u, ".heic",
                                                 req, QVX_DECODER_PRIORITY_OVERRIDE, pf, meta));
        EXPECT_TRUE(pf.IsValid());
        EXPECT_TRUE(pf.format == qv::core::PixelFormat::NV12 || pf.format == qv::core::PixelFormat::P010);
        EXPECT_NE(pf.planes[1].ptr, nullptr);
        pf.Release();
    }
    if (host->FindPlugin("com.quickview.decoder.mupdf") && fs::exists(pdf_sample)) {
        qv::codecs::DecodeRequest req{};
        req.allow_yuv_output = false;
        req.page_index = 0u;
        qv::core::PixelFrame pf;
        qv::app::PluginDecodeMeta meta{};
        ASSERT_TRUE(qv::app::TryDecodeWithPlugin(host.get(), &cfg, pdf_u8, nullptr, 0u, ".pdf",
                                                 req, QVX_DECODER_PRIORITY_OVERRIDE, pf, meta));
        EXPECT_TRUE(pf.IsValid());
        EXPECT_GE(meta.page_count, 1u);
        pf.Release();
        const float rect[4] = {0.1f, 0.1f, 0.5f, 0.5f};
        qv::core::PixelFrame roi;
        EXPECT_TRUE(qv::app::TryDecodePluginRegion(host.get(), "com.quickview.decoder.mupdf", pdf_u8,
                                                   0u, rect, 256u, 256u, nullptr, roi));
        EXPECT_EQ(roi.width, 256u);
        roi.Release();
    }
    host->ShutdownAllSafe();
}

TEST(PluginHostV7Tests, FormatRegistryLatencyFormulaAndPortableIsolation) {
    TempPluginEnv env("fmtreg");
    fs::create_directories(env.app_plugins / "mock");
    fs::copy_file(QV_MOCK_QVX_PATH, env.app_plugins / "mock" / "mock.qvx", fs::copy_options::overwrite_existing);
    WriteTextFile(env.app_plugins / "mock" / "manifest.json",
                  "{\n"
                  "  \"schema_version\": 3,\n"
                  "  \"abi_version\": \"3.3.0\",\n"
                  "  \"id\": \"com.quickview.mock.ovr\",\n"
                  "  \"version\": \"1.0.0\",\n"
                  "  \"entry\": \"mock.qvx\",\n"
                  "  \"arch\": \"x64\",\n"
                  "  \"interfaces\": [\"decoder\"],\n"
                  "  \"decoder\": { \"role\": \"document\", \"priority\": \"override\", \"extensions\": [\".jpg\", \".heic\", \".epub\"] }\n"
                  "}\n");

    auto loader = qv::pal::CreateWin32PluginLoader();
    auto wfs = qv::pal::CreateWin32FileSystem();
    qv::core::ConfigStore cfg;
    auto host = qv::core::CreatePluginHost(loader.get(), wfs.get(), &cfg);
    ASSERT_TRUE(host->ScanManifestsStatic({{env.app_plugins.string(), false, true, false}}, env.data_root.string(), "en-US"));

    qv::core::FormatRegistry reg;
    EXPECT_TRUE(reg.SyncAndPersistOverrides(*host, cfg));
    EXPECT_FALSE(reg.IsPluginOverrideActive(".jpg"));
    EXPECT_TRUE(reg.IsPluginOverrideActive(".heic"));
    EXPECT_TRUE(reg.IsPluginOverrideActive(".epub"));
    EXPECT_FALSE(qv::core::FormatRegistry::NeedsPreFrame0Plugin(".jpg", cfg.Config()));
    EXPECT_TRUE(qv::core::FormatRegistry::NeedsPreFrame0Plugin(".heic", cfg.Config()));
    EXPECT_TRUE(qv::core::FormatRegistry::NeedsPreFrame0Plugin(".epub", cfg.Config()));
    EXPECT_TRUE(reg.IsDocument(".epub"));

    const std::string full_json = cfg.SerializeToJsonUtf8();
    EXPECT_NE(full_json.find("active_override_exts"), std::string::npos);
    const std::string port_json = cfg.ExportPortableJsonUtf8();
    EXPECT_EQ(port_json.find("active_override_exts"), std::string::npos);

    cfg.Config().SetPluginParamNumber("com.quickview.mock.ovr", "takeover_jpg", 1.0f);
    EXPECT_TRUE(reg.SyncAndPersistOverrides(*host, cfg));
    EXPECT_TRUE(reg.IsPluginOverrideActive(".jpg"));
    EXPECT_TRUE(qv::core::FormatRegistry::NeedsPreFrame0Plugin(".jpg", cfg.Config()));

    cfg.Config().FindOrAddPluginConfig("com.quickview.mock.ovr").enabled = false;
    EXPECT_TRUE(reg.SyncAndPersistOverrides(*host, cfg));
    EXPECT_FALSE(reg.IsPluginOverrideActive(".jpg"));
    EXPECT_FALSE(reg.IsPluginOverrideActive(".heic"));
    EXPECT_FALSE(reg.IsPluginOverrideActive(".epub"));
    EXPECT_FALSE(reg.IsDocument(".epub"));

    cfg.Config().FindOrAddPluginConfig("com.quickview.mock.ovr").enabled = true;
    reg.SyncFromPluginHost(*host, cfg);
    std::vector<qv::core::OpenFilterGroup> groups;
    reg.BuildOpenDialogFilterGroups({}, "All Supported", groups);
    ASSERT_GE(groups.size(), 7u);
    EXPECT_EQ(std::count(groups[0].extensions.begin(), groups[0].extensions.end(), ".epub"), 1);
    EXPECT_EQ(std::count(groups[6].extensions.begin(), groups[6].extensions.end(), ".epub"), 1);

    host->ShutdownAllSafe();
}

TEST(PluginHostV7Tests, ContributesFullWiringEditorsToolbarAndVisibleIf) {
    TempPluginEnv env("fullwire");
    fs::create_directories(env.app_plugins / "mock");
    fs::copy_file(QV_MOCK_QVX_PATH, env.app_plugins / "mock" / "mock.qvx", fs::copy_options::overwrite_existing);
    WriteTextFile(env.app_plugins / "mock" / "manifest.json",
                  "{\n"
                  "  \"schema_version\": 3,\n"
                  "  \"abi_version\": \"3.3.0\",\n"
                  "  \"id\": \"com.quickview.mock.contributes\",\n"
                  "  \"version\": \"1.2.3\",\n"
                  "  \"entry\": \"mock.qvx\",\n"
                  "  \"arch\": \"x64\",\n"
                  "  \"interfaces\": [\"decoder\", \"image_processor\"],\n"
                  "  \"image_processor\": { \"kind\": \"upscaler\" },\n"
                  "  \"contributes\": {\n"
                  "    \"commands\": [{\n"
                  "      \"id\": \"run\", \"title\": \"Run Mock\", \"when\": \"has_image\", \"bindable\": true\n"
                  "    }],\n"
                  "    \"toolbar\": [\n"
                  "      { \"command\": \"run\", \"mode\": \"compare\", \"order\": 10 },\n"
                  "      { \"command\": \"run\", \"mode\": \"ocr\", \"order\": 20 }\n"
                  "    ],\n"
                  "    \"menus\": [{ \"command\": \"run\", \"group\": \"tools\", \"order\": 10 }]\n"
                  "  }\n"
                  "}\n");

    auto loader = qv::pal::CreateWin32PluginLoader();
    auto wfs = qv::pal::CreateWin32FileSystem();
    qv::core::ConfigStore cfg;
    auto host = qv::core::CreatePluginHost(loader.get(), wfs.get(), &cfg);
    ASSERT_TRUE(host->ScanManifestsStatic({{env.app_plugins.string(), false, true, false}}, env.data_root.string(), "en-US"));

    ASSERT_NE(host->FindPlugin("com.quickview.mock.contributes"), nullptr);
    EXPECT_EQ(host->FindPlugin("com.quickview.mock.contributes")->processor_kind, "upscaler");
    ASSERT_TRUE(host->ScanManifestsStatic({{env.app_plugins.string(), false, true, false}}, env.data_root.string(), "en-US"));
    EXPECT_TRUE(host->LastScanUsedCache());
    EXPECT_EQ(host->FindPlugin("com.quickview.mock.contributes")->processor_kind, "upscaler");

    qv::ui::ToolbarLayoutConfig tb;
    const auto st1 = qv::app::ApplyPluginContributesToUi(*host, tb, cfg);
    EXPECT_EQ(st1.toolbar_added, 2u);
    auto has_cmd = [](const std::vector<qv::ui::ToolbarItemConfig>& v, std::string_view key) {
        for (const auto& it : v) if (it.command_key == key) return true;
        return false;
    };
    EXPECT_TRUE(has_cmd(tb.Items(qv::ui::ToolbarMode::Compare), "ext.com.quickview.mock.contributes.run"));
    EXPECT_TRUE(has_cmd(tb.Items(qv::ui::ToolbarMode::Ocr), "ext.com.quickview.mock.contributes.run"));

    qv::ui::SettingsView sv;
    sv.SetPluginHost(host.get());
    sv.RefreshExtBindableCommands(cfg.Config());
    EXPECT_EQ(sv.ExtBindableCommandCount(), 1u);
    EXPECT_EQ(sv.WheelOptionKeyAt(sv.TotalWheelOptionCount() - 1), "ext.com.quickview.mock.contributes.run");
    EXPECT_EQ(sv.MouseActionOptionKeyAt(static_cast<uint8_t>(qv::core::MouseTrig::MiddleClick),
                                        sv.MouseActionOptionCountEx(static_cast<uint8_t>(qv::core::MouseTrig::MiddleClick)) - 1),
              "ext.com.quickview.mock.contributes.run");

    cfg.Config().FindOrAddPluginConfig("com.quickview.mock.contributes").enabled = false;
    const auto st2 = qv::app::ApplyPluginContributesToUi(*host, tb, cfg);
    EXPECT_EQ(st2.toolbar_added, 0u);
    EXPECT_FALSE(has_cmd(tb.Items(qv::ui::ToolbarMode::Compare), "ext.com.quickview.mock.contributes.run"));
    sv.RefreshExtBindableCommands(cfg.Config());
    EXPECT_EQ(sv.ExtBindableCommandCount(), 0u);

    cfg.Config().FindOrAddPluginConfig("com.quickview.mock.contributes").enabled = true;
    std::vector<qv::core::PluginParamReflect> params;
    ASSERT_TRUE(host->EnsurePluginLoaded("com.quickview.mock.contributes"));
    ASSERT_TRUE(host->QueryPluginParams("com.quickview.mock.contributes", params));
    ASSERT_EQ(params.size(), 7u);
    EXPECT_EQ(params[5].visible_if, "mock_bool=1");
    EXPECT_EQ(params[6].type, QVX_PARAM_TYPE_ACTION);
    EXPECT_TRUE(qv::ui::SettingsView::IsPluginParamVisible(cfg.Config(), "com.quickview.mock.contributes", params, params[5], {}));
    cfg.Config().SetPluginParamNumber("com.quickview.mock.contributes", "mock_bool", 0.0f);
    EXPECT_FALSE(qv::ui::SettingsView::IsPluginParamVisible(cfg.Config(), "com.quickview.mock.contributes", params, params[5], {}));

    std::string osd_seen;
    qv::core::PluginHostCallbacks cb{};
    cb.ctx = &osd_seen;
    cb.on_osd = [](void* c, std::string_view t, uint32_t, float, bool) { *static_cast<std::string*>(c) = std::string(t); };
    host->SetCallbacks(cb);
    EXPECT_EQ(host->ExecuteContributedCommand("com.quickview.mock.contributes", "mock_action", "{}"), QVX_OK);
    EXPECT_EQ(osd_seen, "mock_osd_ok");

    host->ShutdownAllSafe();
}

TEST(PluginHostV7Tests, BookModeReflowRatioMappingAndRealMuPdfReflow) {
    EXPECT_EQ(qv::app::ComputeReflowMappedPage(0u, 1u, 10u), 0u);
    EXPECT_EQ(qv::app::ComputeReflowMappedPage(5u, 10u, 1u), 0u);
    EXPECT_EQ(qv::app::ComputeReflowMappedPage(0u, 10u, 20u), 0u);
    EXPECT_EQ(qv::app::ComputeReflowMappedPage(9u, 10u, 20u), 19u);
    EXPECT_EQ(qv::app::ComputeReflowMappedPage(5u, 10u, 20u), 11u);
    EXPECT_EQ(qv::app::ComputeReflowMappedPage(4u, 9u, 17u), 8u);

    const fs::path plugins_dir("out/build/Release-LTO/plugins");
    const fs::path pdf_sample(L"Local-Files/test_img/\x6587\x6863\x6D4B\x8BD5/\x80A1\x7968\x9B54\x6CD5\x5E08" L"2.pdf");
    if (!fs::exists(plugins_dir) || !fs::exists(pdf_sample)) {
        GTEST_SKIP() << "Release-LTO plugins or PDF sample missing";
    }
    auto loader = qv::pal::CreateWin32PluginLoader();
    auto wfs = qv::pal::CreateWin32FileSystem();
    qv::core::ConfigStore cfg;
    auto host = qv::core::CreatePluginHost(loader.get(), wfs.get(), &cfg);
    TempPluginEnv env("reflow");
    ASSERT_TRUE(host->ScanManifestsStatic({{plugins_dir.string(), false, true, false}}, env.data_root.string(), "en-US"));
    const auto* mupdf = host->FindPlugin("com.quickview.decoder.mupdf");
    ASSERT_NE(mupdf, nullptr);
    EXPECT_FALSE(mupdf->incompatible_abi);
    EXPECT_EQ(mupdf->abi_version.major, 3u);
    EXPECT_EQ(mupdf->abi_version.minor, 3u);
    EXPECT_TRUE(host->EnsurePluginLoaded("com.quickview.decoder.mupdf"));
    EXPECT_TRUE(host->ApplyPluginParamNumber("com.quickview.decoder.mupdf", "font_size", 18.0f));
    const std::string pdf_u8 = qv::pal::Utf16ToUtf8(std::u16string_view(reinterpret_cast<const char16_t*>(pdf_sample.c_str())));
    qv::codecs::DecodeRequest req{};
    req.page_index = 0u;
    qv::core::PixelFrame pf;
    qv::app::PluginDecodeMeta meta{};
    ASSERT_TRUE(qv::app::TryDecodeWithPlugin(host.get(), &cfg, pdf_u8, nullptr, 0u, ".pdf",
                                             req, QVX_DECODER_PRIORITY_OVERRIDE, pf, meta));
    EXPECT_GE(meta.page_count, 1u);
    pf.Release();
    host->ShutdownAllSafe();
}

TEST(PluginHostV7Tests, BookModeSilentNativeTextOnlyAndPassThrough) {
    // 1. Native-only hook chain NEVER invokes Tier 2 or Tier 3.
    struct HookState { bool t1_ok = false; int t2_calls = 0; int t3_calls = 0; } st;
    qv::app::ThreeTierOcrHooks hooks{};
    hooks.ctx = &st;
    hooks.try_native_text = [](void* c, qv::core::OcrDocument& out) -> bool {
        auto* s = static_cast<HookState*>(c);
        if (!s->t1_ok) return false;
        QVX_NormQuad q{{0.1f,0.5f,0.5f,0.1f},{0.1f,0.1f,0.3f,0.3f},0.1f,0.1f,0.5f,0.3f};
        QVX_TextToken tok{q, 0u, 5u, 1.0f, 0u, {}};
        QVX_TextLine ln{q, 0u, 5u, 0u, 1u, 1.0f, QVX_TEXT_FLAG_PARA_END};
        QVX_TextResult tr{sizeof(QVX_TextResult), 0.0f, 1u, &ln, 1u, &tok, 5u, "Hello", nullptr};
        return qv::core::AdoptQvxTextResult(tr, "native", out);
    };
    hooks.try_analyzer_plugin = nullptr;
    hooks.try_winrt_fallback = nullptr;
    qv::core::OcrDocument out_doc;
    EXPECT_FALSE(qv::app::ExecuteThreeTierOcr(hooks, nullptr, out_doc));
    EXPECT_TRUE(out_doc.Empty());
    st.t1_ok = true;
    EXPECT_TRUE(qv::app::ExecuteThreeTierOcr(hooks, nullptr, out_doc));
    ASSERT_FALSE(out_doc.Empty());

    // 2. Built-in OCR settings default & live in native Image group (0 plugins required).
    qv::core::ConfigStore cfg;
    EXPECT_FALSE(cfg.Config().ocr_auto_live_text);
    EXPECT_TRUE(cfg.Config().document_silent_text_select);
    const std::string json = cfg.SerializeToJsonUtf8();
    EXPECT_NE(json.find("document_silent_text_select"), std::string::npos);

    // 3. Silent mode 4px click pass-through & >=4px drag selection on CanvasOverlayView.
    qv::ui::CanvasOverlayView ov;
    qv::ui::CanvasTransformSnapshot tf{};
    tf.viewport_w_px = 1000.0f; tf.viewport_h_px = 1000.0f;
    tf.image_w = 1000.0f; tf.image_h = 1000.0f; tf.zoom_scale = 1.0f;
    ov.SetCanvasTransform(tf);
    ov.SetOcrDocument(out_doc, /*explicit_mode=*/false);

    const auto d1 = ov.OnPointerDown(200.0f, 200.0f, false, 10u, 1u);
    EXPECT_FALSE(d1.consumed);
    const auto m1 = ov.OnPointerMove(202.0f, 201.0f, 11u); // < 4px
    EXPECT_FALSE(m1.consumed);
    const auto u1 = ov.OnPointerUp(202.0f, 201.0f, 12u);
    EXPECT_FALSE(u1.consumed); // Passes straight through for page turn!

    // Drag >= 4px selects text!
    (void)ov.OnPointerDown(150.0f, 200.0f, false, 20u, 1u);
    const auto m2 = ov.OnPointerMove(300.0f, 200.0f, 21u);
    EXPECT_TRUE(m2.consumed);
    EXPECT_TRUE(m2.selection_changed);
    (void)ov.OnPointerUp(300.0f, 200.0f, 22u);
    EXPECT_TRUE(ov.OcrSel().active);

    // Clicking < 4px while selection is active clears selection AND passes through!
    (void)ov.OnPointerDown(200.0f, 200.0f, false, 30u, 1u);
    const auto u3 = ov.OnPointerUp(201.0f, 200.0f, 32u);
    EXPECT_FALSE(u3.consumed);
    EXPECT_FALSE(ov.OcrSel().active);
}

TEST(PluginHostV7Tests, ArchiveContainedDocumentMemoryStreamDecode) {
    const fs::path plugins_dir("out/build/Release-LTO/plugins");
    const fs::path pdf_sample(L"Local-Files/test_img/\x6587\x6863\x6D4B\x8BD5/\x80A1\x7968\x9B54\x6CD5\x5E08" L"2.pdf");
    if (!fs::exists(plugins_dir) || !fs::exists(pdf_sample)) {
        GTEST_SKIP() << "Release-LTO plugins or PDF sample missing";
    }
    const std::string pdf_u8 = qv::pal::Utf16ToUtf8(std::u16string_view(reinterpret_cast<const char16_t*>(pdf_sample.c_str())));
    std::vector<uint8_t> pdf_bytes;
    ASSERT_TRUE(qv::pal::ReadWholeFileBytes(pdf_u8, pdf_bytes));
    ASSERT_GT(pdf_bytes.size(), 128u);

    // Build a minimal stored ZIP in memory containing "book.pdf" with valid IEEE CRC32.
    auto calc_crc32 = [](const std::vector<uint8_t>& buf) -> uint32_t {
        uint32_t c = 0xFFFFFFFFu;
        for (uint8_t b : buf) {
            c ^= b;
            for (int i = 0; i < 8; ++i) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        return ~c;
    };
    std::vector<uint8_t> zip;
    auto push16 = [&](uint16_t v) { zip.push_back(v & 0xFF); zip.push_back((v >> 8) & 0xFF); };
    auto push32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) zip.push_back((v >> (i * 8)) & 0xFF); };
    const std::string ename = "book.pdf";
    const uint32_t crc = calc_crc32(pdf_bytes);
    const uint32_t sz = static_cast<uint32_t>(pdf_bytes.size());
    push32(0x04034B50u); push16(20); push16(0); push16(0); push16(0); push16(0);
    push32(crc); push32(sz); push32(sz); push16(static_cast<uint16_t>(ename.size())); push16(0);
    zip.insert(zip.end(), ename.begin(), ename.end());
    zip.insert(zip.end(), pdf_bytes.begin(), pdf_bytes.end());
    const uint32_t cd_off = static_cast<uint32_t>(zip.size());
    push32(0x02014B50u); push16(20); push16(20); push16(0); push16(0); push16(0); push16(0);
    push32(crc); push32(sz); push32(sz); push16(static_cast<uint16_t>(ename.size())); push16(0); push16(0);
    push16(0); push16(0); push32(0); push32(0);
    zip.insert(zip.end(), ename.begin(), ename.end());
    const uint32_t cd_sz = static_cast<uint32_t>(zip.size()) - cd_off;
    push32(0x06054B50u); push16(0); push16(0); push16(1); push16(1); push32(cd_sz); push32(cd_off); push16(0);

    TempPluginEnv env("archpdf");
    const fs::path zip_path = env.root / "doc.zip";
    { std::ofstream ofs(zip_path, std::ios::binary); ofs.write(reinterpret_cast<const char*>(zip.data()), static_cast<std::streamsize>(zip.size())); }

    auto loader = qv::pal::CreateWin32PluginLoader();
    auto wfs = qv::pal::CreateWin32FileSystem();
    qv::core::ConfigStore cfg;
    auto host = qv::core::CreatePluginHost(loader.get(), wfs.get(), &cfg);
    ASSERT_TRUE(host->ScanManifestsStatic({{plugins_dir.string(), false, true, false}}, env.data_root.string(), "en-US"));
    qv::core::FormatRegistry fmt_reg;
    fmt_reg.SyncFromPluginHost(*host, cfg);
    auto plat = qv::pal::CreateWin32Platform();
    std::vector<uint8_t> extracted;
    std::string ext;
    ASSERT_TRUE(qv::app::ViewerMediaBridge::TryOpenArchiveFirstImage(zip_path.string(), *plat, extracted, ext, &fmt_reg));
    EXPECT_EQ(ext, ".pdf");
    EXPECT_EQ(extracted.size(), pdf_bytes.size());

    qv::codecs::DecodeRequest req{};
    req.page_index = 0u;
    qv::core::PixelFrame pf;
    qv::app::PluginDecodeMeta meta{};
    ASSERT_TRUE(qv::app::TryDecodeWithPlugin(host.get(), &cfg, "book.pdf", extracted.data(), extracted.size(),
                                             ext, req, QVX_DECODER_PRIORITY_OVERRIDE, pf, meta));
    EXPECT_TRUE(pf.IsValid());
    EXPECT_GE(meta.page_count, 1u);
    EXPECT_EQ(host->ActiveLeaseCount("com.quickview.decoder.mupdf"), 0); // Strictly bypassed 2-slot disk LRU!
    pf.Release();

    const float rect[4] = {0.1f, 0.1f, 0.5f, 0.5f};
    qv::core::PixelFrame roi;
    ASSERT_TRUE(qv::app::TryDecodePluginRegionFromMemory(host.get(), "com.quickview.decoder.mupdf", "book.pdf",
                                                         extracted.data(), extracted.size(), 0u, rect, 256u, 256u, nullptr, roi));
    EXPECT_EQ(roi.width, 256u);
    EXPECT_EQ(host->ActiveLeaseCount("com.quickview.decoder.mupdf"), 0);
    roi.Release();
    host->ShutdownAllSafe();
}

TEST(PluginHostV7Tests, DecoderTakeoverLiveOverrideSync) {
    TempPluginEnv env("togglesync");
    fs::create_directories(env.app_plugins / "mock");
    fs::copy_file(QV_MOCK_QVX_PATH, env.app_plugins / "mock" / "mock.qvx", fs::copy_options::overwrite_existing);
    WriteTextFile(env.app_plugins / "mock" / "manifest.json",
                  "{\n"
                  "  \"schema_version\": 3,\n"
                  "  \"abi_version\": \"3.3.0\",\n"
                  "  \"min_host_version\": \"7.0.0\",\n"
                  "  \"id\": \"com.quickview.mock.dec\",\n"
                  "  \"version\": \"1.0.0\",\n"
                  "  \"entry\": \"mock.qvx\",\n"
                  "  \"arch\": \"x64\",\n"
                  "  \"interfaces\": [\"decoder\"],\n"
                  "  \"decoder\": { \"role\": \"image\", \"priority\": \"override\", \"extensions\": [\".heic\", \".pdf\"] }\n"
                  "}\n");
    auto loader = qv::pal::CreateWin32PluginLoader();
    auto wfs = qv::pal::CreateWin32FileSystem();
    qv::core::ConfigStore cfg;
    auto host = qv::core::CreatePluginHost(loader.get(), wfs.get(), &cfg);
    ASSERT_TRUE(host->ScanManifestsStatic({{env.app_plugins.string(), false, true, false}}, env.data_root.string(), "en-US"));

    qv::core::FormatRegistry reg;
    EXPECT_TRUE(reg.SyncAndPersistOverrides(*host, cfg));
    EXPECT_TRUE(reg.IsPluginOverrideActive(".heic"));
    EXPECT_TRUE(reg.IsPluginOverrideActive(".pdf"));

    cfg.Config().SetPluginParamNumber("com.quickview.mock.dec", "takeover_pdf", 0.0f);
    EXPECT_TRUE(reg.SyncAndPersistOverrides(*host, cfg));
    EXPECT_FALSE(reg.IsPluginOverrideActive(".pdf"));
    EXPECT_TRUE(reg.IsPluginOverrideActive(".heic"));

    cfg.Config().SetPluginParamNumber("com.quickview.mock.dec", "takeover_builtin", 0.0f);
    EXPECT_TRUE(reg.SyncAndPersistOverrides(*host, cfg));
    EXPECT_FALSE(reg.IsPluginOverrideActive(".heic"));
    EXPECT_FALSE(reg.IsPluginOverrideActive(".pdf"));
    host->ShutdownAllSafe();
}

TEST(PluginHostV7Tests, ContextMenuPlacesPluginExtItemsAboveSettingsAndExit) {
    TempPluginEnv env("ctxmenu_order");
    fs::create_directories(env.app_plugins / "mock");
    fs::copy_file(QV_MOCK_QVX_PATH, env.app_plugins / "mock" / "mock.qvx", fs::copy_options::overwrite_existing);
    WriteTextFile(env.app_plugins / "mock" / "manifest.json",
                  "{\n"
                  "  \"schema_version\": 3,\n"
                  "  \"abi_version\": \"3.3.0\",\n"
                  "  \"min_host_version\": \"7.0.0\",\n"
                  "  \"id\": \"com.quickview.mock.ctx\",\n"
                  "  \"version\": \"1.0.0\",\n"
                  "  \"entry\": \"mock.qvx\",\n"
                  "  \"arch\": \"x64\",\n"
                  "  \"interfaces\": [\"image_processor\"],\n"
                  "  \"contributes\": {\n"
                  "    \"commands\": [{ \"id\": \"enhance\", \"title_i18n\": { \"en-US\": \"Mock Enhance\" }, \"when\": \"\" }],\n"
                  "    \"menus\": [{ \"command\": \"enhance\", \"group\": \"tools\", \"order\": 10 }]\n"
                  "  }\n"
                  "}\n");

    qv::app::AppServices services{};
    services.platform = qv::pal::CreateWin32Platform();
    services.plugin_loader = qv::pal::CreateWin32PluginLoader();
    services.file_system = qv::pal::CreateWin32FileSystem();
    services.plugin_host = qv::core::CreatePluginHost(
        services.plugin_loader.get(), services.file_system.get(), &services.config_store);
    ASSERT_TRUE(services.plugin_host->ScanManifestsStatic(
        {{env.app_plugins.string(), false, true, false}}, env.data_root.string(), "en-US"));

    qv::app::ViewerSession session(services);
    qv::app::ViewerUiBridge ui_bridge;
    qv::app::UiTelemetryProviders prov{};
    prov.services = &services;
    ui_bridge.AttachProviders(prov);

    auto find_idx = [](const std::vector<qv::ui::ContextMenuItem>& list, std::string_view key) -> int {
        for (size_t i = 0; i < list.size(); ++i) {
            if (list[i].command_key == key) return static_cast<int>(i);
        }
        return -1;
    };

    auto assert_no_bad_seps = [](const std::vector<qv::ui::ContextMenuItem>& list) {
        ASSERT_FALSE(list.empty());
        EXPECT_NE(list.front().type, qv::ui::ContextMenuItemType::Separator);
        EXPECT_NE(list.back().type, qv::ui::ContextMenuItemType::Separator);
        for (size_t i = 1; i < list.size(); ++i) {
            EXPECT_FALSE(list[i - 1].type == qv::ui::ContextMenuItemType::Separator &&
                         list[i].type == qv::ui::ContextMenuItemType::Separator);
        }
    };

    // 1. Default layout: ext.* tools item sits ABOVE Settings and Exit with clean separators.
    std::vector<qv::ui::ContextMenuActionTile> top;
    std::vector<qv::ui::ContextMenuItem> items;
    qv::app::ViewerContextMenu::BuildMenuModel(session, ui_bridge, top, items);
    assert_no_bad_seps(items);
    const int ext_def = find_idx(items, "ext.com.quickview.mock.ctx.enhance");
    const int set_def = find_idx(items, "core.sys.settings");
    const int exit_def = find_idx(items, "core.sys.exit");
    ASSERT_GE(ext_def, 0);
    ASSERT_GE(set_def, 0);
    ASSERT_GE(exit_def, 0);
    EXPECT_LT(ext_def, set_def);
    EXPECT_LT(set_def, exit_def);

    // 2. Custom layout without the newly added ext.* key: ext.* inserted ABOVE Settings/Exit tail anchors,
    //    without duplicating an existing separator right before Settings.
    services.config_store.Mutate(qv::core::kDomGeneral, [](qv::core::AppConfig& c) {
        c.context_menu_layout.top_count = 2u;
        c.context_menu_layout.items.order = {
            "core.file.open",
            "core.file.copy_path",
            "core.submenu.view",
            std::string(qv::core::kContextSeparatorId),
            "core.sys.settings",
            "core.sys.exit",
        };
    });
    top.clear();
    items.clear();
    qv::app::ViewerContextMenu::BuildMenuModel(session, ui_bridge, top, items);
    assert_no_bad_seps(items);
    const int ext_cus = find_idx(items, "ext.com.quickview.mock.ctx.enhance");
    const int set_cus = find_idx(items, "core.sys.settings");
    const int exit_cus = find_idx(items, "core.sys.exit");
    ASSERT_GE(ext_cus, 0);
    ASSERT_GE(set_cus, 0);
    ASSERT_GE(exit_cus, 0);
    EXPECT_LT(ext_cus, set_cus);
    EXPECT_LT(set_cus, exit_cus);

    services.plugin_host->ShutdownAllSafe();
}
