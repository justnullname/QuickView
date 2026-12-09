#include "qv_codecs/decoder.h"
#include "qv_codecs/preview_extractor.h"
#include "qv_core/byte_source.h"
#include "qv_core/pixel_frame.h"
#include "qv_pal/platform.h"
#include "qv_rhi/rhi_device.h"
#include <gtest/gtest.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

using namespace qv::codecs;
using namespace qv::core;

class MemoryByteSource final : public IByteSource {
public:
    explicit MemoryByteSource(std::vector<uint8_t> data, bool mapped = true)
        : data_(std::move(data)), mapped_(mapped) {}

    uint64_t Size() const noexcept override { return data_.size(); }
    bool IsMapped() const noexcept override { return mapped_; }
    std::span<const uint8_t> MappedView() const noexcept override {
        return mapped_ ? std::span<const uint8_t>(data_) : std::span<const uint8_t>{};
    }
    size_t ReadAt(uint64_t offset, std::span<uint8_t> dst) noexcept override {
        if (offset >= data_.size() || dst.empty()) return 0;
        const size_t avail = static_cast<size_t>(data_.size() - offset);
        const size_t to_copy = avail < dst.size() ? avail : dst.size();
        std::memcpy(dst.data(), data_.data() + offset, to_copy);
        return to_copy;
    }

private:
    std::vector<uint8_t> data_;
    bool                 mapped_ = true;
};

bool LoadFileBytesUtf8(const std::string& utf8_path, std::vector<uint8_t>& out) {
    const std::filesystem::path p(reinterpret_cast<const char8_t*>(utf8_path.c_str()));
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    if (!ifs) return false;
    const std::streamoff sz = ifs.tellg();
    if (sz < 0) return false;
    ifs.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(sz));
    if (sz > 0 && !ifs.read(reinterpret_cast<char*>(out.data()), sz)) return false;
    return true;
}

std::string TestImgPath(const char* rel_path_utf8) {
#ifdef QV_TEST_IMG_DIR
    return std::string(QV_TEST_IMG_DIR) + "/" + rel_path_utf8;
#else
    return std::string("Local-Files/test_img/") + rel_path_utf8;
#endif
}

TEST(JxlAvifAndAnimTests, JxlHighres377MpStreamingDcPreviewFastAndBounded) {
    std::vector<uint8_t> bytes;
    const std::string path = TestImgPath("tile/noirlab2424a.jxl");
    if (!LoadFileBytesUtf8(path, bytes)) {
        GTEST_SKIP() << "Missing corpus file: " << path;
    }

    // Use unmapped ByteSource to verify true streaming chunked reads.
    MemoryByteSource src(std::move(bytes), /*mapped=*/false);
    auto dec = CreateJxlDecoder();
    ProbeInfo info{};
    ASSERT_TRUE(dec->Probe(src, ".jxl", info));
    EXPECT_EQ(info.format, FormatKind::Jxl);
    EXPECT_EQ(info.width, 21057u);
    EXPECT_EQ(info.height, 17915u);
    EXPECT_FALSE(info.is_animated);

    DecodeRequest req{};
    req.fast_first_frame_preview = true;
    req.target_max_edge = 4096u;
    req.allow_yuv_output = false;

    const auto t0 = std::chrono::steady_clock::now();
    auto res = dec->Decode(src, req);
    const auto t1 = std::chrono::steady_clock::now();
    const double elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    ASSERT_TRUE(res.has_value()) << "JXL 377MP DC preview failed, err=" << static_cast<int>(res.error());
    EXPECT_TRUE(res->IsValid());
    EXPECT_TRUE(res->is_partial_preview);
    EXPECT_EQ(res->source_width, 21057u);
    EXPECT_EQ(res->source_height, 17915u);
    EXPECT_LE(res->width, 4096u);
    EXPECT_LE(res->height, 4096u);
    EXPECT_GE(res->width, 1000u);
    EXPECT_FALSE(res->color.is_premultiplied);
    // Output buffer must be bounded well below full 377MP (1.51 GB) frame.
    EXPECT_LT(res->total_cpu_bytes, 64ull * 1024ull * 1024ull);

    RecordProperty("jxl_377mp_dc_ms", static_cast<int>(elapsed_ms));
    RecordProperty("jxl_377mp_dc_w", static_cast<int>(res->width));
    RecordProperty("jxl_377mp_dc_h", static_cast<int>(res->height));

    // Verify PreviewExtractor also routes JXL through the streaming 8 MiB prefix DC channel.
    PreviewRequest preq{};
    preq.target_max_edge = 1024u;
    auto pres = ExtractFastPreview(src, ".jxl", preq);
    ASSERT_TRUE(pres.has_value());
    EXPECT_TRUE(pres->frame.IsValid());
    EXPECT_LE(pres->frame.width, 1024u);
    EXPECT_LE(pres->frame.height, 1024u);
}

TEST(JxlAvifAndAnimTests, JxlStdFullAndRegionDecode) {
    std::vector<uint8_t> bytes;
    const std::string path = TestImgPath("jxl/zoltan-tasi-CLJeQCr2F_A-unsplash.jxl");
    if (!LoadFileBytesUtf8(path, bytes)) {
        GTEST_SKIP() << "Missing corpus file: " << path;
    }
    MemoryByteSource src(std::move(bytes), true);
    auto reg = CreateDefaultCodecRegistry();

    DecodeRequest req{};
    auto full = reg->DecodeAuto(src, ".jxl", req);
    ASSERT_TRUE(full.has_value());
    EXPECT_EQ(full->width, 896u);
    EXPECT_EQ(full->height, 1080u);
    EXPECT_FALSE(full->color.is_premultiplied);

    auto dec = CreateJxlDecoder();
    RegionRequest rreq{};
    rreq.norm_rect[0] = 0.25f;
    rreq.norm_rect[1] = 0.25f;
    rreq.norm_rect[2] = 0.75f;
    rreq.norm_rect[3] = 0.75f;
    rreq.dst_width = 256u;
    rreq.dst_height = 256u;
    auto tile = dec->DecodeRegion(src, rreq);
    ASSERT_TRUE(tile.has_value());
    EXPECT_EQ(tile->width, 256u);
    EXPECT_EQ(tile->height, 256u);
    EXPECT_FALSE(tile->color.is_premultiplied);
}

TEST(JxlAvifAndAnimTests, JxlNativeDcColorParityWithFullDecode) {
    std::vector<uint8_t> bytes;
    const std::string path = TestImgPath("jxl/zoltan-tasi-CLJeQCr2F_A-unsplash.jxl");
    if (!LoadFileBytesUtf8(path, bytes)) {
        GTEST_SKIP() << "Missing corpus file: " << path;
    }
    MemoryByteSource src(std::move(bytes), /*mapped=*/false);
    auto dec = CreateJxlDecoder();

    DecodeRequest full_req{};
    full_req.target_max_edge = 0u;
    auto full = dec->Decode(src, full_req);
    ASSERT_TRUE(full.has_value());
    ASSERT_EQ(full->format, PixelFormat::BGRA8);

    // Native 1:8 DC preview path (256 KiB streaming chunk triggers FRAME_PROGRESSION + JxlDecoderFlushDCImage).
    DecodeRequest dc_req{};
    dc_req.fast_first_frame_preview = true;
    dc_req.target_max_edge = 0u;
    auto dc = dec->Decode(src, dc_req);
    ASSERT_TRUE(dc.has_value());
    ASSERT_EQ(dc->format, PixelFormat::BGRA8);
    EXPECT_TRUE(dc->is_partial_preview);

    const uint32_t expected_w = (full->width + 7u) / 8u;
    const uint32_t expected_h = (full->height + 7u) / 8u;
    ASSERT_EQ(dc->width, expected_w);
    ASSERT_EQ(dc->height, expected_h);

    // Compare each 8x8 block mean of full decode against native 1:8 DC output (no XYB tint, channel swap, or padding shift).
    double mae_b = 0.0, mae_g = 0.0, mae_r = 0.0;
    const uint64_t total_dc = static_cast<uint64_t>(dc->width) * dc->height;
    for (uint32_t dy = 0; dy < dc->height; ++dy) {
        const uint32_t y0 = dy * 8u;
        const uint32_t y1 = std::min<uint32_t>(full->height, y0 + 8u);
        const uint8_t* dc_row = dc->planes[0].ptr + static_cast<size_t>(dy) * dc->planes[0].stride;
        for (uint32_t dx = 0; dx < dc->width; ++dx) {
            const uint32_t x0 = dx * 8u;
            const uint32_t x1 = std::min<uint32_t>(full->width, x0 + 8u);
            double sb = 0.0, sg = 0.0, sr = 0.0;
            uint32_t cnt = 0;
            for (uint32_t y = y0; y < y1; ++y) {
                const uint8_t* frow = full->planes[0].ptr + static_cast<size_t>(y) * full->planes[0].stride;
                for (uint32_t x = x0; x < x1; ++x) {
                    sb += frow[x * 4u + 0u];
                    sg += frow[x * 4u + 1u];
                    sr += frow[x * 4u + 2u];
                    ++cnt;
                }
            }
            mae_b += std::fabs(dc_row[dx * 4u + 0u] - (sb / cnt));
            mae_g += std::fabs(dc_row[dx * 4u + 1u] - (sg / cnt));
            mae_r += std::fabs(dc_row[dx * 4u + 2u] - (sr / cnt));
            ASSERT_EQ(dc_row[dx * 4u + 3u], 255u) << "Opaque DC pixel alpha must be 255";
        }
    }
    mae_b /= static_cast<double>(total_dc);
    mae_g /= static_cast<double>(total_dc);
    mae_r /= static_cast<double>(total_dc);
    EXPECT_LT(mae_b, 12.0) << "Blue channel MAE too high: " << mae_b;
    EXPECT_LT(mae_g, 12.0) << "Green channel MAE too high: " << mae_g;
    EXPECT_LT(mae_r, 12.0) << "Red channel MAE too high: " << mae_r;
}

TEST(JxlAvifAndAnimTests, AvifNativeYuv444P10AndP010ZeroRgbConversion) {
    // 1. 12-bit YUV444 -> YUV444P10 (MSB aligned << 4)
    {
        std::vector<uint8_t> bytes;
        const std::string path = TestImgPath("avif/avif-yuv444p12le.avif");
        if (!LoadFileBytesUtf8(path, bytes)) {
            GTEST_SKIP() << "Missing corpus file: " << path;
        }
        MemoryByteSource src(std::move(bytes), true);
        auto dec = CreateAvifDecoder();
        DecodeRequest req{};
        req.allow_yuv_output = true;
        auto res = dec->Decode(src, req);
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->format, PixelFormat::YUV444P10);
        EXPECT_EQ(res->color.nominal_bits, 12u);
        EXPECT_NE(res->planes[0].ptr, nullptr);
        EXPECT_NE(res->planes[1].ptr, nullptr);
        EXPECT_NE(res->planes[2].ptr, nullptr);
        // Verify 12-bit MSB alignment (low 4 bits are 0).
        const auto* y_u16 = reinterpret_cast<const uint16_t*>(res->planes[0].ptr);
        for (uint32_t i = 0; i < std::min<uint32_t>(64u, res->planes[0].width); ++i) {
            EXPECT_EQ(y_u16[i] & 0x000Fu, 0u);
        }
    }

    // 2. 10-bit YUV420 HDR PQ -> P010 (MSB aligned << 6) + cICP Rec2020/PQ
    {
        std::vector<uint8_t> bytes;
        const std::string path = TestImgPath("Hdr/hdr_cosmos01650_cicp9-16-9_yuv420_limited_qp10.avif");
        if (LoadFileBytesUtf8(path, bytes)) {
            MemoryByteSource src(std::move(bytes), true);
            auto dec = CreateAvifDecoder();
            DecodeRequest req{};
            req.allow_yuv_output = true;
            auto res = dec->Decode(src, req);
            ASSERT_TRUE(res.has_value());
            EXPECT_EQ(res->format, PixelFormat::P010);
            EXPECT_EQ(res->color.primaries, ColorPrimaries::Rec2020);
            EXPECT_EQ(res->color.transfer, TransferFn::PQ);
            EXPECT_EQ(res->color.yuv_matrix, YuvMatrix::BT2020);
            EXPECT_FALSE(res->color.yuv_full_range);
            // Verify 10-bit MSB alignment (low 6 bits are 0).
            const auto* y_u16 = reinterpret_cast<const uint16_t*>(res->planes[0].ptr);
            for (uint32_t i = 0; i < std::min<uint32_t>(64u, res->planes[0].width); ++i) {
                EXPECT_EQ(y_u16[i] & 0x003Fu, 0u);
            }
        }
    }
}

TEST(JxlAvifAndAnimTests, AvifGainMapExtractionAndSafeCleanup) {
    std::vector<uint8_t> bytes;
    const std::string path = TestImgPath("Hdr/Document-Name34_2-1.avif");
    if (!LoadFileBytesUtf8(path, bytes)) {
        GTEST_SKIP() << "Missing GainMap AVIF corpus file: " << path;
    }
    MemoryByteSource src(std::move(bytes), true);
    auto reg = CreateDefaultCodecRegistry();
    DecodeRequest req{};
    req.allow_yuv_output = true;
    auto res = reg->DecodeAuto(src, ".avif", req);
    ASSERT_TRUE(res.has_value());
    ASSERT_NE(res->gain_map, nullptr);
    EXPECT_GT(res->gain_map->width, 0u);
    EXPECT_GT(res->gain_map->height, 0u);
    EXPECT_NE(res->gain_map->pixels, nullptr);
    EXPECT_GE(res->gain_map->gamma[0], 0.001f);
    EXPECT_GE(res->gain_map->gamma[1], 0.001f);
    EXPECT_GE(res->gain_map->gamma[2], 0.001f);
}

TEST(JxlAvifAndAnimTests, WebPAnimationForwardBackwardSeekAndDelayFallback) {
    std::vector<uint8_t> bytes;
    const std::string path = TestImgPath("动画/animated-webp-3.webp");
    if (!LoadFileBytesUtf8(path, bytes)) {
        GTEST_SKIP() << "Missing WebP animation corpus file: " << path;
    }
    MemoryByteSource src(std::move(bytes), true);
    auto reg = CreateDefaultCodecRegistry();
    auto anim_res = reg->CreateAnimationDecoder(src, ".webp");
    ASSERT_TRUE(anim_res.has_value());
    auto& anim = *anim_res;
    ASSERT_GT(anim->TotalFrames(), 2u);

    // Frame delay must always be >= 10ms (0ms/<10ms -> 100ms).
    for (uint32_t i = 0; i < anim->TotalFrames(); ++i) {
        EXPECT_GE(anim->FrameDelayMs(i), 10u);
    }

    auto f0 = anim->DecodeNextFrame(nullptr);
    ASSERT_TRUE(f0.has_value());
    EXPECT_EQ(f0->format, PixelFormat::BGRA8);
    EXPECT_FALSE(f0->color.is_premultiplied);

    // Forward seek then backward seek (triggers lazy 256 MiB sparse snapshot index).
    const uint32_t target = std::min<uint32_t>(anim->TotalFrames() - 1u, 10u);
    auto ft = anim->SeekToFrame(target, nullptr);
    ASSERT_TRUE(ft.has_value());
    EXPECT_EQ(ft->width, f0->width);

    auto f1_back = anim->SeekToFrame(1u, nullptr);
    ASSERT_TRUE(f1_back.has_value());
    EXPECT_EQ(f1_back->width, f0->width);

    // Cancellation is respected.
    bool cancelled = true;
    auto fc = anim->SeekToFrame(0u, &cancelled);
    EXPECT_FALSE(fc.has_value());
    EXPECT_EQ(fc.error(), DecodeError::Cancelled);
}

TEST(JxlAvifAndAnimTests, AvifAndJxlAnimationsForwardBackwardSeek) {
    auto reg = CreateDefaultCodecRegistry();

    // AVIF animation (must output Straight BGRA8).
    {
        std::vector<uint8_t> bytes;
        const std::string path = TestImgPath("动画/baby-food-cereal.avifs");
        if (LoadFileBytesUtf8(path, bytes)) {
            MemoryByteSource src(std::move(bytes), true);
            auto anim_res = reg->CreateAnimationDecoder(src, ".avifs");
            ASSERT_TRUE(anim_res.has_value()) << "AVIF anim err=" << static_cast<int>(anim_res.error());
            auto& anim = *anim_res;
            ASSERT_GT(anim->TotalFrames(), 1u);
            EXPECT_GE(anim->FrameDelayMs(0u), 10u);
            auto f0 = anim->DecodeNextFrame(nullptr);
            ASSERT_TRUE(f0.has_value());
            EXPECT_EQ(f0->format, PixelFormat::BGRA8);
            EXPECT_FALSE(f0->color.is_premultiplied);
            auto f_last = anim->SeekToFrame(anim->TotalFrames() - 1u, nullptr);
            ASSERT_TRUE(f_last.has_value());
            auto f_back = anim->SeekToFrame(0u, nullptr);
            ASSERT_TRUE(f_back.has_value());
        }
    }

    // JXL animation.
    {
        std::vector<uint8_t> bytes;
        const std::string path = TestImgPath("动画/anim-icos.jxl");
        if (LoadFileBytesUtf8(path, bytes)) {
            MemoryByteSource src(std::move(bytes), true);
            auto anim_res = reg->CreateAnimationDecoder(src, ".jxl");
            ASSERT_TRUE(anim_res.has_value());
            auto& anim = *anim_res;
            ASSERT_GT(anim->TotalFrames(), 1u);
            EXPECT_GE(anim->FrameDelayMs(0u), 10u);
            auto f0 = anim->DecodeNextFrame(nullptr);
            ASSERT_TRUE(f0.has_value());
            EXPECT_EQ(f0->format, PixelFormat::BGRA8);
            EXPECT_FALSE(f0->color.is_premultiplied);
            auto f_mid = anim->SeekToFrame(std::min<uint32_t>(anim->TotalFrames() - 1u, 5u), nullptr);
            ASSERT_TRUE(f_mid.has_value());
            auto f_back = anim->SeekToFrame(1u, nullptr);
            ASSERT_TRUE(f_back.has_value());
        }
    }
}

TEST(JxlAvifAndAnimTests, AvifIrotImirMapsAccuratelyToExifOrientation) {
    // No mirror: angle 0->1, 1(CCW90)->8, 2(180)->3, 3(CW90)->6
    EXPECT_EQ(MapAvifTransformToExifOrientation(false, 0, false, 0), 1u);
    EXPECT_EQ(MapAvifTransformToExifOrientation(true, 1, false, 0), 8u);
    EXPECT_EQ(MapAvifTransformToExifOrientation(true, 2, false, 0), 3u);
    EXPECT_EQ(MapAvifTransformToExifOrientation(true, 3, false, 0), 6u);
    // Vertical mirror (axis=0): 0->4, 1->5, 2->2, 3->7
    EXPECT_EQ(MapAvifTransformToExifOrientation(false, 0, true, 0), 4u);
    EXPECT_EQ(MapAvifTransformToExifOrientation(true, 1, true, 0), 5u);
    EXPECT_EQ(MapAvifTransformToExifOrientation(true, 2, true, 0), 2u);
    EXPECT_EQ(MapAvifTransformToExifOrientation(true, 3, true, 0), 7u);
    // Horizontal mirror (axis=1): 0->2, 1->7, 2->4, 3->5
    EXPECT_EQ(MapAvifTransformToExifOrientation(false, 0, true, 1), 2u);
    EXPECT_EQ(MapAvifTransformToExifOrientation(true, 1, true, 1), 7u);
    EXPECT_EQ(MapAvifTransformToExifOrientation(true, 2, true, 1), 4u);
    EXPECT_EQ(MapAvifTransformToExifOrientation(true, 3, true, 1), 5u);
}

TEST(JxlAvifAndAnimTests, AllLocalJxlFilesRenderableByFrame0AndRhi) {
    const std::string jxl_dir = TestImgPath("jxl");
    const std::filesystem::path dir_path(reinterpret_cast<const char8_t*>(jxl_dir.c_str()));
    if (!std::filesystem::exists(dir_path)) {
        GTEST_SKIP() << "Missing JXL corpus directory: " << jxl_dir;
    }

    auto rhi = qv::rhi::CreateD3D11RhiDevice(nullptr);
    ASSERT_NE(rhi, nullptr);
    qv::pal::WindowCallbacks cb{};
    qv::pal::WindowCreateDesc wdesc{};
    wdesc.title_utf8 = "QV7_JxlE2ETest";
    wdesc.x = -32000;
    wdesc.y = -32000;
    wdesc.width = 256;
    wdesc.height = 256;
    auto wnd = qv::pal::CreateWin32Window(wdesc, cb);
    ASSERT_NE(wnd, nullptr);
    ASSERT_TRUE(rhi->BeginAsyncInit(wnd->NativeHandle(), false));
    for (int i = 0; i < 200 && !rhi->IsGpuReady(); ++i) {
        ::Sleep(5);
    }
    ASSERT_TRUE(rhi->IsGpuReady()) << "D3D11 RHI failed to initialize";

    std::vector<std::pair<std::string, bool>> files; // (utf8_path, is_giant_preview_only)
    for (const auto& entry : std::filesystem::directory_iterator(dir_path)) {
        if (!entry.is_regular_file()) continue;
        const std::wstring wpath = entry.path().wstring();
        const DWORD attrs = ::GetFileAttributesW(wpath.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_OFFLINE) != 0) continue;
        auto ext = entry.path().extension().u8string();
        if (ext.size() != 4) continue;
        const auto u8p = entry.path().u8string();
        std::string p_utf8(reinterpret_cast<const char*>(u8p.data()), u8p.size());
        if (p_utf8.ends_with(".jxl") || p_utf8.ends_with(".JXL")) {
            files.emplace_back(std::move(p_utf8), false);
        }
    }
    std::sort(files.begin(), files.end());
    const std::string giant_path = TestImgPath("tile/noirlab2424a.jxl");
    {
        const std::filesystem::path gp(reinterpret_cast<const char8_t*>(giant_path.c_str()));
        if (std::filesystem::exists(gp)) {
            files.emplace_back(giant_path, true);
        }
    }
    ASSERT_FALSE(files.empty());

    auto reg = CreateDefaultCodecRegistry();
    auto check_frame = [&](const std::string& label, const PixelFrame& f, bool check_f0) {
        ASSERT_TRUE(f.IsValid()) << label;
        uint8_t min_a = 255u, max_a = 0u;
        uint64_t non_zero_rgb = 0;
        if (f.format == PixelFormat::BGRA8 || f.format == PixelFormat::BGRX8 || f.format == PixelFormat::RGBA8) {
            const uint32_t step_y = std::max<uint32_t>(1u, f.height / 64u);
            const uint32_t step_x = std::max<uint32_t>(1u, f.width / 64u);
            for (uint32_t y = 0; y < f.height; y += step_y) {
                const uint8_t* row = f.planes[0].ptr + static_cast<size_t>(y) * f.planes[0].stride;
                for (uint32_t x = 0; x < f.width; x += step_x) {
                    const uint8_t* px = row + static_cast<size_t>(x) * 4u;
                    min_a = std::min(min_a, px[3]);
                    max_a = std::max(max_a, px[3]);
                    if ((px[0] | px[1] | px[2]) != 0u) ++non_zero_rgb;
                }
            }
        }
        std::printf("[JXL-DIAG] %s | fmt=%u bits=%u alpha=%d | %ux%u (src %ux%u) partial=%d | A=[%u..%u] nzRGB=%llu\n",
                    label.c_str(), static_cast<unsigned>(f.format), static_cast<unsigned>(f.color.nominal_bits),
                    f.color.has_alpha ? 1 : 0, f.width, f.height, f.source_width, f.source_height,
                    f.is_partial_preview ? 1 : 0, static_cast<unsigned>(min_a), static_cast<unsigned>(max_a),
                    static_cast<unsigned long long>(non_zero_rgb));
        std::fflush(stdout);

        EXPECT_EQ(f.format, PixelFormat::BGRA8) << label << " must output BGRA8 when prefer_hdr_fp16==false";
        EXPECT_GT(max_a, 0u) << label << " is completely transparent (all alpha==0)!";
        if (!f.color.has_alpha && f.format == PixelFormat::BGRA8) {
            EXPECT_EQ(min_a, 255u) << label << " opaque image has alpha < 255!";
        }
        EXPECT_GT(non_zero_rgb, 0ull) << label << " is completely black!";

        if (check_f0) {
            qv::rhi::Frame0BlitDesc f0{};
            f0.native_hwnd = wnd->NativeHandle();
            f0.bgra_pixels = f.planes[0].ptr;
            f0.img_w = f.width;
            f0.img_h = f.height;
            f0.stride = f.planes[0].stride;
            f0.exif_orientation = f.exif_orientation;
            f0.has_alpha = f.color.has_alpha;
            EXPECT_TRUE(rhi->PresentFrame0Gdi(f0)) << label << " PrepareFrame0Dib failed";
        }
        const auto tex = rhi->UploadPixelFrame(f, false);
        EXPECT_NE(tex, qv::rhi::kInvalidTexture) << label << " TexturePool::UploadFrame failed";
        if (tex != qv::rhi::kInvalidTexture) {
            rhi->ReleaseTexture(tex);
        }
    };

    for (const auto& [path, is_giant] : files) {
        std::vector<uint8_t> bytes;
        ASSERT_TRUE(LoadFileBytesUtf8(path, bytes)) << path;
        MemoryByteSource src(std::move(bytes), true);
        const std::string name = std::filesystem::path(reinterpret_cast<const char8_t*>(path.c_str())).filename().string();

        // 1. Frame 0 path (fast_first_frame_preview=true, allow_yuv_output=false)
        {
            DecodeRequest req{};
            req.allow_yuv_output = false;
            req.fast_first_frame_preview = true;
            auto res = reg->DecodeAuto(src, ".jxl", req);
            ASSERT_TRUE(res.has_value()) << name << " Frame0 decode failed err=" << static_cast<int>(res.error());
            check_frame(name + " [Frame0]", *res, true);
        }
        // 2. Full path for non-giant files (fast_first_frame_preview=false, allow_yuv_output=true)
        if (!is_giant) {
            DecodeRequest req{};
            req.allow_yuv_output = true;
            req.fast_first_frame_preview = false;
            auto res = reg->DecodeAuto(src, ".jxl", req);
            ASSERT_TRUE(res.has_value()) << name << " Full decode failed err=" << static_cast<int>(res.error());
            check_frame(name + " [Full]", *res, false);
        }
    }
}

TEST(JxlAvifAndAnimTests, GifApngAndAniAnimationDecodersLoopAndSeekCleanly) {
    auto reg = CreateDefaultCodecRegistry();
    ASSERT_NE(reg, nullptr);

    int tested_gif = 0, tested_apng = 0;
    std::error_code ec;
    const std::filesystem::path root(QV_TEST_IMG_DIR);
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root, ec)) {
        if (!entry.is_regular_file()) continue;
        std::string ext = entry.path().extension().string();
        for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (ext != ".gif" && ext != ".apng") continue;
        if (ext == ".gif" && tested_gif >= 2) continue;
        if (ext == ".apng" && tested_apng >= 2) continue;

        std::ifstream ifs(entry.path(), std::ios::binary);
        std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        if (bytes.size() < 16u) continue;
        MemoryByteSource src(std::move(bytes));
        auto anim = reg->CreateAnimationDecoder(src, ext);
        if (!anim.has_value() || (*anim)->TotalFrames() <= 1u) continue;

        const uint32_t total = (*anim)->TotalFrames();
        EXPECT_GT(total, 1u);
        EXPECT_GE((*anim)->FrameDelayMs(0u), 10u);
        EXPECT_GE((*anim)->FrameDelayMs(total - 1u), 10u);

        auto f0 = (*anim)->DecodeNextFrame(nullptr);
        ASSERT_TRUE(f0.has_value());
        EXPECT_TRUE(f0->IsValid());
        auto f1 = (*anim)->DecodeNextFrame(nullptr);
        ASSERT_TRUE(f1.has_value());
        EXPECT_TRUE(f1->IsValid());
        // Seek back to frame 0 (simulates loop wrap-around).
        auto loop0 = (*anim)->SeekToFrame(0u, nullptr);
        ASSERT_TRUE(loop0.has_value());
        EXPECT_EQ(loop0->width, f0->width);
        EXPECT_EQ(loop0->height, f0->height);

        if (ext == ".gif") ++tested_gif;
        else ++tested_apng;
    }
    EXPECT_GT(tested_gif, 0);
    EXPECT_GT(tested_apng, 0);
}

} // namespace
