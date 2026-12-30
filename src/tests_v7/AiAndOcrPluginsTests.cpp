#include <gtest/gtest.h>
#include "qv_core/hotkey_table.h"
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
    void PushTextRun(std::string_view t, float, float, float, float, uint32_t, std::string_view, bool) override {
        text_runs.emplace_back(t);
    }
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
    std::vector<std::string>           text_runs;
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

TEST(AiAndOcrPluginsTests, CanvasOverlayDualTrackHighlightsHoverCursorAndUrlPill) {
    qv::ui::CanvasOverlayView ov;
    qv::ui::CanvasTransformSnapshot tf{};
    tf.viewport_w_px = 1000.0f; tf.viewport_h_px = 1000.0f;
    tf.image_w = 1000.0f; tf.image_h = 1000.0f; tf.zoom_scale = 1.0f;
    ov.SetCanvasTransform(tf);

    const std::string pool = "Hellohttps://example.com";
    QVX_TextToken toks[2]{};
    toks[0] = {MakeQuad(0.1f, 0.1f, 0.4f, 0.2f), 0u, 5u, 1.0f, 0u, {}};
    toks[1] = {MakeQuad(0.1f, 0.3f, 0.6f, 0.4f), 5u, 19u, 1.0f, 0u, {}};
    QVX_TextLine lines[2]{};
    lines[0] = {MakeQuad(0.1f, 0.1f, 0.4f, 0.2f), 0u, 5u, 0u, 1u, 1.0f, QVX_TEXT_FLAG_NONE};
    lines[1] = {MakeQuad(0.1f, 0.3f, 0.6f, 0.4f), 5u, 19u, 1u, 1u, 1.0f, QVX_TEXT_FLAG_URL};
    QVX_TextResult tr{sizeof(QVX_TextResult), 0.0f, 2u, lines, 2u, toks,
                      static_cast<uint32_t>(pool.size()), pool.data(), nullptr};
    OcrDocument doc;
    ASSERT_TRUE(qv::core::AdoptQvxTextResult(tr, "mock", doc));
    ov.SetOcrDocument(std::move(doc), false); // Silent mode first

    qv::ui::UiTokens tokens{};
    tokens.dpi_scale = 1.0f;
    tokens.accent = 0xFF2288EEu;
    tokens.is_dark = false; // White PDF scenario!

    // 1. Silent mode without hover/selection emits 0 primitives (zero clutter).
    RecordingBatcher silent_b;
    ov.Emit(silent_b, tokens, 1000.0f, 1000.0f, 100u);
    EXPECT_EQ(silent_b.ActivePrimitiveCount(), 0u);
    EXPECT_EQ(silent_b.ActiveGlassCount(), 0u);

    // 2. Hover plain text in silent mode -> IBeam cursor, still 0 idle boxes.
    const auto mv_text = ov.OnPointerMove(200.0f, 150.0f, 110u);
    EXPECT_EQ(mv_text.cursor, qv::core::CursorShape::IBeam);
    EXPECT_EQ(ov.HoveredLineIndex(), 0);
    RecordingBatcher silent_hov_b;
    ov.Emit(silent_hov_b, tokens, 1000.0f, 1000.0f, 120u);
    EXPECT_EQ(silent_hov_b.ActivePrimitiveCount(), 0u);

    // 3. Hover URL line -> Hand cursor + URL preview pill (0 glass passes).
    const auto mv_url = ov.OnPointerMove(200.0f, 350.0f, 130u);
    EXPECT_EQ(mv_url.cursor, qv::core::CursorShape::Hand);
    EXPECT_EQ(ov.HoveredUrl(), "https://example.com");
    RecordingBatcher url_b;
    ov.Emit(url_b, tokens, 1000.0f, 1000.0f, 140u);
    EXPECT_EQ(url_b.ActiveGlassCount(), 0u);
    EXPECT_GE(url_b.ActivePrimitiveCount(), 1u);
    ASSERT_EQ(url_b.text_runs.size(), 1u);
    EXPECT_EQ(url_b.text_runs[0], "https://example.com");

    // 4. Explicit OCR mode: accent-tinted non-white line box (~10% fill / ~36% border).
    ov.SetOcrExplicitMode(true);
    (void)ov.OnPointerMove(800.0f, 800.0f, 150u); // Clear hover
    RecordingBatcher exp_b;
    ov.Emit(exp_b, tokens, 1000.0f, 1000.0f, 160u);
    EXPECT_EQ(exp_b.ActiveGlassCount(), 0u);
    ASSERT_EQ(exp_b.prims.size(), 2u);
    EXPECT_EQ(exp_b.prims[0].fill_rgba8, qv::ui::ScaleColorAlpha(tokens.accent, 0.10f));
    EXPECT_EQ(exp_b.prims[0].border_rgba8, qv::ui::ScaleColorAlpha(tokens.accent, 0.36f));
    EXPECT_NE(exp_b.prims[0].fill_rgba8, 0x18FFFFFFu); // Must never be white-on-white!

    // 5. Explicit OCR mode hover deepens plain text line (~20% fill / ~72% border).
    const auto exp_hov = ov.OnPointerMove(200.0f, 150.0f, 170u);
    EXPECT_TRUE(exp_hov.needs_redraw);
    EXPECT_EQ(exp_hov.cursor, qv::core::CursorShape::IBeam);
    RecordingBatcher exp_hov_b;
    ov.Emit(exp_hov_b, tokens, 1000.0f, 1000.0f, 180u);
    EXPECT_EQ(exp_hov_b.ActiveGlassCount(), 0u);
    ASSERT_EQ(exp_hov_b.prims.size(), 2u);
    EXPECT_EQ(exp_hov_b.prims[0].fill_rgba8, qv::ui::ScaleColorAlpha(tokens.accent, 0.20f));
    EXPECT_EQ(exp_hov_b.prims[0].border_rgba8, qv::ui::ScaleColorAlpha(tokens.accent, 0.72f));

    // 6. Compare divider hover returns SizeWE; armed ROI returns Crosshair.
    ov.SetCompareDivider(true, 0.5f);
    EXPECT_EQ(ov.OnPointerMove(500.0f, 500.0f, 190u).cursor, qv::core::CursorShape::SizeWE);
    ov.SetCompareDivider(false, 0.5f);
    ov.BeginRoiSelection(nullptr, nullptr);
    EXPECT_EQ(ov.OnPointerMove(100.0f, 100.0f, 200u).cursor, qv::core::CursorShape::Crosshair);
    EXPECT_TRUE(ov.OnPointerLeave());
    EXPECT_EQ(ov.HoveredLineIndex(), -1);
    EXPECT_TRUE(ov.HoveredUrl().empty());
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
    QVX_HostServices fallback_hs{};
    fallback_hs.struct_size = sizeof(QVX_HostServices);
    fallback_hs.abi_version = QVX_ABI_VERSION_CURRENT;
    const QVX_HostServices* init_hs = host->HostServices() ? host->HostServices() : &fallback_hs;
    auto probe_plugin = [&](const char* fname, uint32_t iface_id, uint32_t iface_ver) {
        const std::string qvx = find_qvx(fname);
        if (qvx.empty()) return;
        void* mod = loader->LoadPluginModule(qvx);
        ASSERT_NE(mod, nullptr) << fname;
        auto fn_init = reinterpret_cast<PfnQvxInit>(loader->ResolveSymbol(mod, "qvx_init"));
        ASSERT_NE(fn_init, nullptr) << fname;
        const QVX_PluginHeader* hdr = nullptr;
        if (fn_init(init_hs, &hdr) && hdr && hdr->get_interface) {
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

TEST(AiAndOcrPluginsTests, SrPluginV040ContributesReverseActionAndVisibleIf) {
    namespace fs = std::filesystem;
    const fs::path sr_dir = fs::path(QV_FIXTURES_DIR).parent_path().parent_path() / "out" / "build" / "Release-LTO" / "plugins" / "sr" / "sr_ncnn_vulkan";
    if (!fs::exists(sr_dir / "sr_ncnn_vulkan.qvx") || !fs::exists(sr_dir / "manifest.json")) {
        GTEST_SKIP() << "sr_ncnn_vulkan v0.4.0 not built";
    }
    auto loader = qv::pal::CreateWin32PluginLoader();
    auto wfs = qv::pal::CreateWin32FileSystem();
    qv::core::ConfigStore cfg;
    auto host = qv::core::CreatePluginHost(loader.get(), wfs.get(), &cfg);
    const fs::path data_root = fs::temp_directory_path() / "qv_sr_v040_test_data";
    std::error_code ec; fs::create_directories(data_root, ec);
    ASSERT_TRUE(host->ScanManifestsStatic({{sr_dir.parent_path().string(), false, true, false}}, data_root.string(), "en-US"));

    const auto* desc = host->FindPlugin("com.quickview.sr.ncnn_vulkan");
    ASSERT_NE(desc, nullptr);
    EXPECT_EQ(desc->abi_version.major, 3u);
    EXPECT_EQ(desc->abi_version.minor, 3u);
    EXPECT_TRUE(desc->has_min_host_version);
    EXPECT_EQ(desc->min_host_version.major, 7u);
    EXPECT_FALSE(desc->incompatible_abi);
    ASSERT_EQ(desc->commands.size(), 1u);
    EXPECT_EQ(desc->commands[0].id, "ext.com.quickview.sr.ncnn_vulkan.upscale");
    EXPECT_TRUE(desc->commands[0].bindable);
    EXPECT_FALSE(desc->commands[0].icon_svg_path.empty());
    ASSERT_EQ(desc->menu_items.size(), 1u);
    EXPECT_EQ(desc->menu_items[0].group, "tools");
    ASSERT_EQ(desc->keybindings.size(), 1u);
    EXPECT_EQ(desc->keybindings[0].vk, static_cast<uint16_t>('S'));
    EXPECT_EQ(desc->keybindings[0].modifiers, qv::core::kHkModShift);

    struct ActionCap {
        qv::core::IPluginHost* host = nullptr;
        bool called = false;
        std::string pid{};
        std::string action{};
        std::string params{};
    } cap{host.get()};
    qv::core::PluginHostCallbacks cbs{};
    cbs.ctx = &cap;
    cbs.on_host_action = [](void* c, std::string_view pid, std::string_view act, std::string_view json) -> int32_t {
        auto* a = static_cast<ActionCap*>(c);
        a->called = true;
        a->pid.assign(pid);
        a->action.assign(act);
        a->params.assign(json);
        // Must execute unlocked so querying PluginHost inside handler never deadlocks.
        EXPECT_NE(a->host->FindPlugin(pid), nullptr);
        return QVX_OK;
    };
    host->SetCallbacks(cbs);

    ASSERT_TRUE(host->EnsurePluginLoaded("com.quickview.sr.ncnn_vulkan"));
    std::vector<qv::core::PluginParamReflect> params;
    ASSERT_TRUE(host->QueryPluginParams("com.quickview.sr.ncnn_vulkan", params));
    ASSERT_EQ(params.size(), 6u);
    EXPECT_EQ(params[0].id, "auto_trigger");
    EXPECT_EQ(params[1].id, "auto_max_width");
    EXPECT_EQ(params[1].visible_if, "auto_trigger=1");
    EXPECT_TRUE(params[1].format_str.starts_with("0="));
    EXPECT_EQ(params[2].id, "auto_max_height");
    EXPECT_EQ(params[2].visible_if, "auto_trigger=1");
    EXPECT_TRUE(params[2].format_str.starts_with("0="));
    EXPECT_EQ(params[3].id, "debounce_ms");
    EXPECT_EQ(params[3].visible_if, "auto_trigger=1");
    EXPECT_EQ(params[4].id, "open_in_compare");
    EXPECT_EQ(params[5].id, "tile_size");
    EXPECT_TRUE(params[5].format_str.starts_with("0="));
    EXPECT_EQ(desc->commands[0].icon_svg_path.back(), 'Z');

    EXPECT_EQ(host->ExecuteContributedCommand("com.quickview.sr.ncnn_vulkan", "upscale", "{\"open_compare\":false}"), QVX_OK);
    EXPECT_TRUE(cap.called);
    EXPECT_EQ(cap.pid, "com.quickview.sr.ncnn_vulkan");
    EXPECT_EQ(cap.action, "image_processor.run");
    EXPECT_EQ(cap.params, "{\"open_compare\":false}");

    // Strict v3.3 ABI gate: old v3.0 host services must be rejected cleanly by qvx_init.
    using PfnQvxInit = bool (*)(const QVX_HostServices*, const QVX_PluginHeader**);
    void* mod = loader->LoadPluginModule((sr_dir / "sr_ncnn_vulkan.qvx").string());
    ASSERT_NE(mod, nullptr);
    auto fn_init = reinterpret_cast<PfnQvxInit>(loader->ResolveSymbol(mod, "qvx_init"));
    ASSERT_NE(fn_init, nullptr);
    QVX_HostServices old_hs{};
    old_hs.struct_size = static_cast<uint32_t>(QVX_HOST_SERVICES_V3_0_SIZE);
    old_hs.abi_version = QVX_ABI_VERSION;
    const QVX_PluginHeader* out_hdr = nullptr;
    EXPECT_FALSE(fn_init(&old_hs, &out_hdr));
    host->ShutdownAllSafe();
    fs::remove_all(data_root, ec);
}

TEST(AiAndOcrPluginsTests, SrDynamicStretchRoutingAndFastSwitchCache) {
    EXPECT_FLOAT_EQ(qv::app::ComputeSrViewportStretchRatio(0.8f, false), 2.0f);
    EXPECT_FLOAT_EQ(qv::app::ComputeSrViewportStretchRatio(1.0f, false), 2.0f);
    EXPECT_FLOAT_EQ(qv::app::ComputeSrViewportStretchRatio(2.8f, true), 2.8f);

    qv::core::ConfigStore cfg;
    const auto def_p = qv::app::ReadSrPluginSchedulingParams(cfg.Config(), "com.quickview.sr.ncnn_vulkan");
    EXPECT_FALSE(def_p.auto_trigger);
    EXPECT_EQ(def_p.auto_max_width, 1080);
    EXPECT_EQ(def_p.auto_max_height, 1080);
    EXPECT_EQ(def_p.debounce_ms, 150);
    EXPECT_TRUE(def_p.open_in_compare);
    cfg.Config().SetPluginParamNumber("com.quickview.sr.ncnn_vulkan", "auto_trigger", 1.0f);
    cfg.Config().SetPluginParamNumber("com.quickview.sr.ncnn_vulkan", "debounce_ms", 250.0f);
    cfg.Config().SetPluginParamNumber("com.quickview.sr.ncnn_vulkan", "open_in_compare", 0.0f);
    const auto mod_p = qv::app::ReadSrPluginSchedulingParams(cfg.Config(), "com.quickview.sr.ncnn_vulkan");
    EXPECT_TRUE(mod_p.auto_trigger);
    EXPECT_EQ(mod_p.debounce_ms, 250);
    EXPECT_FALSE(mod_p.open_in_compare);

    qv::app::SrCacheMatchQuery q{true, "a.png", "p1", "auto", 4.0f, "a.png", "p1", "auto", 2.5f};
    EXPECT_TRUE(qv::app::CanFastSwitchCachedSr(q));
    q.cached_scale_factor = 2.0f; q.required_scale = 3.0f;
    EXPECT_FALSE(qv::app::CanFastSwitchCachedSr(q));
    q.cached_scale_factor = 4.0f; q.required_scale = 2.5f;
    q.cur_preset_id = "x4plus";
    EXPECT_FALSE(qv::app::CanFastSwitchCachedSr(q));
    q.cur_preset_id = "auto"; q.cur_path = "b.png";
    EXPECT_FALSE(qv::app::CanFastSwitchCachedSr(q));
    q.cur_path = "a.png"; q.has_cached_tex = false;
    EXPECT_FALSE(qv::app::CanFastSwitchCachedSr(q));

    namespace fs = std::filesystem;
    const fs::path qvx = fs::path(QV_FIXTURES_DIR).parent_path().parent_path() / "out" / "build" / "Release-LTO" / "plugins" / "sr" / "sr_ncnn_vulkan" / "sr_ncnn_vulkan.qvx";
    if (!fs::exists(qvx)) GTEST_SKIP() << "sr_ncnn_vulkan.qvx not found";
    auto loader = qv::pal::CreateWin32PluginLoader();
    auto wfs = qv::pal::CreateWin32FileSystem();
    auto host = qv::core::CreatePluginHost(loader.get(), wfs.get(), &cfg);
    using PfnQvxInit = bool (*)(const QVX_HostServices*, const QVX_PluginHeader**);
    void* mod = loader->LoadPluginModule(qvx.string());
    ASSERT_NE(mod, nullptr);
    auto fn_init = reinterpret_cast<PfnQvxInit>(loader->ResolveSymbol(mod, "qvx_init"));
    ASSERT_NE(fn_init, nullptr);
    QVX_HostServices valid_hs{};
    valid_hs.struct_size = sizeof(QVX_HostServices);
    valid_hs.abi_version = QVX_ABI_VERSION_CURRENT;
    const QVX_PluginHeader* hdr = nullptr;
    ASSERT_TRUE(fn_init(&valid_hs, &hdr));
    ASSERT_NE(hdr, nullptr);
    const auto* vt = static_cast<const QVX_Processor_VTable*>(
        hdr->get_interface(QVX_IFACE_IMAGE_PROCESSOR, QVX_PROCESSOR_INTERFACE_VERSION));
    ASSERT_NE(vt, nullptr);
    ASSERT_NE(vt->query_output_size, nullptr);
    uint32_t ow = 0u, oh = 0u;
    vt->query_output_size("realesr-animevideov3-auto", 256u, 256u, 1.5f, &ow, &oh);
    EXPECT_EQ(ow, 512u); EXPECT_EQ(oh, 512u);
    vt->query_output_size("realesr-animevideov3-auto", 256u, 256u, 2.8f, &ow, &oh);
    EXPECT_EQ(ow, 768u); EXPECT_EQ(oh, 768u);
    vt->query_output_size("realesr-animevideov3-auto", 256u, 256u, 3.6f, &ow, &oh);
    EXPECT_EQ(ow, 1024u); EXPECT_EQ(oh, 1024u);
}

} // namespace
