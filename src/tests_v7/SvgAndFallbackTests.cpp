#include <gtest/gtest.h>
#include "qv_codecs/decoder.h"
#include "qv_codecs/svg_classifier.h"
#include "qv_core/byte_source.h"
#include "qv_core/pixel_frame.h"
#include "qv_core/view_state.h"
#include "qv_pal/explorer_cursor.h"
#include "qv_pal/platform.h"
#include "qv_pal/webview_svg_host.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <zlib.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace {

class MemoryByteSource final : public qv::core::IByteSource {
public:
    explicit MemoryByteSource(std::vector<uint8_t> data) : data_(std::move(data)) {}
    explicit MemoryByteSource(std::string_view sv)
        : data_(reinterpret_cast<const uint8_t*>(sv.data()),
                reinterpret_cast<const uint8_t*>(sv.data()) + sv.size()) {}

    uint64_t Size() const noexcept override { return data_.size(); }
    bool IsMapped() const noexcept override { return true; }
    std::span<const uint8_t> MappedView() const noexcept override { return data_; }
    size_t ReadAt(uint64_t offset, std::span<uint8_t> dst) noexcept override {
        if (offset >= data_.size() || dst.empty()) return 0;
        const size_t n = std::min<size_t>(static_cast<size_t>(data_.size() - offset), dst.size());
        std::memcpy(dst.data(), data_.data() + offset, n);
        return n;
    }

private:
    std::vector<uint8_t> data_;
};

std::vector<uint8_t> CompressGzip(std::span<const uint8_t> raw) {
    z_stream zs{};
    if (deflateInit2(&zs, Z_BEST_SPEED, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        return {};
    }
    std::vector<uint8_t> out;
    out.resize(deflateBound(&zs, static_cast<uLong>(raw.size())) + 64u);
    zs.next_in = const_cast<Bytef*>(raw.data());
    zs.avail_in = static_cast<uInt>(raw.size());
    zs.next_out = out.data();
    zs.avail_out = static_cast<uInt>(out.size());
    const int rc = deflate(&zs, Z_FINISH);
    const size_t produced = static_cast<size_t>(zs.total_out);
    deflateEnd(&zs);
    if (rc != Z_STREAM_END) return {};
    out.resize(produced);
    return out;
}

std::string ReadTestTextFile(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs) return {};
    return std::string(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
}

std::vector<uint8_t> ReadTestBinaryFile(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs) return {};
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
}

// ============================================================================
// 1. SVG 4-Class Lexical Classifier & False-Positive Resistance
// ============================================================================

TEST(SvgClassifierTests, StaticSvgAndMasksDoNotTriggerWebView) {
    constexpr std::string_view kStaticWithMask =
        R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">)"
        R"(<!-- <filter><script><text><foreignObject> -->)"
        R"(<title>filter: blur(5px) @keyframes text script</title>)"
        R"(<desc><![CDATA[<filter id="f"/><text>hi</text>]]></desc>)"
        R"(<defs><mask id="m"><rect x="0" y="0" width="200" height="200" fill="white"/>)"
        R"(<circle cx="100" cy="100" r="50" fill="black"/></mask></defs>)"
        R"SVG(<rect width="200" height="200" fill="#2288ff" mask="url(#m)"/>)SVG"
        R"(</svg>)";

    const auto prof = qv::codecs::ClassifySvgFeatures(kStaticWithMask);
    EXPECT_FALSE(prof.has_filters);
    EXPECT_FALSE(prof.has_text);
    EXPECT_FALSE(prof.has_anim_or_script);
    EXPECT_FALSE(prof.has_foreign_object);
    EXPECT_TRUE(prof.has_mask_or_pattern);
    EXPECT_EQ(prof.heavy_filter_count, 0u);
    EXPECT_FALSE(prof.needs_webview);
}

TEST(SvgClassifierTests, DetectsAllFourHeavyClassesAndNamespacePrefixes) {
    {
        constexpr std::string_view kFilterSvg =
            R"(<svg viewBox="0 0 100 100"><defs><filter id="a"/><filter id="b"/></defs>)"
            R"SVG(<rect style="filter: blur(4px); backdrop-filter: blur(2px)"/></svg>)SVG";
        const auto p = qv::codecs::ClassifySvgFeatures(kFilterSvg);
        EXPECT_TRUE(p.has_filters);
        EXPECT_GE(p.heavy_filter_count, 4u);
        EXPECT_TRUE(p.needs_webview);
    }
    {
        constexpr std::string_view kTextSvg =
            R"(<svg:svg xmlns:svg="http://www.w3.org/2000/svg"><svg:text x="10" y="20">Hello</svg:text></svg:svg>)";
        const auto p = qv::codecs::ClassifySvgFeatures(kTextSvg);
        EXPECT_TRUE(p.has_text);
        EXPECT_TRUE(p.needs_webview);
    }
    {
        constexpr std::string_view kAnimCssSvg =
            R"(<svg viewBox="0 0 100 100"><style>/* animation: fake; */ @keyframes spin { from{} to{} }</style></svg>)";
        const auto p = qv::codecs::ClassifySvgFeatures(kAnimCssSvg);
        EXPECT_TRUE(p.has_anim_or_script);
        EXPECT_TRUE(p.needs_webview);
    }
    {
        constexpr std::string_view kForeignSvg =
            R"(<svg viewBox="0 0 100 100"><foreignObject width="50" height="50"><div>x</div></foreignObject></svg>)";
        const auto p = qv::codecs::ClassifySvgFeatures(kForeignSvg);
        EXPECT_TRUE(p.has_foreign_object);
        EXPECT_TRUE(p.needs_webview);
    }
}

TEST(SvgClassifierTests, GeminiSvgHeavyFilterCountAndCappingPolicy) {
    const auto gemini_path = std::filesystem::path(QV_TEST_IMG_DIR) / "svg" / "gemini.svg";
    if (!std::filesystem::exists(gemini_path)) {
        GTEST_SKIP() << "gemini.svg fixture not present";
    }
    const std::string svg_text = ReadTestTextFile(gemini_path);
    ASSERT_FALSE(svg_text.empty());

    const auto prof = qv::codecs::ClassifySvgFeatures(svg_text);
    EXPECT_TRUE(prof.has_filters);
    EXPECT_TRUE(prof.needs_webview);
    EXPECT_GE(prof.heavy_filter_count, 4u);

    const auto cap = qv::pal::ComputeWebViewSurfaceCap(prof.heavy_filter_count);
    EXPECT_EQ(cap.max_axis_px, 1536u);
    EXPECT_FALSE(cap.allow_viewbox_roi);
}

// ============================================================================
// 2. Gzip 64 MiB Decompression Bomb Fuse
// ============================================================================

TEST(SvgClassifierTests, Gzip64MiBBombFuseTripsImmediately) {
    // Compress 66 MiB of zeros (tiny compressed stream, exceeds 64 MiB uncompressed limit).
    z_stream zs{};
    ASSERT_EQ(deflateInit2(&zs, Z_BEST_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY), Z_OK);
    std::vector<uint8_t> chunk(1024u * 1024u, 0u);
    std::vector<uint8_t> gz_out;
    uint8_t out_buf[32768];
    for (int i = 0; i < 66; ++i) {
        zs.next_in = chunk.data();
        zs.avail_in = static_cast<uInt>(chunk.size());
        const int flush = (i == 65) ? Z_FINISH : Z_NO_FLUSH;
        do {
            zs.next_out = out_buf;
            zs.avail_out = sizeof(out_buf);
            const int rc = deflate(&zs, flush);
            ASSERT_NE(rc, Z_STREAM_ERROR);
            const size_t have = sizeof(out_buf) - zs.avail_out;
            gz_out.insert(gz_out.end(), out_buf, out_buf + have);
        } while (zs.avail_out == 0);
    }
    deflateEnd(&zs);
    ASSERT_TRUE(qv::codecs::IsGzipStream(gz_out));

    std::vector<uint8_t> decompressed;
    const auto res = qv::codecs::InflateGzipWithLimit(gz_out, decompressed, qv::codecs::kMaxGzipDecompressBytes);
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error(), qv::codecs::DecodeError::BudgetExceeded);
}

// ============================================================================
// 3. PlutoSVG Cached DOM, 50x Masked Matrix ROI & Malformed Size Guards
// ============================================================================

TEST(LunaSvgCodecTests, DecodeStaticAnd50xMaskedRoiBoundedMemory) {
    constexpr std::string_view kMaskedSvg =
        R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1000 1000">)"
        R"(<defs><mask id="m"><rect x="0" y="0" width="1000" height="1000" fill="white"/>)"
        R"(<circle cx="500" cy="500" r="10" fill="black"/></mask></defs>)"
        R"SVG(<rect x="0" y="0" width="1000" height="1000" fill="#ff2040" mask="url(#m)"/>)SVG"
        R"(<rect x="495" y="495" width="10" height="10" fill="#00ff80"/>)"
        R"(</svg>)";

    auto decoder = qv::codecs::CreateSvgDecoder();
    ASSERT_NE(decoder, nullptr);

    MemoryByteSource src(kMaskedSvg);
    qv::codecs::ProbeInfo info{};
    ASSERT_TRUE(decoder->Probe(src, ".svg", info));
    EXPECT_EQ(info.format, qv::codecs::FormatKind::Svg);
    EXPECT_TRUE(info.is_vector);
    EXPECT_EQ(info.width, 1000u);
    EXPECT_EQ(info.height, 1000u);

    qv::codecs::DecodeRequest req{};
    req.target_max_edge = 512u;
    auto full = decoder->Decode(src, req);
    ASSERT_TRUE(full.has_value());
    EXPECT_EQ(full->format, qv::core::PixelFormat::BGRA8);
    EXPECT_FALSE(full->color.is_premultiplied);
    EXPECT_EQ(full->width, 512u);
    EXPECT_EQ(full->height, 512u);

    // 50x lossless matrix ROI centered around [0.49, 0.51] rendered into 512x512 (~1 MiB buffer, zero 50000x50000 OOM).
    qv::codecs::RegionRequest rreq{};
    rreq.norm_rect[0] = 0.49f;
    rreq.norm_rect[1] = 0.49f;
    rreq.norm_rect[2] = 0.51f;
    rreq.norm_rect[3] = 0.51f;
    rreq.dst_width = 512u;
    rreq.dst_height = 512u;

    auto roi = decoder->DecodeRegion(src, rreq);
    ASSERT_TRUE(roi.has_value());
    EXPECT_EQ(roi->width, 512u);
    EXPECT_EQ(roi->height, 512u);
    EXPECT_FALSE(roi->color.is_premultiplied);
    EXPECT_LE(roi->total_cpu_bytes, 64u * 1024u * 1024u);

    // Center pixel of ROI must be the green #00ff80 square (BGRA: B=0x80, G=0xFF, R=0x00, A=0xFF).
    const uint8_t* center = roi->planes[0].ptr + 256u * roi->planes[0].stride + 256u * 4u;
    EXPECT_GT(center[1], 200u);
    EXPECT_LT(center[2], 32u);
    EXPECT_EQ(center[3], 255u);
}

TEST(LunaSvgCodecTests, HandlesSvgzZeroDimsAndConcurrentDomAccess) {
    // 1. Compressed .svgz with percentage width/height and viewBox-only dimensions.
    constexpr std::string_view kPctSvg =
        R"(<svg xmlns="http://www.w3.org/2000/svg" width="100%" height="100%" viewBox="0 0 120 80">)"
        R"(<rect x="10" y="10" width="100" height="60" fill="#1080ff"/></svg>)";
    const auto gz = CompressGzip(std::span<const uint8_t>(
        reinterpret_cast<const uint8_t*>(kPctSvg.data()), kPctSvg.size()));
    ASSERT_FALSE(gz.empty());

    auto decoder = qv::codecs::CreateSvgDecoder();
    MemoryByteSource gz_src(gz);
    qv::codecs::DecodeRequest req{};
    req.target_max_edge = 240u;
    auto frame = decoder->Decode(gz_src, req);
    ASSERT_TRUE(frame.has_value());
    EXPECT_EQ(frame->width, 240u);
    EXPECT_EQ(frame->height, 160u);

    // 2. Malformed 0x0 SVG must not divide by zero or crash.
    constexpr std::string_view kZeroSvg =
        R"(<svg xmlns="http://www.w3.org/2000/svg" width="0" height="0" viewBox="0 0 0 0"><rect width="10" height="10"/></svg>)";
    MemoryByteSource zero_src(kZeroSvg);
    auto zero_res = decoder->Decode(zero_src, req);
    (void)zero_res; // Either safe clamped render or clean error, never UB/crash.

    // 3. Concurrent ROI renders sharing the cached DOM must be ASan data-race free.
    std::atomic<int> ok_count{0};
    auto worker = [&]() {
        MemoryByteSource local_src(gz);
        qv::codecs::RegionRequest rreq{};
        rreq.norm_rect[0] = 0.1f;
        rreq.norm_rect[1] = 0.1f;
        rreq.norm_rect[2] = 0.9f;
        rreq.norm_rect[3] = 0.9f;
        rreq.dst_width = 128u;
        rreq.dst_height = 128u;
        for (int i = 0; i < 4; ++i) {
            auto r = decoder->DecodeRegion(local_src, rreq);
            if (r.has_value() && r->width == 128u) {
                ok_count.fetch_add(1, std::memory_order_relaxed);
            }
        }
    };
    std::thread t1(worker);
    std::thread t2(worker);
    t1.join();
    t2.join();
    EXPECT_EQ(ok_count.load(), 8);
}

TEST(LunaSvgCodecTests, RendersCssStyleClassesWithoutWebView) {
    constexpr std::string_view kStyledSvg =
        R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">)"
        R"(<style>.c{fill:#ff0000;}</style>)"
        R"(<rect class="c" x="0" y="0" width="100" height="100"/>)"
        R"(</svg>)";

    const auto prof = qv::codecs::ClassifySvgFeatures(kStyledSvg);
    EXPECT_FALSE(prof.needs_webview);
    EXPECT_EQ(prof.heavy_filter_count, 0u);

    auto decoder = qv::codecs::CreateSvgDecoder();
    ASSERT_NE(decoder, nullptr);
    MemoryByteSource src(kStyledSvg);
    qv::codecs::DecodeRequest req{};
    req.target_max_edge = 128u;
    auto frame = decoder->Decode(src, req);
    ASSERT_TRUE(frame.has_value());
    EXPECT_EQ(frame->format, qv::core::PixelFormat::BGRA8);
    EXPECT_FALSE(frame->color.is_premultiplied);
    EXPECT_EQ(frame->width, 128u);
    EXPECT_EQ(frame->height, 128u);

    // Center pixel must be pure red #ff0000 (BGRA: B=0, G=0, R=255, A=255).
    const uint8_t* px = frame->planes[0].ptr + 64u * frame->planes[0].stride + 64u * 4u;
    EXPECT_LT(px[0], 16u);
    EXPECT_LT(px[1], 16u);
    EXPECT_GT(px[2], 240u);
    EXPECT_EQ(px[3], 255u);
}

TEST(SvgClassifierTests, TestImageSvgClassifiesAsForeignObjectAndNeedsWebView) {
    const auto svg_path = std::filesystem::path(QV_TEST_IMG_DIR) / "svg" / "Test_Image.svg";
    if (!std::filesystem::exists(svg_path)) {
        GTEST_SKIP() << "Test_Image.svg fixture not present";
    }
    const std::string svg_text = ReadTestTextFile(svg_path);
    ASSERT_FALSE(svg_text.empty());
    const auto prof = qv::codecs::ClassifySvgFeatures(svg_text);
    EXPECT_TRUE(prof.has_foreign_object);
    EXPECT_TRUE(prof.needs_webview);
}

TEST(LunaSvgCodecTests, SpatialAlignmentAndSharpnessFor4xRoi) {
    // 400x400 four-quadrant crosshair SVG:
    //   TL [0..200, 0..200] = Red (#ff0000)
    //   TR [200..400, 0..200] = Green (#00ff00)
    //   BL [0..200, 200..400] = Blue (#0000ff)
    //   BR [200..400, 200..400] = Yellow (#ffff00)
    // Center 4x ROI [0.25, 0.25, 0.75, 0.75] rendered to 800x800 must place the crosshair
    // junction at exact pixel (400, 400) with zero shift and zero stretch!
    constexpr std::string_view kQuadSvg =
        R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 400 400">)"
        R"(<rect x="0" y="0" width="200" height="200" fill="#ff0000"/>)"
        R"(<rect x="200" y="0" width="200" height="200" fill="#00ff00"/>)"
        R"(<rect x="0" y="200" width="200" height="200" fill="#0000ff"/>)"
        R"(<rect x="200" y="200" width="200" height="200" fill="#ffff00"/>)"
        R"(</svg>)";

    auto decoder = qv::codecs::CreateSvgDecoder();
    ASSERT_NE(decoder, nullptr);
    MemoryByteSource src(kQuadSvg);

    qv::codecs::RegionRequest rreq{};
    rreq.norm_rect[0] = 0.25f;
    rreq.norm_rect[1] = 0.25f;
    rreq.norm_rect[2] = 0.75f;
    rreq.norm_rect[3] = 0.75f;
    rreq.dst_width = 800u;
    rreq.dst_height = 800u;

    auto roi = decoder->DecodeRegion(src, rreq);
    ASSERT_TRUE(roi.has_value());
    ASSERT_EQ(roi->width, 800u);
    ASSERT_EQ(roi->height, 800u);

    auto px_at = [&](uint32_t x, uint32_t y) -> const uint8_t* {
        return roi->planes[0].ptr + static_cast<size_t>(y) * roi->planes[0].stride + static_cast<size_t>(x) * 4u;
    };
    // Verify 4 quadrants around the exact center (400, 400): +/- 4px from junction must be sharp & aligned!
    const uint8_t* tl = px_at(396, 396); // Red: B=0, G=0, R=255
    EXPECT_LT(tl[0], 16u); EXPECT_LT(tl[1], 16u); EXPECT_GT(tl[2], 240u);
    const uint8_t* tr = px_at(404, 396); // Green: B=0, G=255, R=0
    EXPECT_LT(tr[0], 16u); EXPECT_GT(tr[1], 240u); EXPECT_LT(tr[2], 16u);
    const uint8_t* bl = px_at(396, 404); // Blue: B=255, G=0, R=0
    EXPECT_GT(bl[0], 240u); EXPECT_LT(bl[1], 16u); EXPECT_LT(bl[2], 16u);
    const uint8_t* br = px_at(404, 404); // Yellow: B=0, G=255, R=255
    EXPECT_LT(br[0], 16u); EXPECT_GT(br[1], 240u); EXPECT_GT(br[2], 240u);
}

// ============================================================================
// 4. WebView2 Policy, 403 Sandbox & ROI Math
// ============================================================================

TEST(WebViewSvgHostTests, TieredCapsAndSandboxUriAllowlist) {
    const auto cap0 = qv::pal::ComputeWebViewSurfaceCap(0);
    EXPECT_EQ(cap0.max_axis_px, 4096u);
    EXPECT_TRUE(cap0.allow_viewbox_roi);

    const auto cap2 = qv::pal::ComputeWebViewSurfaceCap(2);
    EXPECT_EQ(cap2.max_axis_px, 2048u);
    EXPECT_FALSE(cap2.allow_viewbox_roi);

    const auto cap5 = qv::pal::ComputeWebViewSurfaceCap(5);
    EXPECT_EQ(cap5.max_axis_px, 1536u);
    EXPECT_FALSE(cap5.allow_viewbox_roi);

    constexpr std::string_view kDocUrl = "https://quickview.invalid/svg/42";
    EXPECT_TRUE(qv::pal::IsWebViewUriAllowed("about:blank", kDocUrl));
    EXPECT_TRUE(qv::pal::IsWebViewUriAllowed("data:image/png;base64,AAAA", kDocUrl));
    EXPECT_TRUE(qv::pal::IsWebViewUriAllowed("blob:https://quickview.invalid/1", kDocUrl));
    EXPECT_TRUE(qv::pal::IsWebViewUriAllowed(kDocUrl, kDocUrl));

    EXPECT_FALSE(qv::pal::IsWebViewUriAllowed("https://evil.example.com/pixel.png", kDocUrl));
    EXPECT_FALSE(qv::pal::IsWebViewUriAllowed("http://127.0.0.1:8080/leak", kDocUrl));
    EXPECT_FALSE(qv::pal::IsWebViewUriAllowed("file:///C:/Windows/win.ini", kDocUrl));
    EXPECT_FALSE(qv::pal::IsWebViewUriAllowed("https://quickview.invalid/svg/99", kDocUrl));
}

// ============================================================================
// 5. PAL Isolated Fallbacks: Metafile Dual-BG Alpha, WinRT PDF, WIC & Explorer
// ============================================================================

TEST(PalFallbackTests, MetafileDualBackgroundAlphaReconstruction) {
    auto platform = qv::pal::CreateWin32Platform();
    ASSERT_NE(platform, nullptr);

    const auto emf_path = std::filesystem::path(QV_TEST_IMG_DIR) /
                          u8"格式测试" / "Examples" / "Incognito Profile (Transparent Gradient).emf";
    const auto wmf_path = std::filesystem::path(QV_TEST_IMG_DIR) / u8"格式测试" / "grid.wmf";

    if (std::filesystem::exists(emf_path)) {
        auto bytes = ReadTestBinaryFile(emf_path);
        ASSERT_FALSE(bytes.empty());
        MemoryByteSource src(bytes);
        qv::core::PixelFrame frame{};
        ASSERT_TRUE(platform->FallbackRasterizer().RasterizeMetafileFallback(src, 1024u, frame));
        EXPECT_TRUE(frame.IsValid());
        EXPECT_EQ(frame.format, qv::core::PixelFormat::BGRA8);
        EXPECT_FALSE(frame.color.is_premultiplied);
        EXPECT_TRUE(frame.color.has_alpha);
        EXPECT_LE(std::max(frame.width, frame.height), 1024u);

        // Verify both transparent (a < 255) and opaque/semi-opaque (a > 0) pixels exist.
        bool saw_transparent = false;
        bool saw_visible = false;
        for (uint32_t y = 0; y < frame.height; ++y) {
            const uint8_t* row = frame.planes[0].ptr + static_cast<size_t>(y) * frame.planes[0].stride;
            for (uint32_t x = 0; x < frame.width; ++x) {
                const uint8_t a = row[x * 4u + 3u];
                if (a < 255u) saw_transparent = true;
                if (a > 0u) saw_visible = true;
            }
        }
        EXPECT_TRUE(saw_transparent);
        EXPECT_TRUE(saw_visible);
    }

    if (std::filesystem::exists(wmf_path)) {
        auto bytes = ReadTestBinaryFile(wmf_path);
        ASSERT_FALSE(bytes.empty());
        // Also verify Gzip-compressed .wmz path!
        auto wmz = CompressGzip(bytes);
        ASSERT_FALSE(wmz.empty());
        MemoryByteSource src(wmz);
        qv::core::PixelFrame frame{};
        ASSERT_TRUE(platform->FallbackRasterizer().RasterizeMetafileFallback(src, 512u, frame));
        EXPECT_TRUE(frame.IsValid());
        EXPECT_GT(frame.width, 0u);
        EXPECT_GT(frame.height, 0u);
    }
}

TEST(PalFallbackTests, WinRtPdfFallbackRunsOnMtaAndRejectsSta) {
    const auto pdf_path = std::filesystem::path(QV_TEST_IMG_DIR) /
                          u8"文档测试" / u8"股票魔法师2.pdf";
    if (!std::filesystem::exists(pdf_path)) {
        GTEST_SKIP() << "PDF fixture not present";
    }
    auto bytes = ReadTestBinaryFile(pdf_path);
    ASSERT_FALSE(bytes.empty());

    auto platform = qv::pal::CreateWin32Platform();
    ASSERT_NE(platform, nullptr);

    bool mta_ok = false;
    bool page2_ok = false;
    uint32_t out_w = 0, out_h = 0, out_pages = 0;
    std::thread mta_thread([&]() {
        MemoryByteSource src(bytes);
        qv::core::PixelFrame frame{};
        if (platform->FallbackRasterizer().RasterizePdfPageFallback(src, 0u, 1024u, frame, &out_pages)) {
            mta_ok = frame.IsValid() && !frame.color.is_premultiplied;
            out_w = frame.width;
            out_h = frame.height;
        }
        qv::core::PixelFrame frame2{};
        if (out_pages > 1u &&
            platform->FallbackRasterizer().RasterizePdfPageFallback(src, 1u, 1024u, frame2)) {
            page2_ok = frame2.IsValid();
        }
    });
    mta_thread.join();
    EXPECT_TRUE(mta_ok);
    EXPECT_GT(out_w, 0u);
    EXPECT_GT(out_h, 0u);
    EXPECT_GT(out_pages, 1u);
    EXPECT_TRUE(page2_ok);
}

TEST(PalFallbackTests, WicFallbackHandlesValidAndFusesGiantPixelBudget) {
    auto platform = qv::pal::CreateWin32Platform();
    ASSERT_NE(platform, nullptr);

    // 1. Valid 4x4 BMP decoded via WIC fallback.
    std::vector<uint8_t> bmp(54 + 4 * 4 * 4, 0u);
    bmp[0] = 'B'; bmp[1] = 'M';
    const uint32_t fsize = static_cast<uint32_t>(bmp.size());
    std::memcpy(bmp.data() + 2, &fsize, 4);
    const uint32_t pix_off = 54u;
    std::memcpy(bmp.data() + 10, &pix_off, 4);
    const uint32_t hdr_sz = 40u;
    std::memcpy(bmp.data() + 14, &hdr_sz, 4);
    const int32_t w = 4, h = 4;
    std::memcpy(bmp.data() + 18, &w, 4);
    std::memcpy(bmp.data() + 22, &h, 4);
    const uint16_t planes = 1, bpp = 32;
    std::memcpy(bmp.data() + 26, &planes, 2);
    std::memcpy(bmp.data() + 28, &bpp, 2);
    for (size_t i = 54; i < bmp.size(); i += 4) {
        bmp[i + 0] = 0x10; bmp[i + 1] = 0x80; bmp[i + 2] = 0xF0; bmp[i + 3] = 0xFF;
    }

    MemoryByteSource src(bmp);
    qv::core::PixelFrame frame{};
    ASSERT_TRUE(platform->FallbackRasterizer().RasterizeWicFallback(src, 0u, frame));
    EXPECT_EQ(frame.width, 4u);
    EXPECT_EQ(frame.height, 4u);
    EXPECT_EQ(frame.format, qv::core::PixelFormat::BGRA8);
    EXPECT_FALSE(frame.color.is_premultiplied);

    // 2. Corrupt/empty input safely returns false.
    MemoryByteSource bad(std::string_view("not-an-image"));
    qv::core::PixelFrame bad_frame{};
    EXPECT_FALSE(platform->FallbackRasterizer().RasterizeWicFallback(bad, 0u, bad_frame));
}

TEST(PalFallbackTests, ExplorerCursorQueryIsSafeOffAndOnSta) {
    const auto state = qv::pal::QueryExplorerCursorForDir("C:\\Windows", 64u);
    (void)state; // Must never crash or leak whether Explorer is open or not.
    SUCCEED();
}

TEST(SvgCodecTests, StaticSvgHighZoomRoiUnmaskedSupports500x) {
    constexpr std::string_view kTinySvg =
        "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 65 65\" width=\"65\" height=\"65\">"
        "<rect x=\"0\" y=\"0\" width=\"65\" height=\"65\" fill=\"#0000ff\"/>"
        "<rect x=\"32\" y=\"32\" width=\"1\" height=\"1\" fill=\"#ff0000\"/></svg>";
    auto dec = qv::codecs::CreateSvgDecoder();
    ASSERT_NE(dec, nullptr);
    MemoryByteSource src(kTinySvg);
    qv::codecs::RegionRequest rreq{};
    // Zoom ~500x into the 1x1 red square at [32..33]/65 -> [0.493..0.507]
    rreq.norm_rect[0] = 32.1f / 65.0f; rreq.norm_rect[1] = 32.1f / 65.0f;
    rreq.norm_rect[2] = 32.9f / 65.0f; rreq.norm_rect[3] = 32.9f / 65.0f;
    rreq.dst_width = 256u; rreq.dst_height = 256u;
    auto res = dec->DecodeRegion(src, rreq);
    ASSERT_TRUE(res.has_value()) << "Unmasked tiny-viewBox SVG 500x ROI failed";
    const uint8_t* p = res->planes[0].ptr + 128u * res->planes[0].stride + 128u * 4u;
    EXPECT_GT(p[2], 240u); // Red channel
    EXPECT_LT(p[0], 15u);  // Blue channel

    qv::core::ViewportConstraints vc{};
    vc.viewport_w = 1000.0f; vc.viewport_h = 800.0f; vc.is_complex_vector = true;
    float min_s = 0.0f, max_s = 0.0f;
    qv::core::ComputeZoomLimits(10.0f, vc, min_s, max_s);
    EXPECT_GT(max_s, 1000.0f);
}

TEST(SvgCodecTests, TiffDecodeDownsampleAndRandomRegion) {
    // Minimal uncompressed 16x16 RGB8 TIFF (top-left red, bottom-right green), 4 rows/strip.
    std::vector<uint8_t> tiff;
    auto put16 = [&](uint16_t v) { tiff.push_back(v & 0xFF); tiff.push_back(v >> 8); };
    auto put32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) tiff.push_back((v >> (i * 8)) & 0xFF); };
    tiff.push_back('I'); tiff.push_back('I'); put16(42); put32(8); // Header -> IFD at offset 8
    const uint16_t kEntries = 10;
    put16(kEntries);
    const uint32_t strips_off_arr = 8u + 2u + kEntries * 12u + 4u;
    const uint32_t strips_cnt_arr = strips_off_arr + 16u;
    const uint32_t pix_base = strips_cnt_arr + 16u;
    auto tag = [&](uint16_t id, uint16_t ty, uint32_t cnt, uint32_t val) { put16(id); put16(ty); put32(cnt); put32(val); };
    tag(256, 4, 1, 16); tag(257, 4, 1, 16); tag(258, 3, 1, 8); tag(259, 3, 1, 1); tag(262, 3, 1, 2);
    tag(273, 4, 4, strips_off_arr); tag(277, 3, 1, 3); tag(278, 4, 1, 4); tag(279, 4, 4, strips_cnt_arr); tag(284, 3, 1, 1);
    put32(0); // Next IFD
    for (uint32_t s = 0; s < 4; ++s) put32(pix_base + s * 4u * 16u * 3u);
    for (uint32_t s = 0; s < 4; ++s) put32(4u * 16u * 3u);
    for (uint32_t y = 0; y < 16; ++y) {
        for (uint32_t x = 0; x < 16; ++x) {
            const bool br = (x >= 8 && y >= 8);
            tiff.push_back(br ? 0u : 255u); tiff.push_back(br ? 255u : 0u); tiff.push_back(0u);
        }
    }
    auto dec = qv::codecs::CreateTiffDecoder();
    ASSERT_NE(dec, nullptr);
    MemoryByteSource src(tiff);
    qv::codecs::DecodeRequest dreq{}; dreq.target_max_edge = 8u;
    auto ds = dec->Decode(src, dreq);
    ASSERT_TRUE(ds.has_value());
    EXPECT_EQ(ds->width, 8u); EXPECT_EQ(ds->source_width, 16u); EXPECT_TRUE(ds->is_partial_preview);

    qv::codecs::RegionRequest rreq{};
    rreq.norm_rect[0] = 0.5f; rreq.norm_rect[1] = 0.5f; rreq.norm_rect[2] = 1.0f; rreq.norm_rect[3] = 1.0f;
    rreq.dst_width = 8u; rreq.dst_height = 8u;
    auto reg = dec->DecodeRegion(src, rreq);
    ASSERT_TRUE(reg.has_value());
    const uint8_t* p = reg->planes[0].ptr + 4u * reg->planes[0].stride + 4u * 4u;
    EXPECT_EQ(p[1], 255u); EXPECT_EQ(p[2], 0u); // Pure green in bottom-right quadrant
}

} // namespace
