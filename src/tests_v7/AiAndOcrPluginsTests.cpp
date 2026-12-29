#include <gtest/gtest.h>
#include "qv_core/ocr_service.h"
#include "qv_core/pixel_frame.h"
#include "qv_core/plugin_host.h"
#include "qv_pal/platform.h"
#include "qv_rhi/rhi_device.h"
#include "qv_ui/canvas_overlay.h"
#include "qv_ui/toolbar_view.h"
#include "qv_ui/ui_tokens.h"
#include "viewer_ocr_bridge.h"
#include "viewer_sr_bridge.h"
#include "qvx_analyzer.h"
#include "qvx_decoder.h"
#include "qvx_processor.h"
#include <chrono>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

namespace {

using qv::core::OcrDocument;
using qv::core::OcrSelection;

class RecordingBatcher final : public qv::rhi::ISdfUiBatcher {
public:
    void SetGlassBlurEnabled(bool, float) noexcept override {}
    void SetDpiScale(float) noexcept override {}
    void SetAdaptiveGlyphLuma(bool, const float*) noexcept override {}
    void PushPrimitive(const qv::rhi::SdfPrimitive& p) override {
        prims.push_back(p);
        if (p.glass_strength > 0.0f) ++glass_count;
    }
    void PushTexturedQuad(const qv::rhi::UiTexturedQuad&) override {}
    void PushGlyphQuad(const qv::rhi::GlyphQuad&) override {}
    void PushTextRun(std::string_view, float, float, float, float, uint32_t, std::string_view, bool) override {}
    float MeasureTextWidthPx(std::string_view s, float sz, std::string_view, bool) const noexcept override {
        return static_cast<float>(s.size()) * sz * 0.5f;
    }
    bool RegisterVectorIcon(const qv::rhi::IconPathDesc&) override { return true; }
    bool PushVectorIcon(std::string_view, float, float, float, uint32_t) override { return true; }
    uint32_t ActiveGlassCount() const noexcept override { return glass_count; }
    uint32_t ActivePrimitiveCount() const noexcept override { return static_cast<uint32_t>(prims.size()); }
    uint32_t ActiveGlyphCount() const noexcept override { return 0u; }
    void FlushUiPasses(void*) override {}

    std::vector<qv::rhi::SdfPrimitive> prims;
    uint32_t glass_count = 0u;
};

QVX_NormQuad MakeQuad(float x0, float y0, float x1, float y1) {
    QVX_NormQuad q{};
    q.x[0] = x0; q.x[1] = x1; q.x[2] = x1; q.x[3] = x0;
    q.y[0] = y0; q.y[1] = y0; q.y[2] = y1; q.y[3] = y1;
    q.min_x = x0; q.min_y = y0; q.max_x = x1; q.max_y = y1;
    return q;
}

TEST(AiAndOcrPluginsTests, OcrSmartJoinAndSafeUrlValidation) {
    // 1. Safe HTTP/HTTPS URL validator (Audit 04#14)
    EXPECT_TRUE(qv::core::IsSafeHttpUrl("https://example.com/path?a=1&b=2#frag"));
    EXPECT_TRUE(qv::core::IsSafeHttpUrl("http://127.0.0.1:8080/ok"));
    EXPECT_FALSE(qv::core::IsSafeHttpUrl("javascript:alert(1)"));
    EXPECT_FALSE(qv::core::IsSafeHttpUrl("file:///C:/Windows/System32/cmd.exe"));
    EXPECT_FALSE(qv::core::IsSafeHttpUrl("https://good.com@evil.com/phish"));
    EXPECT_FALSE(qv::core::IsSafeHttpUrl("https://example.com/has space"));
    EXPECT_FALSE(qv::core::IsSafeHttpUrl("https://example.com/bad\nline"));
    EXPECT_FALSE(qv::core::IsSafeHttpUrl("https://example.com/bad\\slash"));
    EXPECT_FALSE(qv::core::IsSafeHttpUrl("https://example.com/\"quote\""));
    EXPECT_FALSE(qv::core::IsSafeHttpUrl("https://"));

    // 2. SmartJoinSelectedText: CJK tight joining, Latin space joining, paragraph break
    // UTF-8: "你好" = \xE4\xBD\xA0\xE5\xA5\xBD, "世界" = \xE4\xB8\x96\xE7\x95\x8C
    const std::string pool = "\xE4\xBD\xA0\xE5\xA5\xBD\xE4\xB8\x96\xE7\x95\x8CHelloWorld";
    QVX_TextToken toks[4]{};
    toks[0] = {MakeQuad(0.1f, 0.1f, 0.3f, 0.2f), 0u, 6u, 0.99f, 0u, {}};
    toks[1] = {MakeQuad(0.3f, 0.1f, 0.5f, 0.2f), 6u, 6u, 0.99f, 0u, {}};
    toks[2] = {MakeQuad(0.1f, 0.3f, 0.3f, 0.4f), 12u, 5u, 0.99f, 1u, {}};
    toks[3] = {MakeQuad(0.35f, 0.3f, 0.6f, 0.4f), 17u, 5u, 0.99f, 0u, {}};

    QVX_TextLine lines[2]{};
    lines[0] = {MakeQuad(0.1f, 0.1f, 0.5f, 0.2f), 0u, 12u, 0u, 2u, 0.99f, QVX_TEXT_FLAG_PARA_END};
    lines[1] = {MakeQuad(0.1f, 0.3f, 0.6f, 0.4f), 12u, 10u, 2u, 2u, 0.99f, QVX_TEXT_FLAG_NONE};

    QVX_TextResult tr{};
    tr.struct_size = sizeof(QVX_TextResult);
    tr.line_count = 2u;
    tr.lines = lines;
    tr.token_count = 4u;
    tr.tokens = toks;
    tr.utf8_pool_bytes = static_cast<uint32_t>(pool.size());
    tr.utf8_pool = pool.data();

    OcrDocument doc;
    ASSERT_TRUE(qv::core::AdoptQvxTextResult(tr, "mock", doc));
    const OcrSelection all = qv::core::SelectAll(doc);
    EXPECT_EQ(qv::core::SmartJoinSelectedText(doc, all),
              "\xE4\xBD\xA0\xE5\xA5\xBD\xE4\xB8\x96\xE7\x95\x8C\nHello World");
}

TEST(AiAndOcrPluginsTests, OcrAdoptMalformedBoundsRejected) {
    const std::string pool = "abc";
    QVX_TextLine bad_line{};
    bad_line.utf8_offset = 2u;
    bad_line.utf8_len = 5u; // OOB!
    bad_line.token_start = 0u;
    bad_line.token_count = 0u;

    QVX_TextResult tr{};
    tr.struct_size = sizeof(QVX_TextResult);
    tr.line_count = 1u;
    tr.lines = &bad_line;
    tr.utf8_pool_bytes = static_cast<uint32_t>(pool.size());
    tr.utf8_pool = pool.data();

    OcrDocument doc;
    EXPECT_FALSE(qv::core::AdoptQvxTextResult(tr, "bad", doc));
    EXPECT_TRUE(doc.Empty());

    // Overflowing offset + len check
    bad_line.utf8_offset = 0xFFFFFFF0u;
    bad_line.utf8_len = 0x20u;
    EXPECT_FALSE(qv::core::AdoptQvxTextResult(tr, "bad", doc));
}

TEST(AiAndOcrPluginsTests, OcrThreeTierRoutingAndWinRtFallback) {
    struct MockCtx {
        bool    native_ok = false;
        int32_t analyzer_hr = QVX_E_MISSING_ASSET;
        bool    winrt_ok = false;
        int     calls_native = 0;
        int     calls_analyzer = 0;
        int     calls_winrt = 0;
    };
    auto make_doc = [](const char* tag, OcrDocument& out) {
        out.Clear();
        out.engine_tag = tag;
        out.utf8_pool = "text";
        qv::core::OcrLine l{};
        l.utf8_offset = 0u; l.utf8_len = 4u;
        out.lines.push_back(l);
    };
    qv::app::ThreeTierOcrHooks hooks{};
    hooks.try_native_text = [](void* c, OcrDocument& out) -> bool {
        auto* m = static_cast<MockCtx*>(c);
        ++m->calls_native;
        if (!m->native_ok) return false;
        out.engine_tag = "native"; out.utf8_pool = "pdf"; qv::core::OcrLine l{}; l.utf8_len = 3u; out.lines.push_back(l);
        return true;
    };
    hooks.try_analyzer_plugin = [](void* c, const bool*, OcrDocument& out) -> int32_t {
        auto* m = static_cast<MockCtx*>(c);
        ++m->calls_analyzer;
        if (m->analyzer_hr == QVX_OK) {
            out.engine_tag = "ppocr"; out.utf8_pool = "ocr"; qv::core::OcrLine l{}; l.utf8_len = 3u; out.lines.push_back(l);
        }
        return m->analyzer_hr;
    };
    hooks.try_winrt_fallback = [](void* c, const bool*, OcrDocument& out) -> bool {
        auto* m = static_cast<MockCtx*>(c);
        ++m->calls_winrt;
        if (!m->winrt_ok) return false;
        out.engine_tag = "winrt"; out.utf8_pool = "win"; qv::core::OcrLine l{}; l.utf8_len = 3u; out.lines.push_back(l);
        return true;
    };

    // Case 1: Native wins without calling analyzer or WinRT.
    MockCtx c1{true, QVX_OK, true};
    hooks.ctx = &c1;
    OcrDocument doc;
    EXPECT_TRUE(qv::app::ExecuteThreeTierOcr(hooks, nullptr, doc));
    EXPECT_EQ(doc.engine_tag, "native");
    EXPECT_EQ(c1.calls_analyzer, 0);
    EXPECT_EQ(c1.calls_winrt, 0);

    // Case 2: Native misses -> Analyzer fails QVX_E_MISSING_ASSET -> WinRT fallback wins.
    MockCtx c2{false, QVX_E_MISSING_ASSET, true};
    hooks.ctx = &c2;
    EXPECT_TRUE(qv::app::ExecuteThreeTierOcr(hooks, nullptr, doc));
    EXPECT_EQ(doc.engine_tag, "winrt");
    EXPECT_EQ(c2.calls_native, 1);
    EXPECT_EQ(c2.calls_analyzer, 1);
    EXPECT_EQ(c2.calls_winrt, 1);

    // Case 3: Idle teardown call on empty bridge is safe.
    qv::app::ViewerOcrBridge bridge;
    bridge.ForceIdleTeardownForTesting();
    EXPECT_EQ(bridge.IdleTeardownCount(), 0u);
    (void)make_doc;
}

TEST(AiAndOcrPluginsTests, CanvasOverlayInteractionAndFourPxPassThrough) {
    qv::ui::CanvasOverlayView ov;
    qv::ui::CanvasTransformSnapshot tf{};
    tf.viewport_w_px = 1000.0f; tf.viewport_h_px = 1000.0f;
    tf.image_w = 1000.0f; tf.image_h = 1000.0f; tf.zoom_scale = 1.0f;
    ov.SetCanvasTransform(tf);

    const std::string pool = "AlphaBeta";
    QVX_TextToken toks[2]{};
    toks[0] = {MakeQuad(0.1f, 0.1f, 0.3f, 0.2f), 0u, 5u, 1.0f, 1u, {}};
    toks[1] = {MakeQuad(0.32f, 0.1f, 0.5f, 0.2f), 5u, 4u, 1.0f, 0u, {}};
    QVX_TextLine lines[1]{};
    lines[0] = {MakeQuad(0.1f, 0.1f, 0.5f, 0.2f), 0u, 9u, 0u, 2u, 1.0f, QVX_TEXT_FLAG_PARA_END};
    QVX_TextResult tr{sizeof(QVX_TextResult), 0.0f, 1u, lines, 2u, toks,
                      static_cast<uint32_t>(pool.size()), pool.data(), nullptr};
    OcrDocument doc;
    ASSERT_TRUE(qv::core::AdoptQvxTextResult(tr, "mock", doc));
    ov.SetOcrDocument(std::move(doc), false); // Silent mode

    // Drag < 4px passes straight through!
    auto r1 = ov.OnPointerDown(150.0f, 150.0f, false, 100u, 1u);
    EXPECT_FALSE(r1.consumed);
    auto r2 = ov.OnPointerMove(152.0f, 151.0f, 110u);
    EXPECT_FALSE(r2.consumed);
    EXPECT_FALSE(ov.OcrSel().active);

    // Drag >= 4px selects text!
    auto r3 = ov.OnPointerMove(360.0f, 150.0f, 120u);
    EXPECT_TRUE(r3.consumed);
    EXPECT_TRUE(ov.OcrSel().active);
    EXPECT_EQ(qv::core::SmartJoinSelectedText(ov.OcrDoc(), ov.OcrSel()), "Alpha Beta");
    (void)ov.OnPointerUp(360.0f, 150.0f, 130u);

    // Two-stage Esc: first clears selection, second exits explicit mode.
    ov.SetOcrExplicitMode(true);
    EXPECT_TRUE(ov.HandleEscapeTwoStage());
    EXPECT_FALSE(ov.OcrSel().active);
    EXPECT_TRUE(ov.IsOcrExplicitMode());
    EXPECT_TRUE(ov.HandleEscapeTwoStage());
    EXPECT_FALSE(ov.IsOcrExplicitMode());

    // Double-click word & triple-click paragraph
    EXPECT_TRUE(ov.OnPointerDown(150.0f, 150.0f, false, 200u, 2u).selection_changed);
    EXPECT_EQ(qv::core::SmartJoinSelectedText(ov.OcrDoc(), ov.OcrSel()), "Alpha");
    EXPECT_TRUE(ov.OnPointerDown(150.0f, 150.0f, false, 220u, 3u).selection_changed);
    EXPECT_EQ(qv::core::SmartJoinSelectedText(ov.OcrDoc(), ov.OcrSel()), "Alpha Beta");

    // Shift+LeftDrag ROI rubber-band socket outputs normalized [0,1]
    float captured_roi[4]{};
    bool roi_called = false;
    struct RoiCap { float* out; bool* hit; } cap{captured_roi, &roi_called};
    ov.BeginRoiSelection([](void* c, const float roi[4]) {
        auto* rc = static_cast<RoiCap*>(c);
        std::memcpy(rc->out, roi, sizeof(float) * 4u);
        *rc->hit = true;
    }, &cap);
    EXPECT_TRUE(ov.OnPointerDown(200.0f, 300.0f, true, 300u, 1u).consumed);
    EXPECT_TRUE(ov.OnPointerMove(700.0f, 800.0f, 310u).consumed);

    // Verify ZERO extra glass passes!
    RecordingBatcher batcher;
    qv::ui::UiTokens tokens{};
    tokens.dpi_scale = 1.0f;
    tokens.accent = 0xFF3399FFu;
    ov.SetOcrScanning(true, 1000u);
    ov.Emit(batcher, tokens, 1000.0f, 1000.0f, 1100u);
    EXPECT_GT(batcher.ActivePrimitiveCount(), 0u);
    EXPECT_EQ(batcher.ActiveGlassCount(), 0u);

    const auto up = ov.OnPointerUp(700.0f, 800.0f, 320u);
    EXPECT_TRUE(up.roi_completed);
    EXPECT_TRUE(roi_called);
    EXPECT_NEAR(captured_roi[0], 0.2f, 0.01f);
    EXPECT_NEAR(captured_roi[1], 0.3f, 0.01f);
    EXPECT_NEAR(captured_roi[2], 0.7f, 0.01f);
    EXPECT_NEAR(captured_roi[3], 0.8f, 0.01f);
}

TEST(AiAndOcrPluginsTests, SrBridgeCancelIsolationAndFsrFallback) {
    // 1. Guard checks
    EXPECT_TRUE(qv::app::IsSrInputAllowed({1024u, 768u, false, 1u}));
    EXPECT_FALSE(qv::app::IsSrInputAllowed({0u, 768u, false, 1u}));
    EXPECT_FALSE(qv::app::IsSrInputAllowed({5000u, 768u, false, 1u}));
    EXPECT_FALSE(qv::app::IsSrInputAllowed({4096u, 4096u, false, 1u})); // > 16M pixels
    EXPECT_FALSE(qv::app::IsSrInputAllowed({512u, 512u, true, 1u}));    // WebView SVG
    EXPECT_FALSE(qv::app::IsSrInputAllowed({512u, 512u, false, 201u})); // > 200 anim frames

    // 2. Cancel isolation: cancelled flag set, succeeded == false!
    bool cancel = true;
    const auto r_cancel = qv::app::ExecuteSrPolicy(
        [](void*, const bool*, uint32_t&, uint32_t&, qv::rhi::RhiTextureHandle&) -> int32_t {
            return QVX_E_ABORT;
        }, nullptr, &cancel);
    EXPECT_TRUE(r_cancel.cancelled);
    EXPECT_FALSE(r_cancel.succeeded);

    // 3. Non-cancel error: strict NO spatial FSR downgrade (neural SR only reports failure cleanly)!
    const auto r_oom = qv::app::ExecuteSrPolicy(
        [](void*, const bool*, uint32_t&, uint32_t&, qv::rhi::RhiTextureHandle&) -> int32_t {
            return QVX_E_OUTOFMEMORY;
        }, nullptr, nullptr);
    EXPECT_FALSE(r_oom.cancelled);
    EXPECT_FALSE(r_oom.succeeded);
    EXPECT_EQ(r_oom.error_code, QVX_E_OUTOFMEMORY);

    // 3b. Active preset JSON persistence & ToolbarMode::Ocr / Compare / BookMode scrub layout!
    qv::core::ConfigStore cfg_save;
    cfg_save.Config().FindOrAddPluginConfig("com.quickview.sr.ncnn_vulkan").active_preset = "realesrgan-x4plus";
    const std::string cfg_json = cfg_save.SerializeToJsonUtf8();
    qv::core::ConfigStore cfg_load;
    ASSERT_TRUE(cfg_load.LoadFromJsonBytes(std::span<const uint8_t>(
        reinterpret_cast<const uint8_t*>(cfg_json.data()), cfg_json.size())));
    ASSERT_NE(cfg_load.Config().FindPluginConfig("com.quickview.sr.ncnn_vulkan"), nullptr);
    EXPECT_EQ(cfg_load.Config().FindPluginConfig("com.quickview.sr.ncnn_vulkan")->active_preset, "realesrgan-x4plus");

    qv::ui::ToolbarView tb;
    qv::ui::ToolbarRuntimeState st{};
    qv::ui::Rect cap, scrub, pill, sp;
    std::vector<qv::ui::ToolbarResolvedSlot> slots;
    st.mode = qv::ui::ToolbarMode::Ocr;
    ASSERT_TRUE(tb.ComputeLayout(1280.0f, 800.0f, 1.0f, st, nullptr, cap, scrub, pill, sp, slots));
    EXPECT_EQ(slots.size(), 5u);
    st.mode = qv::ui::ToolbarMode::Compare;
    ASSERT_TRUE(tb.ComputeLayout(1280.0f, 800.0f, 1.0f, st, nullptr, cap, scrub, pill, sp, slots));
    EXPECT_EQ(slots.size(), 3u);
    st.mode = qv::ui::ToolbarMode::Standard;
    st.doc_page_index = 2u;
    st.doc_page_count = 20u;
    ASSERT_TRUE(tb.ComputeLayout(1280.0f, 800.0f, 1.0f, st, nullptr, cap, scrub, pill, sp, slots));
    EXPECT_FALSE(scrub.Empty());
    EXPECT_FALSE(pill.Empty());

    // 4. RHI RunGpuImageProcessor + ReadbackTextureToBgra8 on real D3D11 device (if ready).
    auto rhi = qv::rhi::CreateD3D11RhiDevice(nullptr);
    ASSERT_NE(rhi, nullptr);
    (void)rhi->BeginAsyncInit(nullptr, true);
    for (int i = 0; i < 100 && !rhi->IsGpuReady(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (rhi->IsGpuReady()) {
        auto frame = qv::core::AllocateBgra8Frame(32u, 32u);
        ASSERT_TRUE(frame.IsValid());
        std::memset(frame.planes[0].ptr, 0x80, frame.planes[0].stride * 32u);
        const auto in_tex = rhi->UploadPixelFrame(frame, false);
        ASSERT_NE(in_tex, qv::rhi::kInvalidTexture);

        struct ReenterCtx {
            qv::rhi::IRhiDevice* rhi = nullptr;
            bool invoked = false;
            bool ui_reenter_ok = false;
        } rctx{rhi.get(), false, false};
        const auto out_tex = rhi->RunGpuImageProcessor(
            in_tex, 64u, 64u, false,
            [](void* ctx, void* dev, void* in_t, void* out_t) -> bool {
                auto* rc = static_cast<ReenterCtx*>(ctx);
                rc->invoked = (dev != nullptr && in_t != nullptr && out_t != nullptr);
                // Verify D3D11RhiDevice::mtx_ is UNLOCKED across GPU plugin inference so UI thread never deadlocks!
                (void)rc->rhi->GetLastGpuFrameTimings();
                rc->ui_reenter_ok = true;
                return rc->invoked;
            }, &rctx);
        EXPECT_TRUE(rctx.invoked);
        EXPECT_TRUE(rctx.ui_reenter_ok);
        EXPECT_NE(out_tex, qv::rhi::kInvalidTexture);

        qv::core::PixelFrame readback;
        EXPECT_TRUE(rhi->ReadbackTextureToBgra8(in_tex, 16u, readback));
        EXPECT_TRUE(readback.IsValid());
        EXPECT_EQ(readback.width, 16u);
        EXPECT_EQ(readback.height, 16u);
        EXPECT_FALSE(readback.color.is_premultiplied);

        if (out_tex != qv::rhi::kInvalidTexture) rhi->ReleaseTexture(out_tex);
        rhi->ReleaseTexture(in_tex);
    }
}

TEST(AiAndOcrPluginsTests, RealAiPluginsLoadAndSmoke) {
    namespace fs = std::filesystem;
    const fs::path plugins_root = fs::path(QV_FIXTURES_DIR).parent_path().parent_path() / "out" / "build" / "Release-LTO" / "plugins";
    if (!fs::exists(plugins_root)) GTEST_SKIP() << "Release-LTO plugins dir not found";

    auto find_qvx = [&](const char* filename) -> std::string {
        for (const auto& ent : fs::recursive_directory_iterator(plugins_root)) {
            if (ent.is_regular_file() && ent.path().filename() == filename) {
                return ent.path().string();
            }
        }
        return {};
    };

    auto loader = qv::pal::CreateWin32PluginLoader();
    auto fs_obj = qv::pal::CreateWin32FileSystem();
    qv::core::ConfigStore cfg;
    auto host = qv::core::CreatePluginHost(loader.get(), fs_obj.get(), &cfg);

    using PfnQvxInit = bool (*)(const QVX_HostServices*, const QVX_PluginHeader**);
    auto probe_plugin = [&](const char* fname, uint32_t iface_id, uint32_t iface_ver) {
        const std::string qvx = find_qvx(fname);
        if (qvx.empty()) return;
        void* mod = loader->LoadPluginModule(qvx);
        ASSERT_NE(mod, nullptr) << fname;
        auto fn_init = reinterpret_cast<PfnQvxInit>(loader->ResolveSymbol(mod, "qvx_init"));
        ASSERT_NE(fn_init, nullptr) << fname;
        const QVX_PluginHeader* hdr = nullptr;
        if (fn_init(host->HostServices(), &hdr) && hdr && hdr->get_interface) {
            EXPECT_NE(hdr->get_interface(iface_id, iface_ver), nullptr) << fname;
            std::vector<qv::core::PluginPresetReflect> presets;
            qv::core::PluginSlotCaps caps{};
            EXPECT_TRUE(qv::core::QueryPluginPresetsFromHeader(hdr, presets, &caps)) << fname;
            EXPECT_GT(presets.size(), 0u) << fname;
            if (iface_id == QVX_IFACE_IMAGE_PROCESSOR) {
                EXPECT_EQ(caps.processor_kind, static_cast<uint32_t>(QVX_PROC_KIND_UPSCALER));
                EXPECT_GE(presets.size(), 5u);
            }
        }
    };

    probe_plugin("sr_ncnn_vulkan.qvx", QVX_IFACE_IMAGE_PROCESSOR, QVX_PROCESSOR_INTERFACE_VERSION);
    probe_plugin("ocr_ppocr_ncnn.qvx", QVX_IFACE_ANALYZER, QVX_ANALYZER_INTERFACE_VERSION);

    const std::string mupdf_qvx = find_qvx("decoder_mupdf.qvx");
    const std::string pdf_path = std::string(QV_TEST_IMG_DIR) + "/\xE6\x96\x87\xE6\xA1\xA3\xE6\xB5\x8B\xE8\xAF\x95/\xE8\x82\xA1\xE7\xA5\xA8\xE9\xAD\x94\xE6\xB3\x95\xE5\xB8\x88""2.pdf";
    if (!mupdf_qvx.empty() && fs::exists(fs::path(reinterpret_cast<const char8_t*>(pdf_path.c_str())))) {
        void* mod = loader->LoadPluginModule(mupdf_qvx);
        ASSERT_NE(mod, nullptr);
        auto fn_init = reinterpret_cast<PfnQvxInit>(loader->ResolveSymbol(mod, "qvx_init"));
        ASSERT_NE(fn_init, nullptr);
        const QVX_PluginHeader* hdr = nullptr;
        if (fn_init(host->HostServices(), &hdr) && hdr && hdr->get_interface) {
            auto* vt = static_cast<const QVX_Decoder_VTable*>(
                hdr->get_interface(QVX_IFACE_DECODER, QVX_DECODER_INTERFACE_VERSION));
            ASSERT_NE(vt, nullptr);
            if (vt->struct_size >= QVX_DECODER_VTABLE_V3_2_SIZE &&
                vt->extract_page_text && vt->free_page_text && vt->open_document && vt->close_document) {
                QVX_DecoderDoc doc = nullptr;
                if (vt->open_document(pdf_path.c_str(), nullptr, 0u, &doc) == QVX_OK && doc) {
                    QVX_TextResult tr{};
                    const int32_t hr = vt->extract_page_text(doc, 0u, nullptr, &tr);
                    if (hr == QVX_OK) {
                        OcrDocument od;
                        EXPECT_TRUE(qv::core::AdoptQvxTextResult(tr, "native", od));
                    }
                    vt->free_page_text(doc, &tr);
                    vt->close_document(doc);
                }
            }
        }
    }
}

} // namespace
