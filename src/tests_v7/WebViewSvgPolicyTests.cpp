#include <gtest/gtest.h>
#include "qv_core/byte_source.h"
#include "qv_core/pixel_frame.h"
#include "qv_pal/platform.h"
#include "qv_pal/webview_svg_host.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

namespace {

TEST(WebViewSvgPolicyTests, TrackBSmallViewBoxUpscalesToCappedFullResolution) {
    // Regression: gemini.svg (viewBox 65x65, heavy_filter_count >= 4) must render directly at
    // 1536x1536 @ R=1.0 instead of 81x81px (65 * 1.25) mosaic.
    const auto gemini_sz = qv::pal::ComputeWebViewInitialSurfaceSize(
        65.0f, 65.0f, /*heavy_filter_count=*/6u, 1280u, 720u, 16384u);
    EXPECT_TRUE(gemini_sz.is_track_b);
    EXPECT_EQ(gemini_sz.width, 1536u);
    EXPECT_EQ(gemini_sz.height, 1536u);

    // Medium heavy filter (1..3) caps at 2048px while preserving aspect ratio.
    const auto mid_sz = qv::pal::ComputeWebViewInitialSurfaceSize(
        200.0f, 100.0f, /*heavy_filter_count=*/2u, 1280u, 720u, 16384u);
    EXPECT_TRUE(mid_sz.is_track_b);
    EXPECT_EQ(mid_sz.width, 2048u);
    EXPECT_EQ(mid_sz.height, 1024u);

    // Track A (0 heavy filters) sizes at least to viewport for crisp initial fit without exceeding cap.
    const auto track_a = qv::pal::ComputeWebViewInitialSurfaceSize(
        400.0f, 300.0f, /*heavy_filter_count=*/0u, 1920u, 1080u, 16384u);
    EXPECT_FALSE(track_a.is_track_b);
    EXPECT_EQ(track_a.width, 1920u);
    EXPECT_EQ(track_a.height, 1440u);

    // Fixed Track A bounds (~1.25x viewport) remain invariant during ROI reprojection.
    const auto track_a_fixed = qv::pal::ComputeWebViewTrackABounds(1280u, 720u, 16384u);
    EXPECT_FALSE(track_a_fixed.is_track_b);
    EXPECT_EQ(track_a_fixed.width, 1600u);
    EXPECT_EQ(track_a_fixed.height, 900u);
}

TEST(WebViewSvgPolicyTests, TrackARoiTransformMatchesFullDocumentZeroJump) {
    constexpr float kIw = 800.0f;
    constexpr float kIh = 600.0f;
    constexpr float kScale = 5.0f;
    constexpr float kPanX = 123.5f;
    constexpr float kPanY = -77.25f;
    constexpr uint32_t kClientW = 1280u;
    constexpr uint32_t kClientH = 720u;

    qv::pal::WebViewSvgSurfaceInfo full_surf{};
    full_surf.bounds_w = 1920u;
    full_surf.bounds_h = 1440u;
    full_surf.is_roi = false;
    const auto tf_full = qv::pal::ComputeWebViewVisualTransform(
        kIw, kIh, kScale, kPanX, kPanY, kClientW, kClientH, full_surf);

    qv::pal::WebViewSvgSurfaceInfo roi_surf{};
    roi_surf.bounds_w = 1280u;
    roi_surf.bounds_h = 720u;
    roi_surf.is_roi = true;
    roi_surf.roi_norm[0] = 0.25f;
    roi_surf.roi_norm[1] = 0.20f;
    roi_surf.roi_norm[2] = 0.65f;
    roi_surf.roi_norm[3] = 0.60f;
    const auto tf_roi = qv::pal::ComputeWebViewVisualTransform(
        kIw, kIh, kScale, kPanX, kPanY, kClientW, kClientH, roi_surf);

    // Pick an arbitrary SVG point (u=0.45, v=0.35) inside the ROI and verify both transforms
    // map it to the exact same screen pixel coordinate (zero jump!).
    constexpr float u = 0.45f;
    constexpr float v = 0.35f;
    const float full_sx = tf_full.offset_x + (u * static_cast<float>(full_surf.bounds_w)) * tf_full.scale_x;
    const float full_sy = tf_full.offset_y + (v * static_cast<float>(full_surf.bounds_h)) * tf_full.scale_y;

    const float u_roi = (u - roi_surf.roi_norm[0]) / (roi_surf.roi_norm[2] - roi_surf.roi_norm[0]);
    const float v_roi = (v - roi_surf.roi_norm[1]) / (roi_surf.roi_norm[3] - roi_surf.roi_norm[1]);
    const float roi_sx = tf_roi.offset_x + (u_roi * static_cast<float>(roi_surf.bounds_w)) * tf_roi.scale_x;
    const float roi_sy = tf_roi.offset_y + (v_roi * static_cast<float>(roi_surf.bounds_h)) * tf_roi.scale_y;

    EXPECT_NEAR(full_sx, roi_sx, 1e-3f);
    EXPECT_NEAR(full_sy, roi_sy, 1e-3f);
    EXPECT_FLOAT_EQ(tf_roi.clip_w, static_cast<float>(roi_surf.bounds_w));
    EXPECT_FLOAT_EQ(tf_roi.clip_h, static_cast<float>(roi_surf.bounds_h));
}

TEST(WebViewSvgPolicyTests, HostDeactivateAndRetentionLifecycleIsSafe) {
    auto host = qv::pal::CreateWin32WebViewSvgHost();
    ASSERT_NE(host, nullptr);
    EXPECT_FALSE(host->IsRuntimeAlive());
    EXPECT_EQ(host->HotReuseCount(), 0u);

    // Calling Deactivate / NotifyInactive / TickRetention before init must be a safe no-op.
    host->Deactivate();
    host->NotifyInactive(false, 1000u);
    host->TickRetention(1000u + qv::pal::IWebViewSvgHost::kColdTtlMs + 1u);
    EXPECT_FALSE(host->IsRuntimeAlive());

    // Rejects null dcomp_visual cleanly without starting runtime.
    qv::pal::WebViewSvgDocument doc{};
    doc.utf8_svg = "<svg viewBox=\"0 0 10 10\"/>";
    doc.intrinsic_w = 10.0f;
    doc.intrinsic_h = 10.0f;
    EXPECT_FALSE(host->PresentSvg(nullptr, nullptr, doc, 1u, 800u, 600u, 16384u, nullptr, nullptr, nullptr));
    host->Shutdown();
}

TEST(PalFallbackTests, WicWorkerConcurrentShutdownDoesNotUseAfterFreeOrDeadlock) {
    class SlowBmpByteSource final : public qv::core::IByteSource {
    public:
        SlowBmpByteSource(const std::vector<uint8_t>& bytes, uint32_t delay_us)
            : data_(bytes), delay_us_(delay_us) {}
        uint64_t Size() const noexcept override { return data_.size(); }
        bool IsMapped() const noexcept override { return false; }
        std::span<const uint8_t> MappedView() const noexcept override { return {}; }
        size_t ReadAt(uint64_t offset, std::span<uint8_t> dst) noexcept override {
            if (delay_us_ > 0u) {
                std::this_thread::sleep_for(std::chrono::microseconds(delay_us_));
            }
            if (offset >= data_.size()) return 0u;
            const size_t n = std::min(dst.size(), static_cast<size_t>(data_.size() - offset));
            if (n > 0u) {
                std::memcpy(dst.data(), data_.data() + offset, n);
            }
            return n;
        }

    private:
        std::vector<uint8_t> data_;
        uint32_t             delay_us_ = 0u;
    };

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

    auto platform = qv::pal::CreateWin32Platform();
    ASSERT_NE(platform, nullptr);
    auto& fallback = platform->FallbackRasterizer();

    std::atomic<bool> stop{false};
    std::thread shutdown_thread([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            {
                auto transient = qv::pal::CreateWin32Platform();
                (void)transient;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    });

    for (int i = 0; i < 32; ++i) {
        auto src = std::make_unique<SlowBmpByteSource>(bmp, 500u);
        auto frame = std::make_unique<qv::core::PixelFrame>();
        auto cancel = std::make_unique<bool>(false);
        const bool ok = fallback.RasterizeWicFallback(*src, 0u, *frame, cancel.get());
        if (ok) {
            EXPECT_EQ(frame->width, 4u);
            EXPECT_EQ(frame->height, 4u);
        }
    }

    stop.store(true, std::memory_order_release);
    shutdown_thread.join();

    // Verify lazy restart and reuse after concurrent shutdown cycles.
    SlowBmpByteSource final_src(bmp, 0u);
    qv::core::PixelFrame final_frame{};
    bool final_cancel = false;
    ASSERT_TRUE(fallback.RasterizeWicFallback(final_src, 0u, final_frame, &final_cancel));
    EXPECT_EQ(final_frame.width, 4u);
    EXPECT_EQ(final_frame.height, 4u);
}

} // namespace
