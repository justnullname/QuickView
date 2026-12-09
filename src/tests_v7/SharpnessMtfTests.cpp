#include "qv_codecs/decoder.h"
#include "qv_core/memory_governor.h"
#include "qv_core/pixel_frame.h"
#include "qv_core/titan_policy.h"
#include "qv_pal/platform.h"
#include "qv_rhi/rhi_device.h"
#include <gtest/gtest.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace {

std::string FixturePath(const char* rel) {
    return std::string(QV_FIXTURES_DIR) + "/" + rel;
}

std::unique_ptr<qv::rhi::IRhiDevice> CreateReadyRhi() {
    auto rhi = qv::rhi::CreateD3D11RhiDevice(nullptr);
    if (!rhi) return nullptr;
    if (!rhi->BeginAsyncInit(nullptr, true)) return nullptr;
    for (int i = 0; i < 400 && !rhi->IsGpuReady(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return rhi->IsGpuReady() ? std::move(rhi) : nullptr;
}

qv::core::PixelFrame LoadFixturePng(qv::pal::IPlatform& platform,
                                    qv::codecs::CodecRegistry& codecs,
                                    const char* rel_path) {
    auto src = platform.OpenByteSource(FixturePath(rel_path), true);
    if (!src) return {};
    qv::codecs::DecodeRequest req{};
    req.allow_yuv_output = false;
    auto dec = codecs.DecodeAuto(*src, ".png", req);
    if (!dec.has_value() || !dec->IsValid()) return {};
    return std::move(*dec);
}

struct MtfMetrics {
    int    max_abs_diff = 0;
    double mtf_checker = 0.0;
    double mtf_vlines = 0.0;
    double mtf_hlines = 0.0;
    size_t compared_pixels = 0;
};

MtfMetrics Verify100PercentReadback(qv::rhi::IRhiDevice& rhi,
                                    qv::rhi::RhiTextureHandle tex,
                                    const qv::core::PixelFrame& src,
                                    uint32_t vp_w,
                                    uint32_t vp_h,
                                    float pan_x,
                                    float pan_y) {
    MtfMetrics m{};
    qv::rhi::UberCanvasUniforms u{};
    u.viewport_size[0] = static_cast<float>(vp_w);
    u.viewport_size[1] = static_cast<float>(vp_h);
    u.image_size[0] = static_cast<float>(src.width);
    u.image_size[1] = static_cast<float>(src.height);
    u.pan_offset[0] = pan_x;
    u.pan_offset[1] = pan_y;
    u.zoom_scale = 1.0f;
    // Production 100% zoom uses Bilinear for >256px images; shader origin snap must yield exact 1:1 texel centers!
    u.filter_mode = static_cast<uint32_t>(qv::rhi::SampleFilterMode::Bilinear);
    u.input_pix_fmt = static_cast<uint32_t>(src.format);
    u.bg_mode = static_cast<uint32_t>(qv::rhi::CanvasBgMode::DarkSolid);
    u.bg_color_rgba8 = 0xFF141414u;

    std::vector<uint8_t> rgba(static_cast<size_t>(vp_w) * vp_h * 4u, 0u);
    const bool ok = rhi.RenderCanvasToRgba8ForTesting(
        vp_w, vp_h, tex, qv::rhi::kInvalidTexture, qv::rhi::kInvalidTexture, nullptr, u, rgba.data());
    EXPECT_TRUE(ok);
    if (!ok) return m;

    // Match HLSL round((viewport - image) * 0.5 + pan)
    const int ox = static_cast<int>(std::nearbyintf((static_cast<float>(vp_w) - static_cast<float>(src.width)) * 0.5f + pan_x));
    const int oy = static_cast<int>(std::nearbyintf((static_cast<float>(vp_h) - static_cast<float>(src.height)) * 0.5f + pan_y));

    const uint32_t half_x = src.width / 2u;
    const uint32_t half_y = src.height / 2u;

    double chk_hi = 0.0, chk_lo = 0.0; size_t chk_hi_n = 0, chk_lo_n = 0;
    double vln_hi = 0.0, vln_lo = 0.0; size_t vln_hi_n = 0, vln_lo_n = 0;
    double hln_hi = 0.0, hln_lo = 0.0; size_t hln_hi_n = 0, hln_lo_n = 0;

    for (uint32_t sy = 0; sy < src.height; ++sy) {
        const int dy = oy + static_cast<int>(sy);
        if (dy < 0 || dy >= static_cast<int>(vp_h)) continue;
        const uint8_t* srow = src.planes[0].ptr + static_cast<size_t>(sy) * src.planes[0].stride;
        const uint8_t* drow = rgba.data() + static_cast<size_t>(dy) * vp_w * 4u;
        for (uint32_t sx = 0; sx < src.width; ++sx) {
            const int dx = ox + static_cast<int>(sx);
            if (dx < 0 || dx >= static_cast<int>(vp_w)) continue;

            // Source BGRA8/BGRX8 -> (B, G, R) vs readback RGBA8 -> (R, G, B)
            const uint8_t sb = srow[sx * 4u + 0u];
            const uint8_t sg = srow[sx * 4u + 1u];
            const uint8_t sr = srow[sx * 4u + 2u];
            const uint8_t dr = drow[static_cast<size_t>(dx) * 4u + 0u];
            const uint8_t dg = drow[static_cast<size_t>(dx) * 4u + 1u];
            const uint8_t db = drow[static_cast<size_t>(dx) * 4u + 2u];

            const int diff = std::max({std::abs(int(sr) - int(dr)),
                                       std::abs(int(sg) - int(dg)),
                                       std::abs(int(sb) - int(db))});
            if (diff > m.max_abs_diff) m.max_abs_diff = diff;
            ++m.compared_pixels;

            const double lum = static_cast<double>(dr);
            if (sy >= 4u && sy + 4u < half_y && sx >= 4u && sx + 4u < half_x) {
                if (((sx + sy) & 1u) != 0u) { chk_hi += lum; ++chk_hi_n; }
                else { chk_lo += lum; ++chk_lo_n; }
            } else if (sy >= 4u && sy + 4u < half_y && sx >= half_x + 4u && sx + 4u < src.width) {
                if ((sx & 1u) != 0u) { vln_hi += lum; ++vln_hi_n; }
                else { vln_lo += lum; ++vln_lo_n; }
            } else if (sy >= half_y + 4u && sy + 4u < src.height && sx >= 4u && sx + 4u < half_x) {
                if ((sy & 1u) != 0u) { hln_hi += lum; ++hln_hi_n; }
                else { hln_lo += lum; ++hln_lo_n; }
            }
        }
    }

    auto calc_mtf = [](double hi_sum, size_t hi_n, double lo_sum, size_t lo_n) -> double {
        if (hi_n == 0 || lo_n == 0) return 0.0;
        const double imax = hi_sum / static_cast<double>(hi_n);
        const double imin = lo_sum / static_cast<double>(lo_n);
        return (imax + imin > 1e-6) ? ((imax - imin) / (imax + imin)) : 0.0;
    };
    m.mtf_checker = calc_mtf(chk_hi, chk_hi_n, chk_lo, chk_lo_n);
    m.mtf_vlines = calc_mtf(vln_hi, vln_hi_n, vln_lo, vln_lo_n);
    m.mtf_hlines = calc_mtf(hln_hi, hln_hi_n, hln_lo, hln_lo_n);
    return m;
}

TEST(SharpnessMtfTests, OneToOneZoomNyquistBitExactEvenAndOddDimensions) {
    auto platform = qv::pal::CreateWin32Platform();
    auto codecs = qv::codecs::CreateDefaultCodecRegistry();
    auto rhi = CreateReadyRhi();
    ASSERT_NE(rhi, nullptr);

    struct FixtureCase {
        const char* rel;
        uint32_t    expect_w;
        uint32_t    expect_h;
    };
    const FixtureCase fixtures[] = {
        {"sharpness/nyquist_1024x768.png", 1024u, 768u},
        {"sharpness/nyquist_1001x701.png", 1001u, 701u},
    };
    struct ViewportCase {
        uint32_t w;
        uint32_t h;
        float    pan_x;
        float    pan_y;
    };
    const ViewportCase viewports[] = {
        {1280u, 960u, 0.0f, 0.0f},      // Even viewport, zero pan
        {1281u, 961u, 0.0f, 0.0f},      // Odd viewport, zero pan
        {1280u, 961u, 0.37f, -0.42f},   // Fractional subpixel pan
        {1281u, 960u, -13.73f, 7.29f},  // Large fractional pan
    };

    for (const auto& fc : fixtures) {
        auto frame = LoadFixturePng(*platform, *codecs, fc.rel);
        ASSERT_TRUE(frame.IsValid()) << "Failed to decode " << fc.rel;
        ASSERT_EQ(frame.width, fc.expect_w);
        ASSERT_EQ(frame.height, fc.expect_h);

        const auto tex = rhi->UploadPixelFrame(frame, false);
        ASSERT_NE(tex, qv::rhi::kInvalidTexture);

        for (const auto& vc : viewports) {
            const auto res = Verify100PercentReadback(*rhi, tex, frame, vc.w, vc.h, vc.pan_x, vc.pan_y);
            EXPECT_GT(res.compared_pixels, 500000u);
            EXPECT_EQ(res.max_abs_diff, 0)
                << fc.rel << " vp=" << vc.w << "x" << vc.h << " pan=(" << vc.pan_x << "," << vc.pan_y << ")";
            EXPECT_GE(res.mtf_checker, 0.99) << fc.rel;
            EXPECT_GE(res.mtf_vlines, 0.99) << fc.rel;
            EXPECT_GE(res.mtf_hlines, 0.99) << fc.rel;
        }
        rhi->ReleaseTexture(tex);
    }
}

TEST(SharpnessMtfTests, Zoom50And200PercentUseBilinearWithoutAccidentalPointSampling) {
    auto platform = qv::pal::CreateWin32Platform();
    auto codecs = qv::codecs::CreateDefaultCodecRegistry();
    auto rhi = CreateReadyRhi();
    ASSERT_NE(rhi, nullptr);

    auto frame = LoadFixturePng(*platform, *codecs, "sharpness/nyquist_1024x768.png");
    ASSERT_TRUE(frame.IsValid());
    const auto tex = rhi->UploadPixelFrame(frame, false);
    ASSERT_NE(tex, qv::rhi::kInvalidTexture);

    // 1. 50% zoom: Bilinear sampling of slanted knife-edge (bottom-right quadrant) must produce
    // intermediate grayscale values (0 < r < 255), proving Point sampling is NOT mistakenly enabled.
    auto count_intermediate = [&](float scale, uint32_t vp_w, uint32_t vp_h, float pan_x, float pan_y) -> size_t {
        qv::rhi::UberCanvasUniforms u{};
        u.viewport_size[0] = static_cast<float>(vp_w);
        u.viewport_size[1] = static_cast<float>(vp_h);
        u.image_size[0] = static_cast<float>(frame.width);
        u.image_size[1] = static_cast<float>(frame.height);
        u.pan_offset[0] = pan_x;
        u.pan_offset[1] = pan_y;
        u.zoom_scale = scale;
        u.filter_mode = static_cast<uint32_t>(qv::rhi::SampleFilterMode::Bilinear);
        u.input_pix_fmt = static_cast<uint32_t>(frame.format);
        u.bg_mode = static_cast<uint32_t>(qv::rhi::CanvasBgMode::DarkSolid);
        u.bg_color_rgba8 = 0xFF141414u;

        std::vector<uint8_t> rgba(static_cast<size_t>(vp_w) * vp_h * 4u, 0u);
        EXPECT_TRUE(rhi->RenderCanvasToRgba8ForTesting(
            vp_w, vp_h, tex, qv::rhi::kInvalidTexture, qv::rhi::kInvalidTexture, nullptr, u, rgba.data()));

        size_t mid_count = 0;
        for (size_t i = 0; i < static_cast<size_t>(vp_w) * vp_h; ++i) {
            const uint8_t r = rgba[i * 4u + 0u];
            // Exclude solid background 0x14 (20)
            if (r > 30u && r < 225u) {
                ++mid_count;
            }
        }
        return mid_count;
    };

    // 50% zoom: 512x384 image centered in 512x384 viewport -> 1px checkerboard + slanted edge produce gray blends.
    const size_t mid_50 = count_intermediate(0.5f, 512u, 384u, 0.0f, 0.0f);
    EXPECT_GT(mid_50, 1000u) << "50% zoom appears to have fallen back to Point sampling";

    // 200% zoom focused on bottom-right slanted knife-edge quadrant -> bilinear edge ramp must have intermediate grays.
    const size_t mid_200 = count_intermediate(2.0f, 512u, 384u, -512.0f, -384.0f);
    EXPECT_GT(mid_200, 100u) << "200% zoom knife-edge appears to have fallen back to Point sampling";

    rhi->ReleaseTexture(tex);
}

TEST(SharpnessMtfTests, TitanRamGuardRejectsOversizedLosslessEstimate) {
    // 2.5 GiB headroom floor: 6 GiB estimated peak on 4 GiB available RAM must trip RAM Guard.
    const uint64_t est_6gib = 6ull * 1024ull * qv::core::kTitanMiB;
    const uint64_t avail_4gib = 4ull * 1024ull * qv::core::kTitanMiB;
    EXPECT_FALSE(qv::core::CheckTitanMasterMemoryBudget(est_6gib, avail_4gib, avail_4gib));
    EXPECT_FALSE(qv::core::IsSystemMemorySurvivalOk(1024ull * qv::core::kTitanMiB));
    EXPECT_TRUE(qv::core::IsSystemMemorySurvivalOk(2048ull * qv::core::kTitanMiB));
}

} // namespace
