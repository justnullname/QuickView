#include "qv_codecs/decoder.h"
#include "qv_codecs/exif_parser.h"
#include "qv_codecs/preview_extractor.h"
#include "qv_core/byte_source.h"
#include "qv_pal/platform.h"
#include <gtest/gtest.h>
#include <turbojpeg.h>
#include <cstring>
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

bool LoadFileBytes(const std::string& path, std::vector<uint8_t>& out) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs) return false;
    const std::streamoff sz = ifs.tellg();
    if (sz < 0) return false;
    ifs.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(sz));
    if (sz > 0 && !ifs.read(reinterpret_cast<char*>(out.data()), sz)) return false;
    return true;
}

std::string TestImgPath(const char* rel_path) {
#ifdef QV_TEST_IMG_DIR
    return std::string(QV_TEST_IMG_DIR) + "/" + rel_path;
#else
    return std::string("Local-Files/test_img/") + rel_path;
#endif
}

std::vector<uint8_t> EncodeTestJpeg(int width, int height, int subsamp, int quality = 90) {
    std::vector<uint8_t> rgb(static_cast<size_t>(width) * static_cast<size_t>(height) * 3u);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 3u;
            rgb[idx + 0] = static_cast<uint8_t>((x * 7) & 0xFF);
            rgb[idx + 1] = static_cast<uint8_t>((y * 11) & 0xFF);
            rgb[idx + 2] = static_cast<uint8_t>(((x + y) * 5) & 0xFF);
        }
    }
    tjhandle tj = tjInitCompress();
    unsigned char* jpeg_buf = nullptr;
    unsigned long jpeg_size = 0;
    const int rc = tjCompress2(tj, rgb.data(), width, 0, height, TJPF_RGB,
                               &jpeg_buf, &jpeg_size, subsamp, quality, TJFLAG_FASTDCT);
    std::vector<uint8_t> out;
    if (rc == 0 && jpeg_buf && jpeg_size > 0) {
        out.assign(jpeg_buf, jpeg_buf + jpeg_size);
    }
    if (jpeg_buf) tjFree(jpeg_buf);
    tjDestroy(tj);
    return out;
}

// Wraps a valid main JPEG with a synthetic APP1 EXIF segment containing orientation and optional thumbnail JPEG.
std::vector<uint8_t> InjectExifThumbnail(const std::vector<uint8_t>& main_jpeg,
                                         uint16_t orientation,
                                         const std::vector<uint8_t>& thumb_jpeg) {
    if (main_jpeg.size() < 2 || main_jpeg[0] != 0xFF || main_jpeg[1] != 0xD8) return {};

    // Build minimal Little-Endian TIFF inside APP1:
    // Header (8B) + IFD0 (2 + 12 + 4 = 18B) + IFD1 (2 + 24 + 4 = 30B) = 56B before thumb data.
    std::vector<uint8_t> tiff;
    auto push_u16 = [&](uint16_t v) {
        tiff.push_back(static_cast<uint8_t>(v & 0xFF));
        tiff.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    };
    auto push_u32 = [&](uint32_t v) {
        tiff.push_back(static_cast<uint8_t>(v & 0xFF));
        tiff.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        tiff.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
        tiff.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    };

    // TIFF header
    tiff.push_back('I'); tiff.push_back('I');
    push_u16(42);
    push_u32(8); // IFD0 offset

    // IFD0: 1 entry (Orientation tag 0x0112)
    push_u16(1);
    push_u16(0x0112); push_u16(3); push_u32(1); push_u16(orientation); push_u16(0);
    const uint32_t ifd1_off = thumb_jpeg.empty() ? 0u : 26u;
    push_u32(ifd1_off);

    if (!thumb_jpeg.empty()) {
        // IFD1 at offset 26: 2 entries (0x0201 offset, 0x0202 length)
        const uint32_t thumb_off = 56u;
        push_u16(2);
        push_u16(0x0201); push_u16(4); push_u32(1); push_u32(thumb_off);
        push_u16(0x0202); push_u16(4); push_u32(1); push_u32(static_cast<uint32_t>(thumb_jpeg.size()));
        push_u32(0);
        tiff.insert(tiff.end(), thumb_jpeg.begin(), thumb_jpeg.end());
    }

    const size_t app1_payload = 6u + tiff.size(); // "Exif\0\0" + tiff
    const uint16_t seg_len = static_cast<uint16_t>(app1_payload + 2u);

    std::vector<uint8_t> out;
    out.push_back(0xFF); out.push_back(0xD8);
    out.push_back(0xFF); out.push_back(0xE1);
    out.push_back(static_cast<uint8_t>((seg_len >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(seg_len & 0xFF));
    out.push_back('E'); out.push_back('x'); out.push_back('i'); out.push_back('f');
    out.push_back(0); out.push_back(0);
    out.insert(out.end(), tiff.begin(), tiff.end());
    out.insert(out.end(), main_jpeg.begin() + 2, main_jpeg.end());
    return out;
}

TEST(BasicCodecTests, MagicDetectionPriorityAndGuards) {
    // 1. RAW extension overrides TIFF magic (preventing CR2/DNG misdetection as TIFF).
    std::vector<uint8_t> tiff_hdr = {'I', 'I', 42, 0, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    MemoryByteSource tiff_src(tiff_hdr);
    EXPECT_EQ(DetectFormat(tiff_src, ".cr2"), FormatKind::Raw);
    EXPECT_EQ(DetectFormat(tiff_src, ".tif"), FormatKind::Tiff);

    // 2. WBMP must reject ISOBMFF files starting with 00 00 xx xx 'f' 't' 'y' 'p'.
    std::vector<uint8_t> heic_hdr = {
        0x00, 0x00, 0x00, 0x18, 'f', 't', 'y', 'p', 'h', 'e', 'i', 'c',
        0x00, 0x00, 0x00, 0x00, 'm', 'i', 'f', '1', 'h', 'e', 'i', 'c'
    };
    MemoryByteSource heic_src(heic_hdr);
    EXPECT_EQ(DetectFormat(heic_src, ""), FormatKind::Heif);

    // 3. ICO secondary validation rejects malformed offset < 6 + count*16.
    std::vector<uint8_t> bad_ico(32, 0);
    bad_ico[2] = 1; // type = ICO
    bad_ico[4] = 2; // count = 2 -> requires offset >= 6 + 32 = 38
    bad_ico[18] = 22; // invalid offset = 22 < 38
    MemoryByteSource bad_ico_src(bad_ico);
    EXPECT_NE(DetectFormat(bad_ico_src, ""), FormatKind::Ico);

    // Valid ICO passes secondary check.
    std::vector<uint8_t> good_ico(48, 0);
    good_ico[2] = 1;
    good_ico[4] = 1;
    good_ico[18] = 22; // 6 + 1*16 = 22
    MemoryByteSource good_ico_src(good_ico);
    EXPECT_EQ(DetectFormat(good_ico_src, ""), FormatKind::Ico);

    // 4. TGA heuristic 3-check (colormap_type=0, image_type=2, bpp=24).
    std::vector<uint8_t> tga_hdr(32, 0);
    tga_hdr[2] = 2;  // Uncompressed true-color
    tga_hdr[12] = 16; // width = 16
    tga_hdr[14] = 16; // height = 16
    tga_hdr[16] = 24; // bpp = 24
    MemoryByteSource tga_src(tga_hdr);
    EXPECT_EQ(DetectFormat(tga_src, ""), FormatKind::Tga);
}

TEST(BasicCodecTests, OddDimensionJpegYuv420AndYuv444PlaneSeparation) {
    auto reg = CreateDefaultCodecRegistry();

    // Odd dimensions (37 x 23) with 4:2:0 subsampling:
    // PixelFrame::width/height must be exact 37x23, while U/V planes are ceil(37/2)=19 x ceil(23/2)=12.
    auto jpg420 = EncodeTestJpeg(37, 23, TJSAMP_420);
    ASSERT_FALSE(jpg420.empty());
    MemoryByteSource src420(jpg420);

    DecodeRequest req_yuv{};
    req_yuv.allow_yuv_output = true;
    req_yuv.is_thumbnail = false;
    auto res420 = reg->DecodeAuto(src420, ".jpg", req_yuv);
    ASSERT_TRUE(res420.has_value());
    EXPECT_EQ(res420->width, 37u);
    EXPECT_EQ(res420->height, 23u);
    EXPECT_EQ(res420->format, PixelFormat::YUV420P8);
    // TurboJPEG pads 4:2:0 Y plane dimensions to even multiples (38x24) while PixelFrame keeps exact 37x23.
    EXPECT_EQ(res420->planes[0].width, 38u);
    EXPECT_EQ(res420->planes[0].height, 24u);
    EXPECT_GE(res420->planes[0].stride, 38u);
    EXPECT_EQ(res420->planes[1].width, 19u);
    EXPECT_EQ(res420->planes[1].height, 12u);
    EXPECT_EQ(res420->planes[2].width, 19u);
    EXPECT_EQ(res420->planes[2].height, 12u);
    EXPECT_NE(res420->planes[0].ptr, nullptr);
    EXPECT_NE(res420->planes[1].ptr, nullptr);
    EXPECT_NE(res420->planes[2].ptr, nullptr);

    // Odd dimensions (37 x 23) with 4:4:4 subsampling -> YUV444P8.
    auto jpg444 = EncodeTestJpeg(37, 23, TJSAMP_444);
    ASSERT_FALSE(jpg444.empty());
    MemoryByteSource src444(jpg444);
    auto res444 = reg->DecodeAuto(src444, ".jpg", req_yuv);
    ASSERT_TRUE(res444.has_value());
    EXPECT_EQ(res444->width, 37u);
    EXPECT_EQ(res444->height, 23u);
    EXPECT_EQ(res444->format, PixelFormat::YUV444P8);
    EXPECT_EQ(res444->planes[1].width, 37u);
    EXPECT_EQ(res444->planes[1].height, 23u);

    // Request BGRA8 (allow_yuv_output = false, e.g. Frame 0 GDI) -> straight alpha BGRA8.
    DecodeRequest req_bgra{};
    req_bgra.allow_yuv_output = false;
    auto res_bgra = reg->DecodeAuto(src420, ".jpg", req_bgra);
    ASSERT_TRUE(res_bgra.has_value());
    EXPECT_EQ(res_bgra->format, PixelFormat::BGRA8);
    EXPECT_FALSE(res_bgra->color.is_premultiplied);
    EXPECT_FALSE(res_bgra->color.has_alpha);
    EXPECT_EQ(res_bgra->width, 37u);
    EXPECT_EQ(res_bgra->height, 23u);
}

TEST(BasicCodecTests, CmykJpegReturnsDeclined) {
    // Generate a valid 16x16 CMYK JPEG via TurboJPEG and verify JpegDecoder returns Declined.
    std::vector<uint8_t> cmyk_pixels(16u * 16u * 4u, 128u);
    tjhandle tj = tjInitCompress();
    ASSERT_NE(tj, nullptr);
    unsigned char* jpeg_buf = nullptr;
    unsigned long jpeg_size = 0;
    const int rc = tjCompress2(tj, cmyk_pixels.data(), 16, 0, 16, TJPF_CMYK,
                               &jpeg_buf, &jpeg_size, TJSAMP_444, 90, TJFLAG_FASTDCT);
    ASSERT_EQ(rc, 0);
    ASSERT_NE(jpeg_buf, nullptr);
    ASSERT_GT(jpeg_size, 0ul);
    std::vector<uint8_t> cmyk_jpg(jpeg_buf, jpeg_buf + jpeg_size);
    tjFree(jpeg_buf);
    tjDestroy(tj);

    MemoryByteSource src(cmyk_jpg);
    auto dec = CreateJpegDecoder();
    DecodeRequest req{};
    auto res = dec->Decode(src, req);
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error(), DecodeError::Declined);
}

TEST(BasicCodecTests, ExifThumbnailFourGatesAndOrientationInheritance) {
    // Main image 1600x1200 (4:3) with EXIF orientation 6.
    auto main_jpg = EncodeTestJpeg(1600, 1200, TJSAMP_420, 75);
    ASSERT_FALSE(main_jpg.empty());

    // Gate 4 failure: mismatched aspect ratio thumbnail (320x160 = 2:1 vs 4:3 -> >5% error) must be rejected.
    auto bad_ar_thumb = EncodeTestJpeg(320, 160, TJSAMP_420, 80);
    auto jpg_bad_ar = InjectExifThumbnail(main_jpg, 6, bad_ar_thumb);
    MemoryByteSource src_bad_ar(jpg_bad_ar);
    auto r_bad = ExtractFastPreview(src_bad_ar, ".jpg", PreviewRequest{240, nullptr});
    if (r_bad.has_value()) {
        EXPECT_FALSE(r_bad->used_embedded_thumbnail);
    }

    // Gate 3 failure: too small thumbnail (120x90 < target 320) must be rejected.
    auto small_thumb = EncodeTestJpeg(120, 90, TJSAMP_420, 80);
    auto jpg_small = InjectExifThumbnail(main_jpg, 6, small_thumb);
    MemoryByteSource src_small(jpg_small);
    auto r_small = ExtractFastPreview(src_small, ".jpg", PreviewRequest{320, nullptr});
    if (r_small.has_value()) {
        EXPECT_FALSE(r_small->used_embedded_thumbnail);
    }

    // All 4 gates pass: 320x240 (4:3, >512B, >=320, 0% AR error) -> succeeds and inherits EXIF orientation 6.
    auto good_thumb = EncodeTestJpeg(320, 240, TJSAMP_420, 85);
    ASSERT_GT(good_thumb.size(), 512u);
    auto jpg_good = InjectExifThumbnail(main_jpg, 6, good_thumb);
    MemoryByteSource src_good(jpg_good);
    auto r_good = ExtractFastPreview(src_good, ".jpg", PreviewRequest{320, nullptr});
    ASSERT_TRUE(r_good.has_value());
    EXPECT_TRUE(r_good->used_embedded_thumbnail);
    EXPECT_EQ(r_good->frame.width, 320u);
    EXPECT_EQ(r_good->frame.height, 240u);
    EXPECT_EQ(r_good->frame.exif_orientation, 6u);
    EXPECT_FALSE(r_good->frame.color.is_premultiplied);
}

TEST(BasicCodecTests, RealSampleImagesDecodeCleanly) {
    auto reg = CreateDefaultCodecRegistry();

    // 1. Real JPEG (YUV direct + BGRA)
    {
        std::vector<uint8_t> bytes;
        ASSERT_TRUE(LoadFileBytes(TestImgPath("zoltan-tasi-CLJeQCr2F_A-unsplash.jpg"), bytes));
        MemoryByteSource src(bytes);
        const ProbeInfo info = reg->DetectAndProbe(src, ".jpg");
        EXPECT_EQ(info.format, FormatKind::Jpeg);
        EXPECT_GT(info.width, 0u);
        EXPECT_GT(info.height, 0u);

        DecodeRequest req_yuv{};
        req_yuv.allow_yuv_output = true;
        auto fy = reg->DecodeAuto(src, ".jpg", req_yuv);
        ASSERT_TRUE(fy.has_value());
        EXPECT_TRUE(fy->IsYuv());
        EXPECT_EQ(fy->width, info.width);
        EXPECT_EQ(fy->height, info.height);

        DecodeRequest req_18{};
        req_18.target_max_edge = 320;
        req_18.is_thumbnail = true;
        req_18.allow_yuv_output = false;
        auto ft = reg->DecodeAuto(src, ".jpg", req_18);
        ASSERT_TRUE(ft.has_value());
        EXPECT_EQ(ft->format, PixelFormat::BGRA8);
        EXPECT_FALSE(ft->color.is_premultiplied);
        EXPECT_LT(ft->width, info.width);
    }

    // 2. Real 16-bit PNGs (imageio16.png & png-rgba64be.png)
    for (const char* rel : {"test_images-main/test_images-main/imageio16.png", "wuffs/png-rgba64be.png"}) {
        std::vector<uint8_t> bytes;
        ASSERT_TRUE(LoadFileBytes(TestImgPath(rel), bytes)) << "Missing: " << rel;
        MemoryByteSource src(bytes);
        DecodeRequest req{};
        auto f = reg->DecodeAuto(src, ".png", req);
        ASSERT_TRUE(f.has_value()) << "Failed to decode: " << rel;
        EXPECT_EQ(f->format, PixelFormat::BGRA8);
        EXPECT_FALSE(f->color.is_premultiplied);
        EXPECT_GT(f->width, 0u);
        EXPECT_GT(f->height, 0u);
    }

    // 3. Real >16MP PNG streaming 128 KiB thumbnail (unmapped ByteSource forces streaming ReadAt)
    {
        std::vector<uint8_t> bytes;
        ASSERT_TRUE(LoadFileBytes(TestImgPath("tile/639420212-93ccabbc-4887-49aa-a63f-cfe31e0ee809.png"), bytes));
        MemoryByteSource stream_src(bytes, /*mapped=*/false);
        auto res = ExtractFastPreview(stream_src, ".png", PreviewRequest{320, nullptr});
        ASSERT_TRUE(res.has_value());
        EXPECT_TRUE(res->used_streaming_downsample);
        EXPECT_EQ(res->frame.format, PixelFormat::BGRA8);
        EXPECT_FALSE(res->frame.color.is_premultiplied);
        EXPECT_LE(res->frame.width, 320u);
        EXPECT_LE(res->frame.height, 320u);
        EXPECT_GT(res->frame.width, 0u);
        EXPECT_GT(res->frame.height, 0u);
    }

    // 4. Real WebP (native scaled decode + full decode)
    {
        std::vector<uint8_t> bytes;
        ASSERT_TRUE(LoadFileBytes(TestImgPath("zoltan-tasi-CLJeQCr2F_A-unsplash.webp"), bytes));
        MemoryByteSource src(bytes);
        DecodeRequest req{};
        req.target_max_edge = 400;
        auto f = reg->DecodeAuto(src, ".webp", req);
        ASSERT_TRUE(f.has_value());
        EXPECT_EQ(f->format, PixelFormat::BGRA8);
        EXPECT_FALSE(f->color.is_premultiplied);
        EXPECT_LE(f->width, 400u);
        EXPECT_LE(f->height, 400u);
    }

    // 4b. Real Animated WebP Frame 0 (full + scaled) via UTF-8 Win32 PAL ByteSource
    {
        auto pal = qv::pal::CreateWin32Platform();
        auto anim_src = pal->OpenByteSource(TestImgPath("动画/animated-webp-3.webp"), true);
        ASSERT_NE(anim_src, nullptr);
        DecodeRequest req_full{};
        auto f_anim = reg->DecodeAuto(*anim_src, ".webp", req_full);
        ASSERT_TRUE(f_anim.has_value());
        EXPECT_EQ(f_anim->width, 1280u);
        EXPECT_EQ(f_anim->height, 531u);
        EXPECT_EQ(f_anim->format, PixelFormat::BGRA8);
        EXPECT_FALSE(f_anim->color.is_premultiplied);
    }

    // 5. Real BMP & GIF
    for (const char* rel : {"wuffs/1-bmp-sample-2.bmp", "wuffs/YL-JX4190.gif"}) {
        std::vector<uint8_t> bytes;
        ASSERT_TRUE(LoadFileBytes(TestImgPath(rel), bytes)) << "Missing: " << rel;
        MemoryByteSource src(bytes);
        DecodeRequest req{};
        auto f = reg->DecodeAuto(src, "", req);
        ASSERT_TRUE(f.has_value()) << "Failed: " << rel;
        EXPECT_EQ(f->format, PixelFormat::BGRA8);
        EXPECT_FALSE(f->color.is_premultiplied);
        EXPECT_GT(f->width, 0u);
        EXPECT_GT(f->height, 0u);
    }
}

TEST(BasicCodecTests, TruncatedAndCorruptStreamsZeroCrashZeroLeak) {
    auto reg = CreateDefaultCodecRegistry();
    std::vector<uint8_t> valid_jpg = EncodeTestJpeg(64, 48, TJSAMP_420);
    ASSERT_GT(valid_jpg.size(), 64u);

    // Test various truncated prefixes of JPEG, PNG, WebP, GIF, BMP
    const std::vector<std::vector<uint8_t>> malformed_cases = {
        {},
        {0xFF, 0xD8, 0xFF, 0xE1, 0xFF, 0xFF, 'E', 'x', 'i', 'f', 0, 0},
        std::vector<uint8_t>(valid_jpg.begin(), valid_jpg.begin() + 32),
        {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0, 0, 0, 13, 'I', 'H', 'D', 'R', 0, 0, 0, 10},
        {'R', 'I', 'F', 'F', 0x10, 0, 0, 0, 'W', 'E', 'B', 'P', 'V', 'P', '8', ' '},
        {'G', 'I', 'F', '8', '9', 'a', 0x10, 0x00, 0x10, 0x00},
        {'B', 'M', 0x36, 0x00, 0x00, 0x00, 0, 0, 0, 0, 0x36, 0, 0, 0}
    };

    for (const auto& blob : malformed_cases) {
        MemoryByteSource src(blob);
        (void)reg->DetectAndProbe(src, "");
        DecodeRequest req{};
        auto res = reg->DecodeAuto(src, "", req);
        (void)res;
        ExifData exif{};
        (void)ParseExifFromJpeg(blob, exif);
    }
}

struct SyntheticExrCh { const char* name; int32_t xs, ys; float base, dx, dy; };

std::vector<uint8_t> BuildSyntheticScanlineExr(
    int32_t min_x, int32_t min_y, int32_t max_x, int32_t max_y,
    const std::vector<SyntheticExrCh>& chs) {
    std::vector<uint8_t> out = {0x76, 0x2F, 0x31, 0x01, 2, 0, 0, 0};
    auto append = [](std::vector<uint8_t>& v, const void* p, size_t n) {
        const auto* b = static_cast<const uint8_t*>(p);
        v.insert(v.end(), b, b + n);
    };
    auto push_i32 = [&](int32_t v) { append(out, &v, 4); };
    auto push_f32 = [&](float v) { append(out, &v, 4); };
    auto push_str = [&](const char* s) { append(out, s, std::strlen(s) + 1u); };
    auto fdiv = [](int64_t a, int64_t b) {
        int64_t q = a / b, r = a % b;
        return (r != 0 && ((r < 0) != (b < 0))) ? q - 1 : q;
    };

    std::vector<uint8_t> cl;
    for (const auto& c : chs) {
        const int32_t pt = 2; // EXR_PIXEL_FLOAT
        const uint8_t pad[4] = {};
        append(cl, c.name, std::strlen(c.name) + 1u);
        append(cl, &pt, 4); append(cl, pad, 4);
        append(cl, &c.xs, 4); append(cl, &c.ys, 4);
    }
    cl.push_back(0);
    push_str("channels"); push_str("chlist"); push_i32(static_cast<int32_t>(cl.size()));
    out.insert(out.end(), cl.begin(), cl.end());
    push_str("compression"); push_str("compression"); push_i32(1); out.push_back(0);
    push_str("dataWindow"); push_str("box2i"); push_i32(16);
    push_i32(min_x); push_i32(min_y); push_i32(max_x); push_i32(max_y);
    push_str("displayWindow"); push_str("box2i"); push_i32(16);
    push_i32(min_x); push_i32(min_y); push_i32(max_x); push_i32(max_y);
    push_str("lineOrder"); push_str("lineOrder"); push_i32(1); out.push_back(0);
    push_str("pixelAspectRatio"); push_str("float"); push_i32(4); push_f32(1.0f);
    push_str("screenWindowCenter"); push_str("v2f"); push_i32(8); push_f32(0.0f); push_f32(0.0f);
    push_str("screenWindowWidth"); push_str("float"); push_i32(4); push_f32(1.0f);
    out.push_back(0);

    const size_t off_pos = out.size();
    out.resize(off_pos + static_cast<size_t>(max_y - min_y + 1) * 8u, 0);
    std::vector<int32_t> row_idx(chs.size(), 0);
    for (int32_t y = min_y; y <= max_y; ++y) {
        const uint64_t boff = out.size();
        std::memcpy(out.data() + off_pos + static_cast<size_t>(y - min_y) * 8u, &boff, 8);
        push_i32(y);
        const size_t sz_pos = out.size();
        push_i32(0);
        const size_t dstart = out.size();
        for (size_t ci = 0; ci < chs.size(); ++ci) {
            const auto& c = chs[ci];
            if (y % c.ys != 0) continue;
            const int32_t nx = static_cast<int32_t>(fdiv(max_x, c.xs) - fdiv(static_cast<int64_t>(min_x) - 1, c.xs));
            const int32_t ry = row_idx[ci]++;
            for (int32_t sx = 0; sx < nx; ++sx)
                push_f32(c.base + c.dx * static_cast<float>(sx) + c.dy * static_cast<float>(ry));
        }
        const int32_t psz = static_cast<int32_t>(out.size() - dstart);
        std::memcpy(out.data() + sz_pos, &psz, 4);
    }
    return out;
}

uint16_t ExrHalfAt(const PixelFrame& f, uint32_t x, uint32_t y, uint32_t ch) {
    return reinterpret_cast<const uint16_t*>(f.planes[0].ptr + static_cast<size_t>(y) * f.planes[0].stride)[x * 4u + ch];
}

TEST(BasicCodecTests, ExrSubsampledChannelsAndNegativeDataWindowSafe) {
    auto dec = CreateExrHdrDecoder();
    DecodeRequest req{};

    // 1. Subsampled R/G/B/A (16x16, 2x2): must not over-read channel planes under ASan.
    {
        MemoryByteSource src(BuildSyntheticScanlineExr(0, 0, 15, 15, {
            {"A", 2, 2, 0.5f, 0, 0}, {"B", 2, 2, 0.25f, 0, 0}, {"G", 2, 2, 0.75f, 0, 0}, {"R", 2, 2, 1.0f, 0, 0}}));
        auto res = dec->Decode(src, req);
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->width, 16u); EXPECT_EQ(res->height, 16u);
        EXPECT_EQ(res->format, PixelFormat::RGBA16F); EXPECT_TRUE(res->color.has_alpha);
        EXPECT_EQ(ExrHalfAt(*res, 15, 15, 0), 0x3C00u); EXPECT_EQ(ExrHalfAt(*res, 15, 15, 1), 0x3A00u);
        EXPECT_EQ(ExrHalfAt(*res, 15, 15, 2), 0x3400u); EXPECT_EQ(ExrHalfAt(*res, 15, 15, 3), 0x3800u);
    }
    // 2. Subsampled grayscale Y (8x6, 2x2) -> replicated to RGB, alpha = 1.0.
    {
        MemoryByteSource src(BuildSyntheticScanlineExr(0, 0, 7, 5, {{"Y", 2, 2, 0.5f, 0.25f, 0}}));
        auto res = dec->Decode(src, req);
        ASSERT_TRUE(res.has_value());
        EXPECT_FALSE(res->color.has_alpha);
        EXPECT_EQ(ExrHalfAt(*res, 1, 1, 0), 0x3800u);
        EXPECT_EQ(ExrHalfAt(*res, 5, 5, 2), 0x3C00u);
        EXPECT_EQ(ExrHalfAt(*res, 5, 5, 3), 0x3C00u);
    }
    // 3. Mixed 1:1 and subsampled channels (R 1x1, G 2x1, B 1x2, A 2x2).
    {
        MemoryByteSource src(BuildSyntheticScanlineExr(0, 0, 7, 5, {
            {"A", 2, 2, 0.25f, 0.25f, 0}, {"B", 1, 2, 0.5f, 0, 0.25f},
            {"G", 2, 1, 0.25f, 0.25f, 0}, {"R", 1, 1, 0.25f, 0.25f, 0}}));
        auto res = dec->Decode(src, req);
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(ExrHalfAt(*res, 3, 2, 0), 0x3C00u); EXPECT_EQ(ExrHalfAt(*res, 3, 2, 1), 0x3800u);
        EXPECT_EQ(ExrHalfAt(*res, 3, 2, 2), 0x3A00u); EXPECT_EQ(ExrHalfAt(*res, 3, 2, 3), 0x3800u);
    }
    // 4. Negative data_window origin ([-3, 2] x [-3, 2], 2x2 subsampling).
    {
        MemoryByteSource src(BuildSyntheticScanlineExr(-3, -3, 2, 2, {
            {"B", 2, 2, 0.5f, 0, 0}, {"G", 2, 2, 0.25f, 0, 0.25f}, {"R", 2, 2, 0.25f, 0.25f, 0}}));
        auto res = dec->Decode(src, req);
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(ExrHalfAt(*res, 0, 0, 0), 0x3400u); // coord -3 clamped to sample 0 (-2)
        EXPECT_EQ(ExrHalfAt(*res, 3, 3, 0), 0x3800u); // coord  0 -> sample 1
        EXPECT_EQ(ExrHalfAt(*res, 5, 5, 1), 0x3A00u); // coord  2 -> sample 2
    }
    // 5. Zero-sample subsampled plane (min_x=1, max_x=1, x_sampling=2 -> cw=0) must be rejected.
    {
        MemoryByteSource src(BuildSyntheticScanlineExr(1, 0, 1, 1, {{"R", 2, 1, 1.0f, 0, 0}}));
        auto res = dec->Decode(src, req);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), DecodeError::CorruptData);
    }
}

} // namespace
