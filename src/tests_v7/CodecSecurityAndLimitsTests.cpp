#include <gtest/gtest.h>
#include "../codecs/src/codec_internal.h"
#include "qv_codecs/decoder.h"
#include "qv_codecs/exif_parser.h"
#include "qv_codecs/image_metadata.h"
#include "qv_codecs/preview_extractor.h"
#include "qv_core/byte_source.h"
#include "qv_core/memory_governor.h"
#include "qv_core/seekable_byte_reader.h"
#include "qv_pal/platform.h"
#include "qv_ui/info_panel.h"
#include "viewer_metadata_bridge.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <zlib.h>

namespace {

class MemByteSource final : public qv::core::IByteSource {
public:
    explicit MemByteSource(std::span<const uint8_t> v, bool mapped = true) : v_(v), mapped_(mapped) {}
    uint64_t Size() const noexcept override { return v_.size(); }
    bool IsMapped() const noexcept override { return mapped_; }
    std::span<const uint8_t> MappedView() const noexcept override { return mapped_ ? v_ : std::span<const uint8_t>{}; }
    size_t ReadAt(uint64_t off, std::span<uint8_t> dst) noexcept override {
        if (off >= v_.size()) return 0;
        const size_t n = std::min<size_t>(dst.size(), static_cast<size_t>(v_.size() - off));
        std::memcpy(dst.data(), v_.data() + off, n);
        return n;
    }
private:
    std::span<const uint8_t> v_;
    bool mapped_ = true;
};

void PushU16LE(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFFu));
    b.push_back(static_cast<uint8_t>(v >> 8));
}
void PushU32LE(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}
void PushU16BE(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v >> 8));
    b.push_back(static_cast<uint8_t>(v & 0xFFu));
}
void PushU32BE(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    b.push_back(static_cast<uint8_t>(v & 0xFFu));
}

std::vector<uint8_t> MakeValidIcc132() {
    std::vector<uint8_t> icc(132u, 0u);
    icc[36] = 'a'; icc[37] = 'c'; icc[38] = 's'; icc[39] = 'p';
    return icc;
}

// Builds a minimal Classic TIFF with optional CMYK + ICC or self-loop IFD or huge dimensions.
std::vector<uint8_t> MakeSyntheticTiff(uint32_t w, uint32_t h, uint16_t photometric, uint16_t spp,
                                       bool self_loop_ifd, bool attach_icc, bool corrupt_icc) {
    std::vector<uint8_t> t;
    t.push_back('I'); t.push_back('I');
    PushU16LE(t, 42u);
    PushU32LE(t, 8u); // IFD0 at offset 8

    const uint16_t num_entries = attach_icc ? 9u : 8u;
    PushU16LE(t, num_entries);

    const uint32_t after_ifd = 8u + 2u + static_cast<uint32_t>(num_entries) * 12u + 4u;
    const uint32_t pixel_off = after_ifd;
    const uint32_t pixel_bytes = (w <= 64u && h <= 64u) ? (w * h * spp) : 16u;
    const uint32_t icc_off = pixel_off + pixel_bytes;

    auto add_entry = [&](uint16_t tag, uint16_t type, uint32_t cnt, uint32_t val) {
        PushU16LE(t, tag); PushU16LE(t, type); PushU32LE(t, cnt); PushU32LE(t, val);
    };
    add_entry(256u, 4u, 1u, w);
    add_entry(257u, 4u, 1u, h);
    add_entry(258u, 3u, 1u, 8u);
    add_entry(259u, 3u, 1u, 1u); // Uncompressed
    add_entry(262u, 3u, 1u, photometric);
    add_entry(273u, 4u, 1u, pixel_off);
    add_entry(277u, 3u, 1u, spp);
    add_entry(279u, 4u, 1u, pixel_bytes);
    if (attach_icc) {
        add_entry(34675u, 7u, 132u, icc_off);
    }
    PushU32LE(t, self_loop_ifd ? 8u : 0u); // Next IFD offset

    t.resize(pixel_off + pixel_bytes, 0x40u);
    if (attach_icc) {
        auto icc = MakeValidIcc132();
        if (corrupt_icc) icc[36] = 'X'; // Break 'acsp' signature
        t.insert(t.end(), icc.begin(), icc.end());
    }
    return t;
}

std::vector<uint8_t> MakeSyntheticTiledTiff(uint32_t w, uint32_t h, uint32_t tile_w, uint32_t tile_h,
                                            uint16_t spp, uint16_t predictor, uint32_t tile_bytes_len = 16u) {
    std::vector<uint8_t> t;
    t.push_back('I'); t.push_back('I');
    PushU16LE(t, 42u);
    PushU32LE(t, 8u);

    const uint16_t num_entries = 11u;
    PushU16LE(t, num_entries);
    const uint32_t pixel_off = 8u + 2u + static_cast<uint32_t>(num_entries) * 12u + 4u;

    auto add_entry = [&](uint16_t tag, uint16_t type, uint32_t cnt, uint32_t val) {
        PushU16LE(t, tag); PushU16LE(t, type); PushU32LE(t, cnt); PushU32LE(t, val);
    };
    add_entry(256u, 4u, 1u, w);
    add_entry(257u, 4u, 1u, h);
    add_entry(258u, 3u, 1u, 8u);
    add_entry(259u, 3u, 1u, 1u); // Uncompressed
    add_entry(262u, 3u, 1u, 2u); // RGB
    add_entry(277u, 3u, 1u, spp);
    add_entry(317u, 3u, 1u, predictor);
    add_entry(322u, 4u, 1u, tile_w);
    add_entry(323u, 4u, 1u, tile_h);
    add_entry(324u, 4u, 1u, pixel_off);
    add_entry(325u, 4u, 1u, tile_bytes_len);
    PushU32LE(t, 0u);
    t.resize(pixel_off + tile_bytes_len, 0x22u);
    return t;
}

std::vector<uint8_t> MakeSyntheticDeflateTiff(uint32_t w, uint32_t h, uint16_t spp,
                                              const std::vector<uint8_t>& strip_data) {
    std::vector<uint8_t> t;
    t.push_back('I'); t.push_back('I');
    PushU16LE(t, 42u);
    PushU32LE(t, 8u);

    const uint16_t num_entries = 9u;
    PushU16LE(t, num_entries);
    const uint32_t strip_off = 8u + 2u + static_cast<uint32_t>(num_entries) * 12u + 4u;

    auto add_entry = [&](uint16_t tag, uint16_t type, uint32_t cnt, uint32_t val) {
        PushU16LE(t, tag); PushU16LE(t, type); PushU32LE(t, cnt); PushU32LE(t, val);
    };
    add_entry(256u, 4u, 1u, w);
    add_entry(257u, 4u, 1u, h);
    add_entry(258u, 3u, 1u, 8u);
    add_entry(259u, 3u, 1u, 8u); // Deflate
    add_entry(262u, 3u, 1u, 2u); // RGB
    add_entry(273u, 4u, 1u, strip_off);
    add_entry(277u, 3u, 1u, spp);
    add_entry(278u, 4u, 1u, h);  // RowsPerStrip = full height
    add_entry(279u, 4u, 1u, static_cast<uint32_t>(strip_data.size()));
    PushU32LE(t, 0u);
    t.insert(t.end(), strip_data.begin(), strip_data.end());
    return t;
}

std::vector<uint8_t> MakeSyntheticPsd32WithNaN(uint32_t w, uint32_t h) {
    std::vector<uint8_t> d = {'8', 'B', 'P', 'S'};
    PushU16BE(d, 1u); // PSD
    for (int i = 0; i < 6; ++i) d.push_back(0u);
    PushU16BE(d, 4u); // RGBA
    PushU32BE(d, h);
    PushU32BE(d, w);
    PushU16BE(d, 32u); // 32-bit float
    PushU16BE(d, 3u);  // RGB
    PushU32BE(d, 0u);  // Color mode data len
    PushU32BE(d, 0u);  // Image resources len
    PushU32BE(d, 0u);  // Layer and mask len
    PushU16BE(d, 0u);  // Raw compression

    auto push_f32be = [&](float f) {
        uint32_t bits = 0;
        std::memcpy(&bits, &f, sizeof(bits));
        PushU32BE(d, bits);
    };
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float pinf = std::numeric_limits<float>::infinity();
    // 4 planar channels (R, G, B, A)
    for (uint32_t ch = 0; ch < 4u; ++ch) {
        for (uint32_t i = 0; i < w * h; ++i) {
            if (ch == 0u && i == 0u) push_f32be(qnan);
            else if (ch == 1u && i == 0u) push_f32be(pinf);
            else if (ch == 3u && i == 0u) push_f32be(qnan);
            else push_f32be(0.5f);
        }
    }
    return d;
}

TEST(CodecSecurityAndLimitsTests, TiffCycleIfdBigTiffAndCmykIccDiscard) {
    auto dec = qv::codecs::CreateTiffDecoder();

    // 1. Audit 02 #6: Self-loop IFD terminates cleanly via tortoise-and-hare.
    {
        auto loop_tiff = MakeSyntheticTiff(4u, 4u, 2u, 3u, /*self_loop=*/true, false, false);
        MemByteSource src(loop_tiff);
        qv::codecs::ProbeInfo info{};
        ASSERT_TRUE(dec->Probe(src, ".tif", info));
        EXPECT_EQ(info.page_count, 1u);
    }

    // 2. BigTIFF (magic 43): truncated header returns CorruptData; valid 64-bit BigTIFF decodes natively.
    {
        std::vector<uint8_t> trunc_bigtiff = {'I', 'I', 43u, 0u, 8u, 0u, 0u, 0u, 16u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
        MemByteSource src(trunc_bigtiff);
        qv::codecs::DecodeRequest req{};
        auto res = dec->Decode(src, req);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), qv::codecs::DecodeError::CorruptData);
    }
    {
        // Build minimal 2x2 RGB 8-bit uncompressed BigTIFF (magic 43, 8-byte IFD count, 20-byte entries).
        std::vector<uint8_t> bt;
        auto push16 = [&](uint16_t v) { bt.push_back(static_cast<uint8_t>(v)); bt.push_back(static_cast<uint8_t>(v >> 8)); };
        auto push64 = [&](uint64_t v) { for (int i = 0; i < 8; ++i) bt.push_back(static_cast<uint8_t>(v >> (i * 8))); };
        auto push_ent = [&](uint16_t tag, uint16_t type, uint64_t cnt, uint64_t val) {
            push16(tag); push16(type); push64(cnt); push64(val);
        };
        bt.push_back('I'); bt.push_back('I'); push16(43u); push16(8u); push16(0u); push64(16u);
        const uint64_t num_entries = 8u;
        const uint64_t pixel_off = 16u + 8u + num_entries * 20u + 8u;
        push64(num_entries);
        push_ent(256u, 4u, 1u, 2u);            // ImageWidth = 2
        push_ent(257u, 4u, 1u, 2u);            // ImageLength = 2
        push_ent(258u, 3u, 1u, 8u);            // BitsPerSample = 8
        push_ent(259u, 3u, 1u, 1u);            // Compression = None
        push_ent(262u, 3u, 1u, 2u);            // Photometric = RGB
        push_ent(273u, 16u, 1u, pixel_off);    // StripOffsets (LONG8)
        push_ent(277u, 3u, 1u, 3u);            // SamplesPerPixel = 3
        push_ent(279u, 16u, 1u, 12u);          // StripByteCounts (LONG8)
        push64(0u);                            // Next IFD = 0
        for (int i = 0; i < 4; ++i) { bt.push_back(200u); bt.push_back(100u); bt.push_back(50u); }
        MemByteSource src(bt);
        qv::codecs::ProbeInfo pi{};
        ASSERT_TRUE(dec->Probe(src, ".tif", pi));
        EXPECT_EQ(pi.width, 2u);
        EXPECT_EQ(pi.height, 2u);
        auto res = dec->Decode(src, {});
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->width, 2u);
        EXPECT_EQ(res->height, 2u);
        EXPECT_EQ(res->planes[0].ptr[2], 200u); // R in BGRA8
        EXPECT_EQ(res->planes[0].ptr[1], 100u); // G
        EXPECT_EQ(res->planes[0].ptr[0], 50u);  // B
    }

    // 3. Audit 02 #1: Thumbnail 256 MiB pixel budget fuse trips immediately without OOM.
    {
        auto huge_tiff = MakeSyntheticTiff(10000u, 10000u, 2u, 3u, false, false, false);
        MemByteSource src(huge_tiff);
        qv::codecs::DecodeRequest req{};
        req.is_thumbnail = true;
        auto res = dec->Decode(src, req);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), qv::codecs::DecodeError::BudgetExceeded);
    }

    // 4. Audit 02 #10: CMYK TIFF converts to BGRA8 and discards original CMYK ICC.
    {
        auto cmyk_tiff = MakeSyntheticTiff(4u, 4u, 5u, 4u, false, /*attach_icc=*/true, false);
        MemByteSource src(cmyk_tiff);
        qv::codecs::DecodeRequest req{};
        auto res = dec->Decode(src, req);
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->format, qv::core::PixelFormat::BGRA8);
        EXPECT_EQ(res->color.icc_bytes, nullptr);
        EXPECT_EQ(res->color.icc_size, 0u);
    }

    // 5. Audit 02 #10: RGB TIFF attaches valid ICC and rejects corrupted ICC (missing 'acsp').
    {
        auto rgb_good = MakeSyntheticTiff(4u, 4u, 2u, 3u, false, true, false);
        MemByteSource src_good(rgb_good);
        auto r1 = dec->Decode(src_good, {});
        ASSERT_TRUE(r1.has_value());
        EXPECT_EQ(r1->color.icc_size, 132u);

        auto rgb_bad = MakeSyntheticTiff(4u, 4u, 2u, 3u, false, true, /*corrupt_icc=*/true);
        MemByteSource src_bad(rgb_bad);
        auto r2 = dec->Decode(src_bad, {});
        ASSERT_TRUE(r2.has_value());
        EXPECT_EQ(r2->color.icc_size, 0u);
    }
}

TEST(CodecSecurityAndLimitsTests, TiffBoundsTileOverflowAndStreamingDeflateHardening) {
    auto dec = qv::codecs::CreateTiffDecoder();

    // 1. Tile dimension overflow (tile_w * spp * tile_h wraps mod 2^64 to 0) rejected before allocation.
    {
        auto bad_tile = MakeSyntheticTiledTiff(16u, 16u, 0x40000000u, 0x80000000u, 4u, 2u);
        MemByteSource src(bad_tile);
        auto res = dec->Decode(src, {});
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), qv::codecs::DecodeError::BudgetExceeded);
    }

    // 2. DecodeRegion guards dst_width >= 0x40000000 (32-bit stride wrap), huge IFD edge, and non-finite norm_rect.
    {
        auto valid_tiff = MakeSyntheticTiff(4u, 4u, 2u, 3u, false, false, false);
        MemByteSource src(valid_tiff);

        qv::codecs::RegionRequest wrap_zero{};
        wrap_zero.dst_width = 0x40000000u;
        wrap_zero.dst_height = 1u;
        auto r1 = dec->DecodeRegion(src, wrap_zero);
        ASSERT_FALSE(r1.has_value());
        EXPECT_EQ(r1.error(), qv::codecs::DecodeError::BudgetExceeded);

        qv::codecs::RegionRequest wrap_small{};
        wrap_small.dst_width = 0x40000001u;
        wrap_small.dst_height = 1u;
        auto r2 = dec->DecodeRegion(src, wrap_small);
        ASSERT_FALSE(r2.has_value());
        EXPECT_EQ(r2.error(), qv::codecs::DecodeError::BudgetExceeded);

        qv::codecs::RegionRequest nan_rect{};
        nan_rect.norm_rect[0] = std::numeric_limits<float>::quiet_NaN();
        nan_rect.norm_rect[1] = -std::numeric_limits<float>::infinity();
        nan_rect.norm_rect[2] = std::numeric_limits<float>::infinity();
        nan_rect.norm_rect[3] = std::numeric_limits<float>::quiet_NaN();
        nan_rect.dst_width = 2u;
        nan_rect.dst_height = 2u;
        auto r3 = dec->DecodeRegion(src, nan_rect);
        ASSERT_TRUE(r3.has_value());
        EXPECT_EQ(r3->width, 2u);
        EXPECT_EQ(r3->height, 2u);
    }
    {
        auto giant_ifd = MakeSyntheticTiff(0xFFFFFFFFu, 4u, 2u, 3u, false, false, false);
        MemByteSource src(giant_ifd);
        qv::codecs::RegionRequest req{};
        req.dst_width = 4u;
        req.dst_height = 4u;
        auto res = dec->DecodeRegion(src, req);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), qv::codecs::DecodeError::BudgetExceeded);
    }

    // 3. Truncated giant Deflate strips (>256 MiB uncompressed) return CorruptData without hanging.
    {
        // 16384 x 6000 x 3 = ~281 MiB > kMaxUnitUncompBytes (enters streaming Deflate path).
        // Truncated zlib stored block triggers Z_BUF_ERROR.
        const std::vector<uint8_t> trunc_z = {0x78u, 0x9Cu, 0x01u, 0x04u, 0x00u, 0xFBu, 0xFFu, 0x11u};
        auto tiff = MakeSyntheticDeflateTiff(16384u, 6000u, 3u, trunc_z);
        MemByteSource src(tiff);
        qv::codecs::DecodeRequest req{};
        req.target_max_edge = 64u;
        auto res = dec->Decode(src, req);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), qv::codecs::DecodeError::CorruptData);
    }
    {
        // Valid zlib stream ending mid-row (Z_STREAM_END before filled == strip_row_bytes) returns CorruptData.
        const std::vector<uint8_t> raw(16u, 0x5Au);
        uLongf comp_len = compressBound(static_cast<uLong>(raw.size()));
        std::vector<uint8_t> short_z(static_cast<size_t>(comp_len));
        ASSERT_EQ(compress2(short_z.data(), &comp_len, raw.data(), static_cast<uLong>(raw.size()), Z_BEST_SPEED), Z_OK);
        short_z.resize(static_cast<size_t>(comp_len));

        auto tiff = MakeSyntheticDeflateTiff(16384u, 6000u, 3u, short_z);
        MemByteSource src(tiff);
        qv::codecs::DecodeRequest req{};
        req.target_max_edge = 64u;
        auto res = dec->Decode(src, req);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), qv::codecs::DecodeError::CorruptData);
    }

    // 4. Cancellation during streaming Deflate terminates promptly with DecodeError::Cancelled.
    {
        constexpr uint32_t kW = 16384u;
        constexpr uint32_t kH = 6000u;
        constexpr uint64_t kTotalBytes = static_cast<uint64_t>(kW) * kH * 3ull;
        std::vector<uint8_t> zero_chunk(1024u * 1024u, 0u);
        std::vector<uint8_t> comp;
        comp.reserve(512u * 1024u);

        z_stream zs{};
        ASSERT_EQ(deflateInit(&zs, Z_BEST_SPEED), Z_OK);
        uint64_t remaining = kTotalBytes;
        std::vector<uint8_t> out_buf(64u * 1024u);
        while (remaining > 0u) {
            const size_t n = static_cast<size_t>(std::min<uint64_t>(remaining, zero_chunk.size()));
            zs.next_in = zero_chunk.data();
            zs.avail_in = static_cast<uInt>(n);
            const int flush = (remaining == n) ? Z_FINISH : Z_NO_FLUSH;
            int rc = Z_OK;
            do {
                zs.next_out = out_buf.data();
                zs.avail_out = static_cast<uInt>(out_buf.size());
                rc = deflate(&zs, flush);
                ASSERT_TRUE(rc == Z_OK || rc == Z_STREAM_END);
                const size_t produced = out_buf.size() - zs.avail_out;
                comp.insert(comp.end(), out_buf.data(), out_buf.data() + produced);
            } while (zs.avail_out == 0u);
            remaining -= n;
        }
        deflateEnd(&zs);

        auto tiff = MakeSyntheticDeflateTiff(kW, kH, 3u, comp);
        MemByteSource src(tiff);
        bool cancel_flag = false;
        qv::codecs::DecodeRequest req{};
        req.target_max_edge = 64u;
        req.cancel_flag = &cancel_flag;

        std::thread canceller([&]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            std::atomic_ref<bool>(cancel_flag).store(true, std::memory_order_release);
        });
        auto res = dec->Decode(src, req);
        canceller.join();
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), qv::codecs::DecodeError::Cancelled);
    }
}

TEST(CodecSecurityAndLimitsTests, Psd32BitSanitizesNaNAndInf) {
    auto psd = MakeSyntheticPsd32WithNaN(4u, 3u);
    MemByteSource src(psd);
    auto dec = qv::codecs::CreatePsdDecoder();
    qv::codecs::ProbeInfo info{};
    ASSERT_TRUE(dec->Probe(src, ".psd", info));
    EXPECT_EQ(info.width, 4u);
    EXPECT_EQ(info.height, 3u);

    auto res = dec->Decode(src, {});
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res->format, qv::core::PixelFormat::RGBA32F);
    const auto* px = reinterpret_cast<const float*>(res->planes[0].ptr);
    EXPECT_FLOAT_EQ(px[0], 0.0f);     // NaN -> 0
    EXPECT_FLOAT_EQ(px[1], 65504.0f); // +Inf -> 65504
    EXPECT_FLOAT_EQ(px[3], 1.0f);     // Alpha NaN -> 1
}

TEST(CodecSecurityAndLimitsTests, ExrAndHdrRealSamplesDecodeIfPresent) {
    auto exr_dec = qv::codecs::CreateExrHdrDecoder();
    auto load_file = [](const std::string& p, std::vector<uint8_t>& out) -> bool {
        std::ifstream f(p, std::ios::binary | std::ios::ate);
        if (!f) return false;
        const auto sz = f.tellg();
        if (sz <= 0) return false;
        out.resize(static_cast<size_t>(sz));
        f.seekg(0);
        return static_cast<bool>(f.read(reinterpret_cast<char*>(out.data()), sz));
    };

    const std::string base = QV_TEST_IMG_DIR;
    std::vector<uint8_t> bytes;
    if (load_file(base + "/test_images-main/test_images-main/WideColorGamut.exr", bytes)) {
        MemByteSource src(bytes);
        qv::codecs::DecodeRequest req{};
        req.prefer_hdr_fp16 = true;
        auto res = exr_dec->Decode(src, req);
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->format, qv::core::PixelFormat::RGBA16F);
        EXPECT_GT(res->width, 0u);
        EXPECT_GT(res->height, 0u);
    }
}

TEST(CodecSecurityAndLimitsTests, IcoDibAndMaskAndAniBombGuards) {
    auto dec = qv::codecs::CreateIcoAniDecoder();

    // 1. 1bpp 2x2 ICO with palette + AND mask (pixel 0 transparent, others opaque).
    {
        std::vector<uint8_t> ico;
        PushU16LE(ico, 0u); PushU16LE(ico, 1u); PushU16LE(ico, 1u); // ICONDIR: 1 entry
        // Entry: 2x2, 2 colors, offset=22, size=40(hdr)+8(pal)+8(xor)+8(and)=64
        ico.push_back(2u); ico.push_back(2u); ico.push_back(2u); ico.push_back(0u);
        PushU16LE(ico, 1u); PushU16LE(ico, 1u);
        PushU32LE(ico, 64u); PushU32LE(ico, 22u);

        // BITMAPINFOHEADER (40 bytes)
        PushU32LE(ico, 40u); PushU32LE(ico, 2u); PushU32LE(ico, 4u); // height=2*2
        PushU16LE(ico, 1u); PushU16LE(ico, 1u); // 1bpp
        PushU32LE(ico, 0u); PushU32LE(ico, 0u); PushU32LE(ico, 0u); PushU32LE(ico, 0u);
        PushU32LE(ico, 2u); PushU32LE(ico, 0u);
        // Palette: idx0=blue(255,0,0,0), idx1=red(0,0,255,0)
        ico.insert(ico.end(), {255u, 0u, 0u, 0u, 0u, 0u, 255u, 0u});
        // XOR rows (bottom-up, 4B stride each): row1=0x00, row0=0xC0
        ico.insert(ico.end(), {0x00u, 0u, 0u, 0u, 0xC0u, 0u, 0u, 0u});
        // AND mask (bottom-up): row1=0x00 (opaque), row0=0x80 (top-left pixel transparent)
        ico.insert(ico.end(), {0x00u, 0u, 0u, 0u, 0x80u, 0u, 0u, 0u});

        MemByteSource src(ico);
        auto res = dec->Decode(src, {});
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->width, 2u);
        EXPECT_EQ(res->height, 2u);
        EXPECT_EQ(res->planes[0].ptr[3], 0u);   // (0,0) transparent via AND mask
        EXPECT_EQ(res->planes[0].ptr[7], 255u); // (1,0) opaque
    }

    // 2. Audit 02 #8: ANI bomb (>1024 frames in anih) rejected immediately.
    {
        std::vector<uint8_t> ani = {'R', 'I', 'F', 'F'};
        PushU32LE(ani, 48u);
        ani.insert(ani.end(), {'A', 'C', 'O', 'N', 'a', 'n', 'i', 'h'});
        PushU32LE(ani, 36u);
        PushU32LE(ani, 36u);    // cbSize
        PushU32LE(ani, 2000u);  // numFrames > 1024 (bomb!)
        PushU32LE(ani, 2000u);  // numSteps
        PushU32LE(ani, 32u);    // cx
        PushU32LE(ani, 32u);    // cy
        PushU32LE(ani, 32u);    // bitCount
        PushU32LE(ani, 1u);     // planes
        PushU32LE(ani, 6u);     // jiffies
        PushU32LE(ani, 1u);     // flags

        MemByteSource src(ani);
        qv::codecs::ProbeInfo info{};
        EXPECT_FALSE(dec->Probe(src, ".ani", info));
        auto res = dec->Decode(src, {});
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), qv::codecs::DecodeError::BudgetExceeded);
    }
}

TEST(CodecSecurityAndLimitsTests, PcxLimitEpsEpsiAndRawThumbnailGuards) {
    auto legacy = qv::codecs::CreateStbEpsTgaDecoder();

    // 1. Audit 02 #8: PCX > 32768px rejected.
    {
        std::vector<uint8_t> pcx(128u, 0u);
        pcx[0] = 0x0Au; pcx[1] = 5u; pcx[2] = 1u; pcx[3] = 8u;
        // xmax = 40000 -> width = 40001 > 32768
        pcx[8] = static_cast<uint8_t>(40000u & 0xFFu);
        pcx[9] = static_cast<uint8_t>(40000u >> 8);
        pcx[10] = 10u; pcx[65] = 3u;
        MemByteSource src(pcx);
        auto res = legacy->Decode(src, {});
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), qv::codecs::DecodeError::BudgetExceeded);
    }

    // 2. Audit 02 #8: EPS ASCII EPSI valid 2x2 8-bit preview & oversized bomb rejection.
    {
        const std::string eps_ok =
            "%!PS-Adobe-3.0 EPSF-3.0\n"
            "%%BeginPreview: 2 2 8 2\n"
            "% 00FF\n"
            "% 8000\n"
            "%%EndPreview\n";
        MemByteSource src_ok(std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(eps_ok.data()), eps_ok.size()));
        auto ok = legacy->Decode(src_ok, {});
        ASSERT_TRUE(ok.has_value());
        EXPECT_EQ(ok->width, 2u);
        EXPECT_EQ(ok->height, 2u);
        EXPECT_EQ(ok->planes[0].ptr[0], 255u); // 0x00 -> white
        EXPECT_EQ(ok->planes[0].ptr[4], 0u);   // 0xFF -> black

        const std::string eps_bomb =
            "%!PS-Adobe-3.0 EPSF-3.0\n"
            "%%BeginPreview: 10000 10000 8 1\n"
            "% 00\n";
        MemByteSource src_bomb(std::span<const uint8_t>(
            reinterpret_cast<const uint8_t*>(eps_bomb.data()), eps_bomb.size()));
        auto bad = legacy->Decode(src_bomb, {});
        ASSERT_FALSE(bad.has_value());
        EXPECT_EQ(bad.error(), qv::codecs::DecodeError::BudgetExceeded);
    }

    // 3. Audit 02 #5: RAW decoder never demosaics in thumbnail mode and rejects corrupt buffer cleanly.
    {
        std::vector<uint8_t> fake_raw(64u, 0x55u);
        MemByteSource src(fake_raw);
        auto raw_dec = qv::codecs::CreateRawDecoder();
        qv::codecs::ProbeInfo info{};
        EXPECT_TRUE(raw_dec->Probe(src, ".cr2", info));
        EXPECT_EQ(info.format, qv::codecs::FormatKind::Raw);
        qv::codecs::DecodeRequest req{};
        req.is_thumbnail = true;
        auto res = raw_dec->Decode(src, req);
        EXPECT_FALSE(res.has_value());
    }
}

TEST(CodecSecurityAndLimitsTests, Icc128Int32MinAndMetadataWraparoundGuards) {
    // 1. 128-byte header-only 'acsp' ICC profile at exact buffer end must pass without OOB read.
    {
        auto t = MakeSyntheticTiff(2u, 2u, 2u, 3u, false, true, false);
        // Shrink embedded ICC tag from 132 bytes to 128 bytes at exact end of buffer.
        t.resize(t.size() - 4u);
        const size_t icc_cnt_off = 8u + 2u + 8u * 12u + 4u;
        t[icc_cnt_off] = 128u; t[icc_cnt_off + 1u] = 0u; t[icc_cnt_off + 2u] = 0u; t[icc_cnt_off + 3u] = 0u;
        MemByteSource src(t);
        auto res = qv::codecs::CreateTiffDecoder()->Decode(src, {});
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->color.icc_size, 128u);
    }

    // 2. BMP INT32_MIN height must be rejected without signed-overflow UB; valid negative height succeeds.
    {
        std::vector<uint8_t> bmp(26u, 0u);
        bmp[0] = 'B'; bmp[1] = 'M';
        bmp[14] = 40u; // BITMAPINFOHEADER
        bmp[18] = 16u; // width = 16
        bmp[25] = 0x80u; // height = INT32_MIN (0x80000000 LE)
        MemByteSource bad_src(bmp);
        const auto bad = qv::codecs::ProbeImageHeaderFast(bad_src, ".bmp");
        EXPECT_FALSE(bad.valid);
        EXPECT_EQ(bad.height, 0u);

        // Valid top-down BMP (height = -16 = 0xFFFFFFF0 LE)
        bmp[22] = 0xF0u; bmp[23] = 0xFFu; bmp[24] = 0xFFu; bmp[25] = 0xFFu;
        MemByteSource ok_src(bmp);
        const auto ok = qv::codecs::ProbeImageHeaderFast(ok_src, ".bmp");
        EXPECT_TRUE(ok.valid);
        EXPECT_EQ(ok.width, 16u);
        EXPECT_EQ(ok.height, 16u);
    }

    // 3. ICO DIB INT32_MIN height must return CorruptData without signed-overflow UB.
    {
        std::vector<uint8_t> ico;
        PushU16LE(ico, 0u); PushU16LE(ico, 1u); PushU16LE(ico, 1u); // ICONDIR: 1 entry
        ico.insert(ico.end(), {16u, 16u, 0u, 0u});
        PushU16LE(ico, 1u); PushU16LE(ico, 32u);
        PushU32LE(ico, 40u); PushU32LE(ico, 22u); // size=40, offset=22
        PushU32LE(ico, 40u);           // biSize
        PushU32LE(ico, 16u);           // biWidth
        PushU32LE(ico, 0x80000000u);   // biHeight = INT32_MIN
        PushU16LE(ico, 1u); PushU16LE(ico, 32u);
        ico.resize(22u + 40u, 0u);
        MemByteSource src(ico);
        auto res = qv::codecs::CreateIcoAniDecoder()->Decode(src, {});
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error(), qv::codecs::DecodeError::CorruptData);
    }

    // 4. ICC 'mluc' rec_sz wraparound (16u + 0xFFFFFFF0u == 0u) must be rejected.
    {
        std::vector<uint8_t> icc(132u + 12u + 36u, 0u);
        icc[36] = 'a'; icc[37] = 'c'; icc[38] = 's'; icc[39] = 'p';
        icc[131] = 1u; // 1 tag
        std::memcpy(icc.data() + 132u, "desc", 4);
        icc[139] = 144u; // tag offset = 144
        icc[143] = 36u;  // tag size = 36
        uint8_t* tag = icc.data() + 144u;
        std::memcpy(tag, "mluc", 4);
        tag[11] = 1u; // num_rec = 1
        tag[12] = 0xFFu; tag[13] = 0xFFu; tag[14] = 0xFFu; tag[15] = 0xF0u; // rec_sz wraps 16+rec_sz
        tag[23] = 8u;  // str_len = 8
        tag[27] = 28u; // str_off = 28
        tag[29] = 'T'; tag[31] = 'e'; tag[33] = 's'; tag[35] = 't';
        EXPECT_TRUE(qv::codecs::ExtractIccDescriptionUtf8(icc).empty());
    }

    // 5. ISOBMFF iloc 64-bit base_off + rel_off wraparound must be rejected.
    {
        std::vector<uint8_t> iinf;
        PushU32BE(iinf, 0u); // version/flags
        PushU16BE(iinf, 1u); // entry count
        std::vector<uint8_t> infe;
        PushU32BE(infe, 0x02000000u); // ver 2
        PushU16BE(infe, 1u);          // item_id = 1
        PushU16BE(infe, 0u);
        infe.insert(infe.end(), {'E', 'x', 'i', 'f'});
        PushU32BE(iinf, static_cast<uint32_t>(8u + infe.size()));
        iinf.insert(iinf.end(), {'i', 'n', 'f', 'e'});
        iinf.insert(iinf.end(), infe.begin(), infe.end());

        std::vector<uint8_t> iloc;
        PushU32BE(iloc, 0x01000000u); // ver 1
        iloc.push_back(0x84u);        // off_sz=8, len_sz=4
        iloc.push_back(0x80u);        // base_sz=8, idx_sz=0
        PushU16BE(iloc, 1u);          // item_cnt = 1
        PushU16BE(iloc, 1u);          // item_id = 1
        PushU16BE(iloc, 0u);          // method = 0
        PushU16BE(iloc, 0u);          // dref = 0
        PushU32BE(iloc, 0xFFFFFFFFu); PushU32BE(iloc, 0xFFFFFFF0u); // base_off
        PushU16BE(iloc, 1u);          // ext_cnt = 1
        PushU32BE(iloc, 0x00000000u); PushU32BE(iloc, 0x00000020u); // rel_off -> wraps to 0x10
        PushU32BE(iloc, 24u);         // ext_len

        std::vector<uint8_t> meta;
        PushU32BE(meta, 0u); // FullBox header
        PushU32BE(meta, static_cast<uint32_t>(8u + iinf.size()));
        meta.insert(meta.end(), {'i', 'i', 'n', 'f'});
        meta.insert(meta.end(), iinf.begin(), iinf.end());
        PushU32BE(meta, static_cast<uint32_t>(8u + iloc.size()));
        meta.insert(meta.end(), {'i', 'l', 'o', 'c'});
        meta.insert(meta.end(), iloc.begin(), iloc.end());

        std::vector<uint8_t> box;
        PushU32BE(box, static_cast<uint32_t>(8u + meta.size()));
        box.insert(box.end(), {'m', 'e', 't', 'a'});
        box.insert(box.end(), meta.begin(), meta.end());
        qv::codecs::ExifData exif{};
        EXPECT_FALSE(qv::codecs::ExtractExifFromContainer(box, qv::codecs::FormatKind::Avif, exif));
    }

    // 6. BigTIFF tag 258 (BitsPerSample) count*2 and base+2 wraparound must not misread inline/OOB.
    {
        std::vector<uint8_t> bt;
        auto push64 = [&](uint64_t v) { for (int i = 0; i < 8; ++i) bt.push_back(static_cast<uint8_t>(v >> (i * 8))); };
        auto push_ent = [&](uint16_t tag, uint16_t type, uint64_t cnt, uint64_t val) {
            PushU16LE(bt, tag); PushU16LE(bt, type); push64(cnt); push64(val);
        };
        bt.push_back('I'); bt.push_back('I'); PushU16LE(bt, 43u); PushU16LE(bt, 8u); PushU16LE(bt, 0u); push64(16u);
        push64(5u);
        push_ent(256u, 4u, 1u, 2u);
        push_ent(257u, 4u, 1u, 2u);
        push_ent(258u, 3u, 0x8000000000000001ull, 0xFFFFFFFFFFFFFFFFull);
        push_ent(259u, 3u, 1u, 1u);
        push_ent(262u, 3u, 1u, 2u);
        push64(0u);
        MemByteSource src(bt);
        auto res = qv::codecs::CreateTiffDecoder()->Decode(src, {});
        EXPECT_FALSE(res.has_value());
    }

    // 7. Giant PNG header (pixels * 4ull wraps to 0) must not bypass streaming pixel budget guard.
    {
        std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
        PushU32BE(png, 13u);
        png.insert(png.end(), {'I', 'H', 'D', 'R'});
        PushU32BE(png, 0x80000000u); // width
        PushU32BE(png, 0x80000000u); // height -> pixels * 4ull wraps to 0
        png.insert(png.end(), {8u, 6u, 0u, 0u, 0u, 0u, 0u, 0u, 0u});
        MemByteSource src(png);
        auto res = qv::codecs::ExtractFastPreview(src, ".png", {});
        EXPECT_FALSE(res.has_value());
    }

    // 8. EXIF IFD1 thumbnail offset overflow/out-of-bounds must be rejected cleanly.
    {
        std::vector<uint8_t> tiff = {'I', 'I'};
        PushU16LE(tiff, 42u); PushU32LE(tiff, 8u);
        PushU16LE(tiff, 0u);  PushU32LE(tiff, 14u); // IFD0 empty -> IFD1 at 14
        PushU16LE(tiff, 2u);
        PushU16LE(tiff, 0x0201u); PushU16LE(tiff, 4u); PushU32LE(tiff, 1u); PushU32LE(tiff, 0xFFFFFFF8u);
        PushU16LE(tiff, 0x0202u); PushU16LE(tiff, 4u); PushU32LE(tiff, 1u); PushU32LE(tiff, 16u);
        PushU32LE(tiff, 0u);
        qv::codecs::ExifData exif{};
        EXPECT_TRUE(qv::codecs::ParseExifTiffBody(tiff, exif));
        EXPECT_FALSE(exif.has_thumbnail);
    }
}

namespace {

// Minimal LSB-first bit writer for crafting sub-1 KiB JXL codestream headers.
struct BitWriter {
    std::vector<uint8_t> bytes;
    uint64_t acc = 0;
    int bits = 0;
    void Write(uint64_t val, int n) {
        acc |= (val & ((1ull << n) - 1ull)) << bits;
        bits += n;
        while (bits >= 8) {
            bytes.push_back(static_cast<uint8_t>(acc & 0xFFu));
            acc >>= 8;
            bits -= 8;
        }
    }
    void Flush() {
        if (bits > 0) {
            bytes.push_back(static_cast<uint8_t>(acc & 0xFFu));
            acc = 0;
            bits = 0;
        }
    }
};

std::vector<uint8_t> MakeJxlHeaderBomb(uint32_t dim) {
    BitWriter bw;
    bw.Write(0xFFu, 8);
    bw.Write(0x0Au, 8);
    bw.Write(0u, 1);         // div8 = 0
    bw.Write(3u, 2);         // U32 selector 3 -> 1 + u(30)
    bw.Write(dim - 1u, 30);  // ysize
    bw.Write(1u, 3);         // ratio = 1 (1:1 square -> xsize = ysize)
    bw.Write(1u, 1);         // ImageMetadata all_default = 1
    bw.Flush();
    bw.bytes.resize(32u, 0u);
    return bw.bytes;
}

std::vector<uint8_t> MakePngInterlacedBomb(uint32_t w, uint32_t h) {
    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    auto push_chunk = [&](const char tag[4], const std::vector<uint8_t>& body) {
        PushU32BE(png, static_cast<uint32_t>(body.size()));
        const size_t crc_start = png.size();
        png.insert(png.end(), tag, tag + 4);
        png.insert(png.end(), body.begin(), body.end());
        const uint32_t c = static_cast<uint32_t>(
            crc32(0u, png.data() + crc_start, static_cast<uInt>(png.size() - crc_start)));
        PushU32BE(png, c);
    };
    std::vector<uint8_t> ihdr;
    PushU32BE(ihdr, w);
    PushU32BE(ihdr, h);
    ihdr.insert(ihdr.end(), {8u, 6u, 0u, 0u, 1u}); // 8-bit RGBA, Adam7 interlaced
    push_chunk("IHDR", ihdr);
    push_chunk("IDAT", {0x78u, 0x9Cu, 0x03u, 0x00u, 0x00u, 0x00u, 0x00u, 0x01u});
    push_chunk("IEND", {});
    return png;
}

std::vector<uint8_t> MakeBmpBomb(uint32_t w, uint32_t h) {
    std::vector<uint8_t> b = {'B', 'M'};
    PushU32LE(b, 70u); PushU32LE(b, 0u); PushU32LE(b, 54u);
    PushU32LE(b, 40u); PushU32LE(b, w); PushU32LE(b, h);
    PushU16LE(b, 1u);  PushU16LE(b, 24u);
    PushU32LE(b, 0u);  PushU32LE(b, 0u);
    PushU32LE(b, 0u);  PushU32LE(b, 0u);
    PushU32LE(b, 0u);  PushU32LE(b, 0u);
    b.resize(70u, 0u);
    return b;
}

std::vector<uint8_t> MakeGifBomb(uint16_t w, uint16_t h) {
    std::vector<uint8_t> g = {'G', 'I', 'F', '8', '9', 'a'};
    PushU16LE(g, w); PushU16LE(g, h);
    g.push_back(0x80u); g.push_back(0u); g.push_back(0u);
    g.insert(g.end(), {0u, 0u, 0u, 255u, 255u, 255u}); // 2-entry GCT
    g.push_back(0x2Cu);
    PushU16LE(g, 0u); PushU16LE(g, 0u); PushU16LE(g, w); PushU16LE(g, h);
    g.push_back(0u);
    g.push_back(2u); g.push_back(0u); g.push_back(0x3Bu);
    return g;
}

std::vector<uint8_t> MakeExrBomb(uint32_t w, uint32_t h) {
    // Version 2 + tiled bit (0x200): 1 tile of (w x h) requires only an 8-byte offset table (<300B total).
    std::vector<uint8_t> e = {0x76u, 0x2Fu, 0x31u, 0x01u, 2u, 2u, 0u, 0u};
    auto push_str = [&](const char* s) {
        while (*s) e.push_back(static_cast<uint8_t>(*s++));
        e.push_back(0u);
    };
    auto push_attr = [&](const char* name, const char* type, const std::vector<uint8_t>& val) {
        push_str(name); push_str(type);
        PushU32LE(e, static_cast<uint32_t>(val.size()));
        e.insert(e.end(), val.begin(), val.end());
    };
    std::vector<uint8_t> chlist;
    for (const char* cn : {"B", "G", "R"}) {
        chlist.push_back(static_cast<uint8_t>(cn[0])); chlist.push_back(0u);
        PushU32LE(chlist, 1u); // HALF
        chlist.insert(chlist.end(), {0u, 0u, 0u, 0u});
        PushU32LE(chlist, 1u); PushU32LE(chlist, 1u);
    }
    chlist.push_back(0u);
    push_attr("channels", "chlist", chlist);
    push_attr("compression", "compression", {0u});
    std::vector<uint8_t> box;
    PushU32LE(box, 0u); PushU32LE(box, 0u); PushU32LE(box, w - 1u); PushU32LE(box, h - 1u);
    push_attr("dataWindow", "box2i", box);
    push_attr("displayWindow", "box2i", box);
    push_attr("lineOrder", "lineOrder", {0u});
    std::vector<uint8_t> f1(4u);
    const float one = 1.0f;
    std::memcpy(f1.data(), &one, 4u);
    push_attr("pixelAspectRatio", "float", f1);
    push_attr("screenWindowCenter", "v2f", std::vector<uint8_t>(8u, 0u));
    push_attr("screenWindowWidth", "float", f1);
    std::vector<uint8_t> tiles;
    PushU32LE(tiles, w); PushU32LE(tiles, h); tiles.push_back(0u);
    push_attr("tiles", "tiledesc", tiles);
    e.push_back(0u);
    // 1-entry 64-bit tile offset table pointing past metadata + 1 trailing payload byte
    const uint64_t tile_off = e.size() + 8u;
    for (int i = 0; i < 8; ++i) e.push_back(static_cast<uint8_t>((tile_off >> (i * 8)) & 0xFFu));
    e.push_back(0u);
    return e;
}

std::vector<uint8_t> MakeWebpVp8lBomb(uint32_t w, uint32_t h) {
    std::vector<uint8_t> d = {'R', 'I', 'F', 'F'};
    PushU32LE(d, 20u);
    d.insert(d.end(), {'W', 'E', 'B', 'P', 'V', 'P', '8', 'L'});
    PushU32LE(d, 8u);
    d.push_back(0x2Fu);
    const uint32_t bits = ((w - 1u) & 0x3FFFu) | (((h - 1u) & 0x3FFFu) << 14);
    PushU32LE(d, bits);
    d.insert(d.end(), {0u, 0u, 0u});
    return d;
}

class FakeHugeSource final : public qv::core::IByteSource {
public:
    explicit FakeHugeSource(uint64_t fake_size) : fake_size_(fake_size) {}
    uint64_t Size() const noexcept override { return fake_size_; }
    bool IsMapped() const noexcept override { return false; }
    std::span<const uint8_t> MappedView() const noexcept override { return {}; }
    size_t ReadAt(uint64_t, std::span<uint8_t>) noexcept override { return 0u; }
private:
    uint64_t fake_size_;
};

class CountingStubDecoder final : public qv::codecs::IDecoder {
public:
    int* decode_calls = nullptr;
    int* region_calls = nullptr;
    std::string_view Name() const noexcept override { return "StubJxl"; }
    bool Probe(qv::core::IByteSource&, std::string_view, qv::codecs::ProbeInfo&) override { return true; }
    std::expected<qv::core::PixelFrame, qv::codecs::DecodeError> Decode(
        qv::core::IByteSource&, const qv::codecs::DecodeRequest&) override {
        if (decode_calls) ++(*decode_calls);
        return qv::core::AllocateBgra8Frame(4u, 4u);
    }
    std::expected<qv::core::PixelFrame, qv::codecs::DecodeError> DecodeRegion(
        qv::core::IByteSource&, const qv::codecs::RegionRequest& req) override {
        if (region_calls) ++(*region_calls);
        return qv::core::AllocateBgra8Frame(req.dst_width, req.dst_height);
    }
};

} // namespace

TEST(CodecSecurityAndLimitsTests, SharedBudgetHelpersAndGainMapOverflow) {
    using namespace qv::codecs::internal;

    qv::codecs::DecodeRequest std_req{};
    EXPECT_FALSE(ExceedsFrameBudget(4096u, 4096u, 4u, std_req)); // 64 MiB <= 512 MiB
    EXPECT_TRUE(ExceedsFrameBudget(16384u, 16384u, 4u, std_req)); // 1 GiB > 512 MiB
    EXPECT_TRUE(ExceedsFrameBudget(0x40000001u, 1u, 4u, std_req)); // 32-bit stride overflow

    qv::codecs::DecodeRequest thumb_req{};
    thumb_req.is_thumbnail = true;
    EXPECT_FALSE(ExceedsFrameBudget(4096u, 4096u, 4u, thumb_req)); // 64 MiB <= 256 MiB
    EXPECT_TRUE(ExceedsFrameBudget(32769u, 1u, 4u, thumb_req));    // > 32768 edge
    EXPECT_TRUE(ExceedsFrameBudget(10000u, 10000u, 4u, thumb_req)); // 400 MiB > 256 MiB

    bool guard_allow = true;
    qv::codecs::DecodeRequest giant_req{};
    giant_req.allow_giant_master = true;
    giant_req.memory_guard_fn = [](void* ctx) -> bool { return *static_cast<bool*>(ctx); };
    giant_req.memory_guard_ctx = &guard_allow;
    EXPECT_FALSE(ExceedsFrameBudget(21057u, 17915u, 4u, giant_req)); // 1.51 GiB <= 4 GiB
    EXPECT_TRUE(ExceedsFrameBudget(65536u, 65536u, 4u, giant_req));  // 16 GiB > 4 GiB
    guard_allow = false;
    EXPECT_TRUE(ExceedsFrameBudget(21057u, 17915u, 4u, giant_req));  // RAM guard tripped

    // Region budget checks
    EXPECT_FALSE(ExceedsRegionBudget(21057u, 17915u, 512u, 512u, kMaxJxlAxis));
    EXPECT_TRUE(ExceedsRegionBudget(kMaxJxlAxis + 1u, 1024u, 512u, 512u, kMaxJxlAxis));
    EXPECT_TRUE(ExceedsRegionBudget(4096u, 4096u, 16384u, 16384u, kMaxJxlAxis));

    // GainMap 32-bit stride overflow and 64 MiB cap
    EXPECT_FALSE(ExceedsGainMapBudget(2048u, 2048u, 4u)); // 16 MiB
    EXPECT_TRUE(ExceedsGainMapBudget(0x40000001u, 1u, 4u)); // 32-bit stride wraps to 4
    EXPECT_TRUE(ExceedsGainMapBudget(4097u, 4096u, 4u));    // > 64 MiB
    EXPECT_TRUE(ExceedsGainMapBudget(0u, 100u, 1u));

    // RAR5 window cap
    EXPECT_TRUE(ValidateRarWindowSize(qv::codecs::kMaxRarWinSizeBytes));
    EXPECT_FALSE(ValidateRarWindowSize(qv::codecs::kMaxRarWinSizeBytes + 1ull));
    EXPECT_FALSE(ValidateRarWindowSize(1024ull * 1024ull * 1024ull));
}

TEST(CodecSecurityAndLimitsTests, CraftedBombHeadersRejectedBeforeAllocation) {
    qv::codecs::DecodeRequest req{};

    // 1. Wuffs: BMP, GIF, and interlaced PNG bombs
    {
        auto wuffs = qv::codecs::CreateWuffsDecoder();
        auto bmp = MakeBmpBomb(65536u, 65536u);
        MemByteSource s_bmp(bmp);
        auto r_bmp = wuffs->Decode(s_bmp, req);
        ASSERT_FALSE(r_bmp.has_value());
        EXPECT_EQ(r_bmp.error(), qv::codecs::DecodeError::BudgetExceeded);

        auto gif = MakeGifBomb(65535u, 65535u);
        MemByteSource s_gif(gif);
        auto r_gif = wuffs->Decode(s_gif, req);
        ASSERT_FALSE(r_gif.has_value());
        EXPECT_EQ(r_gif.error(), qv::codecs::DecodeError::BudgetExceeded);

        auto png = MakePngInterlacedBomb(65536u, 65536u);
        MemByteSource s_png(png);
        auto r_png = wuffs->Decode(s_png, req);
        ASSERT_FALSE(r_png.has_value());
        EXPECT_EQ(r_png.error(), qv::codecs::DecodeError::BudgetExceeded);

        qv::codecs::DecodeRequest thumb_req{};
        thumb_req.is_thumbnail = true;
        auto r_png_t = wuffs->Decode(s_png, thumb_req);
        ASSERT_FALSE(r_png_t.has_value());
        EXPECT_EQ(r_png_t.error(), qv::codecs::DecodeError::BudgetExceeded);
    }

    // 2. EXR and Radiance HDR bombs (non-thumbnail and thumbnail)
    {
        auto exr_hdr = qv::codecs::CreateExrHdrDecoder();
        auto exr = MakeExrBomb(65536u, 65536u);
        MemByteSource s_exr(exr);
        auto r_exr = exr_hdr->Decode(s_exr, req);
        ASSERT_FALSE(r_exr.has_value());
        EXPECT_EQ(r_exr.error(), qv::codecs::DecodeError::BudgetExceeded);

        const std::string hdr_str = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 65536 +X 65536\n";
        std::vector<uint8_t> hdr(hdr_str.begin(), hdr_str.end());
        MemByteSource s_hdr(hdr);
        auto r_hdr = exr_hdr->Decode(s_hdr, req);
        ASSERT_FALSE(r_hdr.has_value());
        EXPECT_EQ(r_hdr.error(), qv::codecs::DecodeError::BudgetExceeded);
    }

    // 3. TGA, QOI, PNM, WBMP, PCX bombs
    {
        auto leg = qv::codecs::CreateStbEpsTgaDecoder();

        std::vector<uint8_t> tga(18u, 0u);
        tga[2] = 2u; tga[12] = 0xFFu; tga[13] = 0xFFu; tga[14] = 0xFFu; tga[15] = 0xFFu; tga[16] = 24u;
        MemByteSource s_tga(tga);
        auto r_tga = leg->Decode(s_tga, req);
        ASSERT_FALSE(r_tga.has_value());
        EXPECT_EQ(r_tga.error(), qv::codecs::DecodeError::BudgetExceeded);

        std::vector<uint8_t> qoi = {'q', 'o', 'i', 'f'};
        PushU32BE(qoi, 65536u); PushU32BE(qoi, 65536u);
        qoi.insert(qoi.end(), {4u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 1u});
        MemByteSource s_qoi(qoi);
        auto r_qoi = leg->Decode(s_qoi, req);
        ASSERT_FALSE(r_qoi.has_value());
        EXPECT_EQ(r_qoi.error(), qv::codecs::DecodeError::BudgetExceeded);

        const std::string pnm_str = "P6\n65536 65536\n255\n";
        std::vector<uint8_t> pnm(pnm_str.begin(), pnm_str.end());
        MemByteSource s_pnm(pnm);
        auto r_pnm = leg->Decode(s_pnm, req);
        ASSERT_FALSE(r_pnm.has_value());
        EXPECT_EQ(r_pnm.error(), qv::codecs::DecodeError::BudgetExceeded);

        std::vector<uint8_t> wbmp = {0x00u, 0x00u, 0x84u, 0x80u, 0x00u, 0x84u, 0x80u, 0x00u, 0x00u};
        MemByteSource s_wbmp(wbmp);
        auto r_wbmp = leg->Decode(s_wbmp, req);
        ASSERT_FALSE(r_wbmp.has_value());
        EXPECT_EQ(r_wbmp.error(), qv::codecs::DecodeError::BudgetExceeded);

        std::vector<uint8_t> pcx(128u, 0u);
        pcx[0] = 0x0Au; pcx[1] = 5u; pcx[2] = 1u; pcx[3] = 8u;
        pcx[8] = 0xFFu; pcx[9] = 0x7Fu;   // xmax = 32767 -> w = 32768
        pcx[10] = 0xFFu; pcx[11] = 0x7Fu; // ymax = 32767 -> h = 32768 (4 GiB)
        pcx[65] = 3u;
        pcx[66] = 0x00u; pcx[67] = 0x80u; // bytes_per_line = 32768
        MemByteSource s_pcx(pcx);
        auto r_pcx = leg->Decode(s_pcx, req);
        ASSERT_FALSE(r_pcx.has_value());
        EXPECT_EQ(r_pcx.error(), qv::codecs::DecodeError::BudgetExceeded);
    }

    // 4. WebP bomb (16384x16384 = 1 GiB > 512 MiB) & DecodeRegion oversized dst
    {
        auto webp = qv::codecs::CreateWebPDecoder();
        auto wb = MakeWebpVp8lBomb(16384u, 16384u);
        MemByteSource s_wb(wb);
        auto r_wb = webp->Decode(s_wb, req);
        ASSERT_FALSE(r_wb.has_value());
        EXPECT_EQ(r_wb.error(), qv::codecs::DecodeError::BudgetExceeded);

        qv::codecs::RegionRequest rreq{};
        rreq.dst_width = 16384u;
        rreq.dst_height = 16384u;
        auto r_reg = webp->DecodeRegion(s_wb, rreq);
        ASSERT_FALSE(r_reg.has_value());
        EXPECT_EQ(r_reg.error(), qv::codecs::DecodeError::BudgetExceeded);
    }

    // 5. AVIF and animated loaders: >512 MiB source rejected with BudgetExceeded before resize
    {
        FakeHugeSource huge(qv::codecs::internal::kMaxInMemorySourceBytes + 1024ull);
        auto avif = qv::codecs::CreateAvifDecoder();
        auto r_avif = avif->Decode(huge, req);
        ASSERT_FALSE(r_avif.has_value());
        EXPECT_EQ(r_avif.error(), qv::codecs::DecodeError::BudgetExceeded);

        auto a_avif = qv::codecs::CreateAvifAnimationDecoder(huge);
        ASSERT_FALSE(a_avif.has_value());
        EXPECT_EQ(a_avif.error(), qv::codecs::DecodeError::BudgetExceeded);

        auto a_jxl = qv::codecs::CreateJxlAnimationDecoder(huge);
        ASSERT_FALSE(a_jxl.has_value());
        EXPECT_EQ(a_jxl.error(), qv::codecs::DecodeError::BudgetExceeded);

        auto a_webp = qv::codecs::CreateWebPAnimationDecoder(huge);
        ASSERT_FALSE(a_webp.has_value());
        EXPECT_EQ(a_webp.error(), qv::codecs::DecodeError::BudgetExceeded);
    }
}

TEST(CodecSecurityAndLimitsTests, GuardedJxlDecoderBlocksBombsAndAllowsValidRegion) {
    int decode_calls = 0;
    int region_calls = 0;
    auto stub = std::make_unique<CountingStubDecoder>();
    stub->decode_calls = &decode_calls;
    stub->region_calls = &region_calls;
    auto guarded = qv::codecs::CreateGuardedJxlDecoder(std::move(stub));

    // 1. 262144x262144 JXL bomb rejected in full-res and preview modes without delegating.
    auto jxl_256k = MakeJxlHeaderBomb(262144u);
    MemByteSource s_256k(jxl_256k, /*mapped=*/false);
    auto r_full = guarded->Decode(s_256k, qv::codecs::DecodeRequest{});
    ASSERT_FALSE(r_full.has_value());
    EXPECT_EQ(r_full.error(), qv::codecs::DecodeError::BudgetExceeded);

    qv::codecs::DecodeRequest thumb_req{};
    thumb_req.is_thumbnail = true;
    auto r_thumb = guarded->Decode(s_256k, thumb_req);
    ASSERT_FALSE(r_thumb.has_value());
    EXPECT_EQ(r_thumb.error(), qv::codecs::DecodeError::BudgetExceeded);
    EXPECT_EQ(decode_calls, 0);

    // 2. DecodeRegion rejects out-of-range source axis (> 262144) and oversized dst buffer.
    auto jxl_oob = MakeJxlHeaderBomb(262145u);
    MemByteSource s_oob(jxl_oob, /*mapped=*/false);
    qv::codecs::RegionRequest valid_rreq{};
    valid_rreq.dst_width = 256u;
    valid_rreq.dst_height = 256u;
    auto r_oob = guarded->DecodeRegion(s_oob, valid_rreq);
    ASSERT_FALSE(r_oob.has_value());
    EXPECT_EQ(r_oob.error(), qv::codecs::DecodeError::BudgetExceeded);

    auto jxl_ok = MakeJxlHeaderBomb(4096u);
    MemByteSource s_ok(jxl_ok, /*mapped=*/false);
    qv::codecs::RegionRequest big_dst{};
    big_dst.dst_width = 16384u;
    big_dst.dst_height = 16384u;
    auto r_big = guarded->DecodeRegion(s_ok, big_dst);
    ASSERT_FALSE(r_big.has_value());
    EXPECT_EQ(r_big.error(), qv::codecs::DecodeError::BudgetExceeded);
    EXPECT_EQ(region_calls, 0);

    // 3. Valid JXL region crop delegates cleanly to inner decoder.
    auto r_good = guarded->DecodeRegion(s_ok, valid_rreq);
    ASSERT_TRUE(r_good.has_value());
    EXPECT_EQ(r_good->width, 256u);
    EXPECT_EQ(r_good->height, 256u);
    EXPECT_EQ(region_calls, 1);
}

namespace {

class CountingByteSource final : public qv::core::IByteSource {
public:
    CountingByteSource(std::span<const uint8_t> data, bool mapped)
        : data_(data), mapped_(mapped) {}
    uint64_t Size() const noexcept override { return data_.size(); }
    bool IsMapped() const noexcept override { return mapped_; }
    std::span<const uint8_t> MappedView() const noexcept override {
        return mapped_ ? data_ : std::span<const uint8_t>{};
    }
    size_t ReadAt(uint64_t off, std::span<uint8_t> dst) noexcept override {
        read_at_calls.fetch_add(1u, std::memory_order_relaxed);
        if (off >= data_.size()) return 0u;
        const size_t n = std::min<size_t>(dst.size(), static_cast<size_t>(data_.size() - off));
        std::memcpy(dst.data(), data_.data() + off, n);
        return n;
    }
    std::atomic<uint32_t> read_at_calls{0u};

private:
    std::span<const uint8_t> data_;
    bool mapped_ = false;
};

void PatchBe32(std::vector<uint8_t>& v, size_t off, uint32_t x) {
    v[off] = static_cast<uint8_t>((x >> 24u) & 0xFFu);
    v[off + 1u] = static_cast<uint8_t>((x >> 16u) & 0xFFu);
    v[off + 2u] = static_cast<uint8_t>((x >> 8u) & 0xFFu);
    v[off + 3u] = static_cast<uint8_t>(x & 0xFFu);
}

void PatchLe32(std::vector<uint8_t>& v, size_t off, uint32_t x) {
    v[off] = static_cast<uint8_t>(x & 0xFFu);
    v[off + 1u] = static_cast<uint8_t>((x >> 8u) & 0xFFu);
    v[off + 2u] = static_cast<uint8_t>((x >> 16u) & 0xFFu);
    v[off + 3u] = static_cast<uint8_t>((x >> 24u) & 0xFFu);
}

std::vector<uint8_t> BuildDeepTiffExifPayload(size_t pad_before_ifd0) {
    std::vector<uint8_t> t;
    t.push_back('I'); t.push_back('I');
    PushU16LE(t, 42u);
    const size_t ifd0_ptr_pos = t.size();
    PushU32LE(t, 8u);
    if (pad_before_ifd0 > 0u) {
        t.resize(t.size() + pad_before_ifd0, 0xAAu);
    }
    PatchLe32(t, ifd0_ptr_pos, static_cast<uint32_t>(t.size()));

    auto add_entry = [&](uint16_t tag, uint16_t type, uint32_t count, uint32_t val_or_off) -> size_t {
        PushU16LE(t, tag); PushU16LE(t, type); PushU32LE(t, count);
        const size_t pos = t.size();
        PushU32LE(t, val_or_off);
        return pos;
    };
    auto append_str = [&](const char* s, size_t patch_pos) {
        PatchLe32(t, patch_pos, static_cast<uint32_t>(t.size()));
        t.insert(t.end(), s, s + std::strlen(s) + 1u);
    };

    PushU16LE(t, 4u);
    const size_t off_make = add_entry(0x010Fu, 2u, 5u, 0u);
    const size_t off_model = add_entry(0x0110u, 2u, 9u, 0u);
    const size_t off_exif = add_entry(0x8769u, 4u, 1u, 0u);
    const size_t off_gps = add_entry(0x8825u, 4u, 1u, 0u);
    PushU32LE(t, 0u);

    append_str("Sony", off_make);
    append_str("ILCE-7M4", off_model);

    PatchLe32(t, off_exif, static_cast<uint32_t>(t.size()));
    PushU16LE(t, 2u);
    const size_t off_exp = add_entry(0x829Au, 5u, 1u, 0u);
    const size_t off_lens = add_entry(0xA434u, 2u, 16u, 0u);
    PushU32LE(t, 0u);
    PatchLe32(t, off_exp, static_cast<uint32_t>(t.size()));
    PushU32LE(t, 1u); PushU32LE(t, 125u);
    append_str("FE 50mm F1.4 GM", off_lens);

    PatchLe32(t, off_gps, static_cast<uint32_t>(t.size()));
    PushU16LE(t, 6u);
    (void)add_entry(0x0001u, 2u, 2u, static_cast<uint32_t>('N'));
    const size_t off_lat = add_entry(0x0002u, 5u, 3u, 0u);
    (void)add_entry(0x0003u, 2u, 2u, static_cast<uint32_t>('E'));
    const size_t off_lon = add_entry(0x0004u, 5u, 3u, 0u);
    (void)add_entry(0x0005u, 1u, 1u, 0u);
    const size_t off_alt = add_entry(0x0006u, 5u, 1u, 0u);
    PushU32LE(t, 0u);

    PatchLe32(t, off_lat, static_cast<uint32_t>(t.size()));
    PushU32LE(t, 35u); PushU32LE(t, 1u); PushU32LE(t, 40u); PushU32LE(t, 1u); PushU32LE(t, 5232u); PushU32LE(t, 100u);
    PatchLe32(t, off_lon, static_cast<uint32_t>(t.size()));
    PushU32LE(t, 139u); PushU32LE(t, 1u); PushU32LE(t, 46u); PushU32LE(t, 1u); PushU32LE(t, 156u); PushU32LE(t, 100u);
    PatchLe32(t, off_alt, static_cast<uint32_t>(t.size()));
    PushU32LE(t, 420u); PushU32LE(t, 10u);
    return t;
}

std::vector<uint8_t> BuildPngWithExifAfterIdat(const std::vector<uint8_t>& tiff, size_t idat_bytes) {
    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    auto add_chunk = [&](const char tag[4], std::span<const uint8_t> data) {
        PushU32BE(png, static_cast<uint32_t>(data.size()));
        png.insert(png.end(), tag, tag + 4);
        png.insert(png.end(), data.begin(), data.end());
        PushU32BE(png, 0u);
    };
    std::vector<uint8_t> ihdr;
    PushU32BE(ihdr, 640u); PushU32BE(ihdr, 480u);
    ihdr.insert(ihdr.end(), {8u, 6u, 0u, 0u, 0u});
    add_chunk("IHDR", ihdr);
    std::vector<uint8_t> idat(idat_bytes, 0x55u);
    add_chunk("IDAT", idat);
    add_chunk("eXIf", tiff);
    add_chunk("IEND", {});
    return png;
}

class MockMetadataWindow final : public qv::pal::IWindow {
public:
    void* NativeHandle() const noexcept override { return nullptr; }
    void ShowAndPresentInitial(bool) noexcept override {}
    bool IsVisible() const noexcept override { return true; }
    void Invalidate() noexcept override {}
    void SetTitle(std::string_view) override {}
    void SetWindowRectPx(int32_t, int32_t, int32_t, int32_t, bool) noexcept override {}
    void GetWindowRectPx(int32_t out[4]) const noexcept override { out[0] = out[1] = out[2] = out[3] = 0; }
    void GetNormalRestoreRectPx(int32_t out[4]) const noexcept override { out[0] = out[1] = out[2] = out[3] = 0; }
    void GetClientSizePx(uint32_t& w, uint32_t& h) const noexcept override { w = 800u; h = 600u; }
    void GetMonitorWorkAreaPx(int32_t out[4]) const noexcept override { out[0] = out[1] = 0; out[2] = 1920; out[3] = 1080; }
    float DpiScale() const noexcept override { return 1.0f; }
    void SetAlwaysOnTop(bool) noexcept override {}
    bool IsAlwaysOnTop() const noexcept override { return false; }
    void SetFullscreen(bool) noexcept override {}
    bool IsFullscreen() const noexcept override { return false; }
    bool IsMinimized() const noexcept override { return false; }
    bool IsMaximized() const noexcept override { return false; }
    void ApplyPostFrame0Hydration(bool) noexcept override {}
    bool SetBackdropStyle(qv::pal::BackdropStyle) noexcept override { return false; }
    qv::pal::BackdropStyle GetBackdropStyle() const noexcept override { return qv::pal::BackdropStyle::Opaque; }
    void ApplyThemeChrome(bool, uint32_t) noexcept override {}
    void PostWindowAppMsg(uint32_t msg_offset, uint64_t wparam, int64_t) noexcept override {
        last_msg.store(msg_offset, std::memory_order_release);
        last_wparam.store(wparam, std::memory_order_release);
        post_count.fetch_add(1u, std::memory_order_release);
    }
    void SetTimerMs(uint32_t, uint32_t) noexcept override {}
    void KillTimerId(uint32_t) noexcept override {}
    void Close() noexcept override {}

    std::atomic<uint32_t> last_msg{0u};
    std::atomic<uint64_t> last_wparam{0u};
    std::atomic<uint32_t> post_count{0u};
};

class DummyMetadataGlyphRasterizer final : public qv::rhi::IGlyphRasterizer {
public:
    bool RasterizeTextLayout(std::string_view, float, float, float, std::string_view, bool,
                             void (*)(void*, uint64_t, uint32_t, float, float, const qv::rhi::GlyphBitmapOut&),
                             void*) override { return false; }
};

class DummyMetadataFallbackRasterizer final : public qv::pal::IFallbackRasterizer {
public:
    bool RasterizePdfPageFallback(qv::core::IByteSource&, uint32_t, uint32_t, qv::core::PixelFrame&, uint32_t* = nullptr) override { return false; }
    bool RasterizePdfPageRoiFallback(qv::core::IByteSource&, uint32_t, const float[4], uint32_t, uint32_t, qv::core::PixelFrame&) override { return false; }
    bool RasterizeMetafileFallback(qv::core::IByteSource&, uint32_t, qv::core::PixelFrame&) override { return false; }
    bool RasterizeWicFallback(qv::core::IByteSource&, uint32_t, qv::core::PixelFrame&, const bool*) override { return false; }
};

class MockMetadataPlatform final : public qv::pal::IPlatform {
public:
    explicit MockMetadataPlatform(std::vector<uint8_t> payload) : payload_(std::move(payload)) {}
    bool IsPackagedMsix() const noexcept override { return false; }
    bool IsPortableMode() const noexcept override { return true; }
    std::string ExeDirUtf8() const override { return "."; }
    std::string ConfigPathUtf8() const override { return "config.json"; }
    std::unique_ptr<qv::core::IByteSource> OpenByteSource(std::string_view, bool) override {
        open_calls.fetch_add(1u, std::memory_order_relaxed);
        return std::make_unique<CountingByteSource>(payload_, false);
    }
    bool IsCloudPlaceholder(std::string_view) const noexcept override { return is_cloud; }
    qv::rhi::IGlyphRasterizer& GlyphRasterizer() noexcept override { return glyph_rast_; }
    qv::pal::IFallbackRasterizer& FallbackRasterizer() noexcept override { return fallback_rast_; }
    void UpdateImeAnchor(void*, const qv::pal::ImeAnchor&) noexcept override {}

    std::vector<uint8_t> payload_;
    bool is_cloud = false;
    std::atomic<uint32_t> open_calls{0u};
    DummyMetadataGlyphRasterizer glyph_rast_{};
    DummyMetadataFallbackRasterizer fallback_rast_{};
};

} // namespace

TEST(CodecSecurityAndLimitsTests, SeekableByteReaderZeroCopyBudgetAndCancellation) {
    std::vector<uint8_t> buf(16384u);
    for (size_t i = 0; i < buf.size(); ++i) buf[i] = static_cast<uint8_t>(i & 0xFFu);

    // 1. Mapped fast path: zero ReadAt syscalls.
    {
        CountingByteSource src(buf, /*mapped=*/true);
        qv::core::SeekableByteReader r(src);
        uint32_t v = 0;
        ASSERT_TRUE(r.Seek(8192u));
        ASSERT_TRUE(r.ReadU32BE(v));
        EXPECT_EQ(r.ReadOpCount(), 0u);
        EXPECT_EQ(r.BytesReadTotal(), 0u);
        EXPECT_EQ(src.read_at_calls.load(), 0u);
    }

    // 2. Unmapped 4 KiB window coalescing.
    {
        CountingByteSource src(buf, /*mapped=*/false);
        qv::core::SeekableByteReader r(src);
        uint16_t a = 0, b = 0;
        uint32_t c = 0;
        ASSERT_TRUE(r.ReadU16LE(a));
        ASSERT_TRUE(r.ReadU16BE(b));
        ASSERT_TRUE(r.ReadU32LE(c));
        EXPECT_EQ(r.ReadOpCount(), 1u);
        EXPECT_EQ(src.read_at_calls.load(), 1u);
    }

    // 3. Cancellation flag honored immediately.
    {
        CountingByteSource src(buf, /*mapped=*/false);
        bool cancel = true;
        qv::core::SeekableByteReader r(src, qv::core::ByteReadBudget{&cancel, 65536u, 16u});
        uint8_t tmp[4]{};
        EXPECT_FALSE(r.ReadExact(tmp));
        EXPECT_EQ(r.LastStatus(), qv::core::ByteReadStatus::Cancelled);
        EXPECT_EQ(src.read_at_calls.load(), 0u);
    }

    // 4. max_total_bytes and max_read_ops caps enforced.
    {
        CountingByteSource src(buf, /*mapped=*/false);
        qv::core::SeekableByteReader r(src, qv::core::ByteReadBudget{nullptr, 4096u, 16u});
        uint8_t tmp[4]{};
        ASSERT_TRUE(r.ReadExactAt(0u, tmp));
        EXPECT_FALSE(r.ReadExactAt(8192u, tmp));
        EXPECT_EQ(r.LastStatus(), qv::core::ByteReadStatus::BudgetExceeded);
    }
    {
        CountingByteSource src(buf, /*mapped=*/false);
        qv::core::SeekableByteReader r(src, qv::core::ByteReadBudget{nullptr, 65536u, 1u});
        uint8_t tmp[4]{};
        ASSERT_TRUE(r.ReadExactAt(0u, tmp));
        EXPECT_FALSE(r.ReadExactAt(8192u, tmp));
        EXPECT_EQ(r.LastStatus(), qv::core::ByteReadStatus::BudgetExceeded);
    }
}

TEST(CodecSecurityAndLimitsTests, Post64KibExifAndGpsExtractionAcrossContainers) {
    const auto tiff = BuildDeepTiffExifPayload(0u);
    auto verify_exif = [](const qv::codecs::ExifData& ex) {
        ASSERT_TRUE(ex.valid);
        EXPECT_EQ(ex.make, "Sony");
        EXPECT_EQ(ex.model, "ILCE-7M4");
        EXPECT_EQ(ex.lens_model, "FE 50mm F1.4 GM");
        EXPECT_NEAR(ex.exposure_time, 1.0 / 125.0, 1e-6);
        ASSERT_TRUE(ex.has_gps);
        EXPECT_NEAR(ex.gps_latitude, 35.6812, 1e-4);
        EXPECT_NEAR(ex.gps_longitude, 139.7671, 1e-4);
        ASSERT_TRUE(ex.has_gps_altitude);
        EXPECT_NEAR(ex.gps_altitude, 42.0, 1e-4);
    };

    // 1. PNG: eXIf after 256 KiB IDAT
    {
        const auto png = BuildPngWithExifAfterIdat(tiff, 256u * 1024u);
        CountingByteSource src(png, /*mapped=*/false);
        qv::codecs::MetadataProbeStatus st = qv::codecs::MetadataProbeStatus::Unsupported;
        const auto meta = qv::codecs::ProbeImageMetadata(src, qv::codecs::FormatKind::Unknown, {}, &st);
        EXPECT_EQ(st, qv::codecs::MetadataProbeStatus::Ok);
        EXPECT_EQ(meta.format, qv::codecs::FormatKind::Png);
        EXPECT_EQ(meta.width, 640u);
        EXPECT_EQ(meta.height, 480u);
        verify_exif(meta.exif);
        EXPECT_FALSE(meta.gps_formatted_utf8.empty());
        EXPECT_LE(src.read_at_calls.load(), 8u);
    }

    // 2. WebP: EXIF after 256 KiB "VP8 " chunk
    {
        std::vector<uint8_t> webp;
        webp.insert(webp.end(), {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'E', 'B', 'P'});
        webp.insert(webp.end(), {'V', 'P', '8', ' '});
        PushU32LE(webp, 256u * 1024u);
        webp.resize(webp.size() + 256u * 1024u, 0x33u);
        webp.insert(webp.end(), {'E', 'X', 'I', 'F'});
        PushU32LE(webp, static_cast<uint32_t>(tiff.size()));
        webp.insert(webp.end(), tiff.begin(), tiff.end());
        if (tiff.size() & 1u) webp.push_back(0u);
        PatchLe32(webp, 4u, static_cast<uint32_t>(webp.size() - 8u));

        CountingByteSource src(webp, /*mapped=*/false);
        qv::codecs::ExifData ex{};
        ASSERT_TRUE(qv::codecs::ExtractExifFromContainer(src, qv::codecs::FormatKind::Unknown, ex));
        verify_exif(ex);
    }

    // 3. ISOBMFF/HEIF: iloc extent past 256 KiB mdat
    {
        std::vector<uint8_t> heif;
        PushU32BE(heif, 16u);
        heif.insert(heif.end(), {'f', 't', 'y', 'p', 'h', 'e', 'i', 'c', 0, 0, 0, 0});

        std::vector<uint8_t> infe;
        PushU32BE(infe, 20u);
        infe.insert(infe.end(), {'i', 'n', 'f', 'e', 2u, 0u, 0u, 0u});
        PushU16BE(infe, 7u); PushU16BE(infe, 0u);
        infe.insert(infe.end(), {'E', 'x', 'i', 'f'});

        std::vector<uint8_t> iinf;
        PushU32BE(iinf, static_cast<uint32_t>(14u + infe.size()));
        iinf.insert(iinf.end(), {'i', 'i', 'n', 'f', 0u, 0u, 0u, 0u});
        PushU16BE(iinf, 1u);
        iinf.insert(iinf.end(), infe.begin(), infe.end());

        std::vector<uint8_t> iloc;
        PushU32BE(iloc, 32u);
        iloc.insert(iloc.end(), {'i', 'l', 'o', 'c', 1u, 0u, 0u, 0u, 0x44u, 0x00u});
        PushU16BE(iloc, 1u); PushU16BE(iloc, 7u); PushU16BE(iloc, 0u); PushU16BE(iloc, 0u); PushU16BE(iloc, 1u);
        const size_t iloc_off_patch = iloc.size();
        PushU32BE(iloc, 0u);
        PushU32BE(iloc, static_cast<uint32_t>(4u + tiff.size()));

        PushU32BE(heif, static_cast<uint32_t>(12u + iinf.size() + iloc.size()));
        heif.insert(heif.end(), {'m', 'e', 't', 'a', 0u, 0u, 0u, 0u});
        heif.insert(heif.end(), iinf.begin(), iinf.end());
        const size_t iloc_global_off = heif.size();
        heif.insert(heif.end(), iloc.begin(), iloc.end());

        const size_t mdat_pad = 256u * 1024u;
        PushU32BE(heif, static_cast<uint32_t>(8u + mdat_pad + 4u + tiff.size()));
        heif.insert(heif.end(), {'m', 'd', 'a', 't'});
        heif.resize(heif.size() + mdat_pad, 0x77u);
        const uint32_t exif_off = static_cast<uint32_t>(heif.size());
        PushU32BE(heif, 0u);
        heif.insert(heif.end(), tiff.begin(), tiff.end());
        PatchBe32(heif, iloc_global_off + iloc_off_patch, exif_off);

        CountingByteSource src(heif, /*mapped=*/false);
        qv::codecs::ExifData ex{};
        ASSERT_TRUE(qv::codecs::ExtractExifFromContainer(src, qv::codecs::FormatKind::Unknown, ex));
        verify_exif(ex);
    }

    // 4. JPEG: APP1 Exif after 128 KiB XMP (two 64 KiB APP1 segments)
    {
        std::vector<uint8_t> jpg = {0xFFu, 0xD8u};
        for (int i = 0; i < 2; ++i) {
            jpg.push_back(0xFFu); jpg.push_back(0xE1u);
            PushU16BE(jpg, 65002u);
            jpg.insert(jpg.end(), {'h', 't', 't', 'p', ':', '/', '/'});
            jpg.resize(jpg.size() + (65000u - 7u), 0x20u);
        }
        jpg.push_back(0xFFu); jpg.push_back(0xE1u);
        PushU16BE(jpg, static_cast<uint16_t>(2u + 6u + tiff.size()));
        jpg.insert(jpg.end(), {'E', 'x', 'i', 'f', 0u, 0u});
        jpg.insert(jpg.end(), tiff.begin(), tiff.end());
        jpg.push_back(0xFFu); jpg.push_back(0xD9u);

        CountingByteSource src(jpg, /*mapped=*/false);
        qv::codecs::ExifData ex{};
        ASSERT_TRUE(qv::codecs::ExtractExifFromContainer(src, qv::codecs::FormatKind::Jpeg, ex));
        verify_exif(ex);
    }

    // 5. TIFF: IFD0 and GPS SubIFD past 128 KiB
    {
        const auto deep_tiff = BuildDeepTiffExifPayload(128u * 1024u);
        CountingByteSource src(deep_tiff, /*mapped=*/false);
        qv::codecs::ExifData ex{};
        ASSERT_TRUE(qv::codecs::ExtractExifFromContainer(src, qv::codecs::FormatKind::Tiff, ex));
        verify_exif(ex);
    }
}

TEST(CodecSecurityAndLimitsTests, AsyncL2MetadataBridgeZeroUiIoCompactSkipCloudAndCancel) {
    const auto tiff = BuildDeepTiffExifPayload(0u);
    const auto png = BuildPngWithExifAfterIdat(tiff, 256u * 1024u);

    MockMetadataPlatform platform(png);
    MockMetadataWindow window;
    auto scheduler = qv::core::CreateJobScheduler(2u);
    qv::app::ViewerMetadataBridge bridge;

    // 1. Compact mode triggers zero OpenByteSource calls and stays Idle.
    bridge.EnsureRequestedWithServices(&platform, scheduler.get(), &window,
                                       "photo.png", "PNG", qv::core::PixelFormat::BGRA8,
                                       qv::core::ColorMeta{}, false, /*is_full_mode=*/false, false);
    scheduler->WaitAllIdle();
    EXPECT_EQ(platform.open_calls.load(), 0u);
    EXPECT_EQ(bridge.State(), qv::ui::MetadataLoadState::Idle);

    // 2. Cloud placeholder skips disk I/O and reports SkippedCloud.
    bridge.OnImageChanged("cloud.png", "PNG");
    bridge.EnsureRequestedWithServices(&platform, scheduler.get(), &window,
                                       "cloud.png", "PNG", qv::core::PixelFormat::BGRA8,
                                       qv::core::ColorMeta{}, false, /*is_full_mode=*/true, true);
    scheduler->WaitAllIdle();
    EXPECT_EQ(platform.open_calls.load(), 0u);
    EXPECT_EQ(bridge.State(), qv::ui::MetadataLoadState::SkippedCloud);

    // 3. Full mode transitions to Pending (with loading row in InfoPanel), probes on ThumbnailAndIo,
    //    posts kMsgMetadataReady (8u), and populates EXIF + GPS upon OnMetadataReadyMessage.
    bridge.OnImageChanged("deep_256k.png", "PNG");
    bridge.EnsureRequestedWithServices(&platform, scheduler.get(), &window,
                                       "deep_256k.png", "PNG", qv::core::PixelFormat::BGRA8,
                                       qv::core::ColorMeta{}, false, /*is_full_mode=*/true, false);
    qv::ui::InfoPanelData pending_data{};
    bridge.ApplyToInfoPanelData("deep_256k.png", pending_data);
    EXPECT_EQ(pending_data.metadata_state, qv::ui::MetadataLoadState::Pending);
    {
        qv::ui::InfoPanel panel;
        panel.SetMode(qv::ui::InfoPanelMode::Full);
        panel.BuildRows(pending_data, 200.0f, 11.0f, nullptr, 1.0f);
        bool found_loading = false;
        for (const auto& r : panel.Rows()) {
            if (r.label == "EXIF" && r.value == "Loading...") found_loading = true;
        }
        EXPECT_TRUE(found_loading);
    }

    scheduler->WaitAllIdle();
    ASSERT_GE(window.post_count.load(), 1u);
    EXPECT_EQ(window.last_msg.load(), qv::app::ViewerMetadataBridge::kMsgMetadataReady);
    const uint64_t ready_gen = window.last_wparam.load();
    ASSERT_TRUE(bridge.OnMetadataReadyMessage(ready_gen));

    qv::ui::InfoPanelData ready_data{};
    bridge.ApplyToInfoPanelData("deep_256k.png", ready_data);
    EXPECT_EQ(ready_data.metadata_state, qv::ui::MetadataLoadState::Ready);
    EXPECT_EQ(ready_data.camera_utf8, "Sony ILCE-7M4");
    EXPECT_EQ(ready_data.lens_utf8, "FE 50mm F1.4 GM");
    EXPECT_FALSE(ready_data.gps_utf8.empty());
    EXPECT_FALSE(ready_data.gps_copy_utf8.empty());

    // 4. Stale generation message after OnImageChanged is ignored.
    bridge.OnImageChanged("next.png", "PNG");
    EXPECT_FALSE(bridge.OnMetadataReadyMessage(ready_gen));
}

namespace {

struct ProbeGateState {
    std::mutex mtx;
    std::condition_variable cv;
    bool entered = false;
    bool released = false;
    std::atomic<uint32_t> read_at_calls{0u};
};

class GatedSlowByteSource final : public qv::core::IByteSource {
public:
    GatedSlowByteSource(std::span<const uint8_t> data, std::shared_ptr<ProbeGateState> gate)
        : data_(data), gate_(std::move(gate)) {}
    uint64_t Size() const noexcept override { return data_.size(); }
    bool IsMapped() const noexcept override { return false; }
    std::span<const uint8_t> MappedView() const noexcept override { return {}; }
    size_t ReadAt(uint64_t off, std::span<uint8_t> dst) noexcept override {
        const uint32_t call_idx = gate_->read_at_calls.fetch_add(1u, std::memory_order_acq_rel);
        if (call_idx == 0u) {
            std::unique_lock<std::mutex> lk(gate_->mtx);
            gate_->entered = true;
            gate_->cv.notify_all();
            gate_->cv.wait_for(lk, std::chrono::seconds(5), [&]() { return gate_->released; });
        }
        if (off >= data_.size()) return 0u;
        const size_t n = std::min<size_t>(dst.size(), static_cast<size_t>(data_.size() - off));
        std::memcpy(dst.data(), data_.data() + off, n);
        return n;
    }

private:
    std::span<const uint8_t> data_;
    std::shared_ptr<ProbeGateState> gate_;
};

class GatedSlowPlatform final : public qv::pal::IPlatform {
public:
    GatedSlowPlatform(std::vector<uint8_t> payload, std::shared_ptr<ProbeGateState> gate)
        : payload_(std::move(payload)), gate_(std::move(gate)) {}
    bool IsPackagedMsix() const noexcept override { return false; }
    bool IsPortableMode() const noexcept override { return true; }
    std::string ExeDirUtf8() const override { return "."; }
    std::string ConfigPathUtf8() const override { return "config.json"; }
    std::unique_ptr<qv::core::IByteSource> OpenByteSource(std::string_view, bool) override {
        return std::make_unique<GatedSlowByteSource>(payload_, gate_);
    }
    bool IsCloudPlaceholder(std::string_view) const noexcept override { return false; }
    qv::rhi::IGlyphRasterizer& GlyphRasterizer() noexcept override {
        return glyph_rast_;
    }
    qv::pal::IFallbackRasterizer& FallbackRasterizer() noexcept override {
        return fallback_rast_;
    }
    void UpdateImeAnchor(void*, const qv::pal::ImeAnchor&) noexcept override {}

private:
    std::vector<uint8_t> payload_;
    std::shared_ptr<ProbeGateState> gate_;
    DummyMetadataGlyphRasterizer glyph_rast_{};
    DummyMetadataFallbackRasterizer fallback_rast_{};
};

std::vector<uint8_t> BuildMultiChunkPngWithExif(const std::vector<uint8_t>& tiff,
                                                uint32_t idat_chunks,
                                                size_t chunk_bytes) {
    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    auto add_chunk = [&](const char tag[4], std::span<const uint8_t> data) {
        PushU32BE(png, static_cast<uint32_t>(data.size()));
        png.insert(png.end(), tag, tag + 4);
        png.insert(png.end(), data.begin(), data.end());
        PushU32BE(png, 0u);
    };
    std::vector<uint8_t> ihdr;
    PushU32BE(ihdr, 640u); PushU32BE(ihdr, 480u);
    ihdr.insert(ihdr.end(), {8u, 6u, 0u, 0u, 0u});
    add_chunk("IHDR", ihdr);
    std::vector<uint8_t> idat(chunk_bytes, 0x5Au);
    for (uint32_t i = 0; i < idat_chunks; ++i) {
        add_chunk("IDAT", idat);
    }
    add_chunk("eXIf", tiff);
    add_chunk("IEND", {});
    return png;
}

} // namespace

TEST(CodecSecurityAndLimitsTests, AsyncL2MetadataBridgeDestroyUafSafetyAndCancelTokenAbort) {
    const auto tiff = BuildDeepTiffExifPayload(0u);
    const auto multi_chunk_png = BuildMultiChunkPngWithExif(tiff, 20u, 8192u);
    auto scheduler = qv::core::CreateJobScheduler(2u);

    // (a) Destroying ViewerMetadataBridge and IWindow while a slow probe is in flight causes zero UAF.
    {
        auto gate = std::make_shared<ProbeGateState>();
        GatedSlowPlatform platform(multi_chunk_png, gate);
        auto window = std::make_unique<MockMetadataWindow>();
        auto bridge = std::make_unique<qv::app::ViewerMetadataBridge>();

        bridge->OnImageChanged("slow_destroy.png", "PNG");
        bridge->EnsureRequestedWithServices(&platform, scheduler.get(), window.get(),
                                            "slow_destroy.png", "PNG", qv::core::PixelFormat::BGRA8,
                                            qv::core::ColorMeta{}, false, /*is_full_mode=*/true, false);

        {
            std::unique_lock<std::mutex> lk(gate->mtx);
            ASSERT_TRUE(gate->cv.wait_for(lk, std::chrono::seconds(5), [&]() { return gate->entered; }));
        }

        // Destroy both bridge (owning SharedState + result_mtx) and window while worker is mid-ReadAt.
        bridge.reset();
        window.reset();

        {
            std::lock_guard<std::mutex> lk(gate->mtx);
            gate->released = true;
        }
        gate->cv.notify_all();
        scheduler->WaitAllIdle();
        EXPECT_EQ(gate->read_at_calls.load(std::memory_order_acquire), 1u);
    }

    // (b) Calling OnImageChanged() aborts an in-flight SeekableByteReader probe via cancel_token.
    {
        auto gate = std::make_shared<ProbeGateState>();
        GatedSlowPlatform platform(multi_chunk_png, gate);
        MockMetadataWindow window;
        qv::app::ViewerMetadataBridge bridge;

        bridge.OnImageChanged("slow_cancel.png", "PNG");
        bridge.EnsureRequestedWithServices(&platform, scheduler.get(), &window,
                                           "slow_cancel.png", "PNG", qv::core::PixelFormat::BGRA8,
                                           qv::core::ColorMeta{}, false, /*is_full_mode=*/true, false);

        {
            std::unique_lock<std::mutex> lk(gate->mtx);
            ASSERT_TRUE(gate->cv.wait_for(lk, std::chrono::seconds(5), [&]() { return gate->entered; }));
        }

        // Rapid image switch triggers active_cancel_ -> SeekableByteReader::IsCancelled() via cancel_atomic.
        bridge.OnImageChanged("next_image.png", "PNG");

        {
            std::lock_guard<std::mutex> lk(gate->mtx);
            gate->released = true;
        }
        gate->cv.notify_all();
        scheduler->WaitAllIdle();

        // Aborted immediately after the first ReadAt without scanning remaining 20 IDAT chunks.
        EXPECT_EQ(gate->read_at_calls.load(std::memory_order_acquire), 1u);
        EXPECT_EQ(window.post_count.load(std::memory_order_acquire), 0u);
        EXPECT_EQ(bridge.State(), qv::ui::MetadataLoadState::Idle);
    }

    // (c) Direct SeekableByteReader atomic cancellation check.
    {
        std::atomic<bool> atomic_cancel{true};
        CountingByteSource src(multi_chunk_png, /*mapped=*/false);
        qv::core::SeekableByteReader r(src, qv::core::ByteReadBudget{nullptr, 65536u, 16u, &atomic_cancel});
        uint8_t tmp[8]{};
        EXPECT_FALSE(r.ReadExact(tmp));
        EXPECT_EQ(r.LastStatus(), qv::core::ByteReadStatus::Cancelled);
        EXPECT_EQ(src.read_at_calls.load(std::memory_order_acquire), 0u);
    }
}

TEST(CodecSecurityAndLimitsTests, ViewerMetadataBridgeSurvivesCancelLaneAndRealCameraSamples) {
    // 1. Regression: TeardownActiveMediaAndJobs calls CancelLane(ThumbnailAndIo) on every switch/open,
    //    bumping lane_gen_ ahead of ViewerMetadataBridge::generation_. Submit must still succeed (generation_id = 0).
    {
        const auto tiff = BuildDeepTiffExifPayload(0u);
        const auto png = BuildMultiChunkPngWithExif(tiff, 2u, 4096u);
        auto scheduler = qv::core::CreateJobScheduler(2u);
        ASSERT_NE(scheduler, nullptr);

        for (int i = 0; i < 6; ++i) {
            scheduler->CancelLane(qv::core::JobLane::ThumbnailAndIo);
        }

        MockMetadataPlatform platform(png);
        MockMetadataWindow window;
        qv::app::ViewerMetadataBridge bridge;

        bridge.OnImageChanged("after_cancel_lane.png", "PNG");
        bridge.EnsureRequestedWithServices(&platform, scheduler.get(), &window,
                                           "after_cancel_lane.png", "PNG", qv::core::PixelFormat::BGRA8,
                                           qv::core::ColorMeta{}, false, /*is_full_mode=*/true, false);
        EXPECT_EQ(bridge.State(), qv::ui::MetadataLoadState::Pending);
        scheduler->WaitAllIdle();

        ASSERT_EQ(window.post_count.load(std::memory_order_acquire), 1u);
        EXPECT_TRUE(bridge.OnMetadataReadyMessage(window.last_wparam.load(std::memory_order_acquire)));
        EXPECT_EQ(bridge.State(), qv::ui::MetadataLoadState::Ready);
        qv::ui::InfoPanelData panel{};
        bridge.ApplyToInfoPanelData("after_cancel_lane.png", panel);
        EXPECT_FALSE(panel.camera_utf8.empty());
        EXPECT_FALSE(panel.gps_copy_utf8.empty());
    }

    // 2. Regression: if CancelLane cancels an in-flight probe for the current image, a subsequent
    //    EnsureRequested recovers from Pending instead of hanging forever.
    {
        const auto tiff = BuildDeepTiffExifPayload(0u);
        const auto png = BuildMultiChunkPngWithExif(tiff, 8u, 4096u);
        auto scheduler = qv::core::CreateJobScheduler(2u);
        ASSERT_NE(scheduler, nullptr);

        auto gate = std::make_shared<ProbeGateState>();
        GatedSlowPlatform platform(png, gate);
        MockMetadataWindow window;
        qv::app::ViewerMetadataBridge bridge;

        bridge.OnImageChanged("recover_cancel.png", "PNG");
        bridge.EnsureRequestedWithServices(&platform, scheduler.get(), &window,
                                           "recover_cancel.png", "PNG", qv::core::PixelFormat::BGRA8,
                                           qv::core::ColorMeta{}, false, /*is_full_mode=*/true, false);
        {
            std::unique_lock<std::mutex> lk(gate->mtx);
            ASSERT_TRUE(gate->cv.wait_for(lk, std::chrono::seconds(5), [&]() { return gate->entered; }));
        }
        scheduler->CancelLane(qv::core::JobLane::ThumbnailAndIo);
        {
            std::lock_guard<std::mutex> lk(gate->mtx);
            gate->released = true;
        }
        gate->cv.notify_all();
        scheduler->WaitAllIdle();

        // Resubmit on same path must recover and succeed.
        bridge.EnsureRequestedWithServices(&platform, scheduler.get(), &window,
                                           "recover_cancel.png", "PNG", qv::core::PixelFormat::BGRA8,
                                           qv::core::ColorMeta{}, false, /*is_full_mode=*/true, false);
        scheduler->WaitAllIdle();
        ASSERT_GE(window.post_count.load(std::memory_order_acquire), 1u);
        EXPECT_TRUE(bridge.OnMetadataReadyMessage(window.last_wparam.load(std::memory_order_acquire)));
        EXPECT_EQ(bridge.State(), qv::ui::MetadataLoadState::Ready);
    }

    // 3. Real local camera corpus verification (optional when Local-Files/test_img is present).
#ifdef QV_TEST_IMG_DIR
    {
        auto plat = qv::pal::CreateWin32Platform();
        ASSERT_NE(plat, nullptr);
        const std::string base = QV_TEST_IMG_DIR;

        // 3a. IMG_5195.HEIC: EXIF + GPS + WIC embedded Display P3 ICC profile.
        const std::string heic_path = base + "/exif/heic/IMG_5195.HEIC";
        if (auto src = plat->OpenByteSource(heic_path, false)) {
            qv::codecs::MetadataProbeOptions opts{};
            opts.file_path_utf8 = heic_path;
            qv::codecs::MetadataProbeStatus st = qv::codecs::MetadataProbeStatus::Unsupported;
            const auto meta = qv::codecs::ProbeImageMetadata(*src, qv::codecs::FormatKind::Unknown, opts, &st);
            EXPECT_EQ(st, qv::codecs::MetadataProbeStatus::Ok);
            EXPECT_TRUE(meta.exif.valid);
            EXPECT_NE(meta.exif.model.find("iPhone"), std::string::npos);
            EXPECT_EQ(meta.exif.iso_speed, 32u);
            EXPECT_TRUE(meta.exif.has_gps);
            EXPECT_NEAR(meta.exif.gps_latitude, 39.05134, 0.01);
            EXPECT_NEAR(meta.exif.gps_longitude, -94.28877, 0.01);

            qv::core::PixelFrame pf{};
            if (plat->FallbackRasterizer().RasterizeWicFallback(*src, 0u, pf, nullptr)) {
                EXPECT_GT(pf.color.icc_size, 128u);
                ASSERT_NE(pf.color.icc_bytes, nullptr);
                const std::string desc = qv::codecs::ExtractIccDescriptionUtf8(
                    std::span<const uint8_t>(pf.color.icc_bytes, pf.color.icc_size));
                EXPECT_NE(desc.find("Display P3"), std::string::npos) << "Got ICC desc: " << desc;
            }
        }

        // 3b. DSC_0211.JPG: EXIF + JPEG 4:2:2 Q~97.
        const std::string jpg_path = base + "/raw \xE9\x85\x8D\xE5\xAF\xB9\xE6\xB5\x8B\xE8\xAF\x95/DSC_0211.JPG";
        if (auto src = plat->OpenByteSource(jpg_path, false)) {
            qv::codecs::MetadataProbeOptions opts{};
            opts.file_path_utf8 = jpg_path;
            qv::codecs::MetadataProbeStatus st = qv::codecs::MetadataProbeStatus::Unsupported;
            const auto meta = qv::codecs::ProbeImageMetadata(*src, qv::codecs::FormatKind::Unknown, opts, &st);
            EXPECT_EQ(st, qv::codecs::MetadataProbeStatus::Ok);
            EXPECT_TRUE(meta.exif.valid);
            EXPECT_NE(meta.exif.model.find("D5300"), std::string::npos);
            EXPECT_EQ(meta.exif.iso_speed, 100u);
            EXPECT_NE(meta.format_details_utf8.find("4:2:2"), std::string::npos) << meta.format_details_utf8;
            EXPECT_GE(meta.estimated_quality, 95);
            EXPECT_LE(meta.estimated_quality, 99);
            EXPECT_NE(meta.format_details_utf8.find("Q~"), std::string::npos) << meta.format_details_utf8;
        }

        // 3c. DSC_0211.NEF: Seekable TIFF/RAW EXIF (IFD0 + ExifIFD + GPS past 64 KiB).
        const std::string nef_path = base + "/raw \xE9\x85\x8D\xE5\xAF\xB9\xE6\xB5\x8B\xE8\xAF\x95/DSC_0211.NEF";
        if (auto src = plat->OpenByteSource(nef_path, false)) {
            qv::codecs::MetadataProbeOptions opts{};
            opts.file_path_utf8 = nef_path;
            qv::codecs::MetadataProbeStatus st = qv::codecs::MetadataProbeStatus::Unsupported;
            const auto meta = qv::codecs::ProbeImageMetadata(*src, qv::codecs::FormatKind::Unknown, opts, &st);
            EXPECT_EQ(st, qv::codecs::MetadataProbeStatus::Ok);
            EXPECT_TRUE(meta.exif.valid);
            EXPECT_NE(meta.exif.model.find("D5300"), std::string::npos);
            EXPECT_EQ(meta.exif.iso_speed, 100u);
        }
    }
#endif
}

} // namespace
