#include "qv_core/command_bus.h"
#include "qv_core/config_store.h"
#include "qv_core/hotkey_table.h"
#include "qv_core/plugin_host.h"
#include "qv_pal/platform.h"
#include "qv_ui/icon_library.h"
#include "qv_ui/settings_view.h"
#include "qv_ui/toolbar_view.h"
#include "viewer_plugin_bridge.h"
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
        nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr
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
    WriteTextFile(env.app_plugins / "v30" / "legacy_v30.qvx", "stub");
    WriteTextFile(env.app_plugins / "v30" / "manifest.json", MakeMockManifest("com.quickview.mock.v30", "1.0.0", "3.0.0", "legacy_v30.qvx", false));

    const fs::path mock_src(QV_MOCK_QVX_PATH);
    ASSERT_TRUE(fs::exists(mock_src));
    fs::create_directories(env.app_plugins / "v33");
    fs::copy_file(mock_src, env.app_plugins / "v33" / "mock_contributes.qvx", fs::copy_options::overwrite_existing);
    WriteTextFile(env.app_plugins / "v33" / "manifest.json",
                  MakeMockManifest("com.quickview.mock.contributes", "1.2.3", "3.3.0", "mock_contributes.qvx", true));

    V30StubState v30_state{};
    g_v30_state = &v30_state;
    auto real_loader = qv::pal::CreateWin32PluginLoader();
    HybridV30Loader loader(real_loader.get());
    auto wfs = qv::pal::CreateWin32FileSystem();
    qv::core::ConfigStore cfg;
    auto host = qv::core::CreatePluginHost(&loader, wfs.get(), &cfg);
    ASSERT_TRUE(host->ScanManifestsStatic({{env.app_plugins.string(), false, true, false}}, env.data_root.string(), "en-US"));

    // v3.0 loads cleanly and skips execute_command safely.
    ASSERT_TRUE(host->EnsurePluginLoaded("com.quickview.mock.v30"));
    EXPECT_EQ(v30_state.init_calls, 1);
    EXPECT_EQ(host->ExecuteContributedCommand("com.quickview.mock.v30", "run", "{}"), QVX_E_NOTIMPL);

    // v3.3 execute_command fires host->show_osd!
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
    EXPECT_EQ(view.ReflectedParamCount("com.quickview.mock.contributes"), 5u);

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
    // PluginList height: 34dp bar + 8dp gap + 58dp card hdr + 2*24dp groups + 5*38dp params + 12dp pad = 350dp.
    const float auto_upd_y = panel.y + qv::ui::SettingsView::kTopBarDp + 10.0f + 4.0f + 350.0f +
                             qv::ui::SettingsView::kRowHeightDp * 0.5f;
    const float auto_upd_x = panel.Right() - 22.0f - 10.0f - 8.0f - 21.0f;
    const bool prev_au = loaded.Config().auto_update_plugins;
    const auto click_au = view.OnPointerDown(auto_upd_x, auto_upd_y, 1024.0f, 768.0f, tok, loaded.Config());
    EXPECT_TRUE(click_au.config_changed);
    EXPECT_NE(loaded.Config().auto_update_plugins, prev_au);

    host->ShutdownAllSafe();
}
