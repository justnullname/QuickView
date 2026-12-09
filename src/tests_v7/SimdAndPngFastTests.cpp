#include <gtest/gtest.h>
#include "qv_codecs/color_math.h"
#include "qv_codecs/decoder.h"
#include "qv_codecs/simd_pixel_ops.h"
#include "qv_core/byte_source.h"
#include <zlib.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace {

class MemSource final : public qv::core::IByteSource {
public:
    explicit MemSource(std::span<const uint8_t> v) : v_(v) {}
    uint64_t Size() const noexcept override { return v_.size(); }
    bool IsMapped() const noexcept override { return true; }
    std::span<const uint8_t> MappedView() const noexcept override { return v_; }
    size_t ReadAt(uint64_t off, std::span<uint8_t> dst) noexcept override {
        if (off >= v_.size()) return 0;
        const size_t n = std::min<size_t>(dst.size(), static_cast<size_t>(v_.size() - off));
        std::memcpy(dst.data(), v_.data() + off, n);
        return n;
    }

private:
    std::span<const uint8_t> v_;
};

uint8_t RefPaeth(uint8_t a, uint8_t b, uint8_t c) {
    const int p = static_cast<int>(a) + static_cast<int>(b) - static_cast<int>(c);
    const int pa = std::abs(p - static_cast<int>(a));
    const int pb = std::abs(p - static_cast<int>(b));
    const int pc = std::abs(p - static_cast<int>(c));
    if (pa <= pb && pa <= pc) return a;
    return (pb <= pc) ? b : c;
}

void RefPngUnfilter(uint8_t filter, uint8_t* curr, const uint8_t* prev, size_t len, uint32_t bpp) {
    if (filter == 1u) {
        for (size_t i = bpp; i < len; ++i) curr[i] = static_cast<uint8_t>(curr[i] + curr[i - bpp]);
    } else if (filter == 2u && prev) {
        for (size_t i = 0; i < len; ++i) curr[i] = static_cast<uint8_t>(curr[i] + prev[i]);
    } else if (filter == 3u) {
        for (size_t i = 0; i < len; ++i) {
            const uint8_t a = (i >= bpp) ? curr[i - bpp] : 0u;
            const uint8_t b = prev ? prev[i] : 0u;
            curr[i] = static_cast<uint8_t>(curr[i] + ((static_cast<unsigned>(a) + b) >> 1));
        }
    } else if (filter == 4u) {
        for (size_t i = 0; i < len; ++i) {
            const uint8_t a = (i >= bpp) ? curr[i - bpp] : 0u;
            const uint8_t b = prev ? prev[i] : 0u;
            const uint8_t c = (i >= bpp && prev) ? prev[i - bpp] : 0u;
            curr[i] = static_cast<uint8_t>(curr[i] + RefPaeth(a, b, c));
        }
    }
}

void AppendBe32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
}

void AppendPngChunk(std::vector<uint8_t>& out, const char type[4], std::span<const uint8_t> payload) {
    AppendBe32(out, static_cast<uint32_t>(payload.size()));
    const size_t type_pos = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), payload.begin(), payload.end());
    const uLong crc = crc32(0u, out.data() + type_pos, static_cast<uInt>(4u + payload.size()));
    AppendBe32(out, static_cast<uint32_t>(crc));
}

std::vector<uint8_t> MakeSyntheticPng16(uint32_t w, uint32_t h, bool with_pq_cicp) {
    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<uint8_t> ihdr;
    AppendBe32(ihdr, w);
    AppendBe32(ihdr, h);
    ihdr.push_back(16u); // bit depth
    ihdr.push_back(6u);  // RGBA
    ihdr.push_back(0u);
    ihdr.push_back(0u);
    ihdr.push_back(0u);
    AppendPngChunk(png, "IHDR", ihdr);

    if (with_pq_cicp) {
        const std::array<uint8_t, 4> cicp = {9u, 16u, 0u, 1u}; // Rec.2020 + PQ + RGB matrix + full
        AppendPngChunk(png, "cICP", cicp);
    }

    const size_t row_bytes = static_cast<size_t>(w) * 8u;
    std::vector<uint8_t> raw(static_cast<size_t>(h) * (row_bytes + 1u), 0u);
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* row = raw.data() + static_cast<size_t>(y) * (row_bytes + 1u);
        row[0] = 0u; // None filter
        uint8_t* px = row + 1u;
        for (uint32_t x = 0; x < w; ++x) {
            const uint16_t r = static_cast<uint16_t>((x * 1021u + y * 37u) & 0xFFFFu);
            const uint16_t g = static_cast<uint16_t>((x * 503u + 12345u) & 0xFFFFu);
            const uint16_t b = static_cast<uint16_t>((y * 709u + 54321u) & 0xFFFFu);
            const uint16_t a = 0xFFFFu;
            px[x * 8u + 0u] = static_cast<uint8_t>(r >> 8);
            px[x * 8u + 1u] = static_cast<uint8_t>(r & 0xFFu);
            px[x * 8u + 2u] = static_cast<uint8_t>(g >> 8);
            px[x * 8u + 3u] = static_cast<uint8_t>(g & 0xFFu);
            px[x * 8u + 4u] = static_cast<uint8_t>(b >> 8);
            px[x * 8u + 5u] = static_cast<uint8_t>(b & 0xFFu);
            px[x * 8u + 6u] = static_cast<uint8_t>(a >> 8);
            px[x * 8u + 7u] = static_cast<uint8_t>(a & 0xFFu);
        }
    }

    uLongf comp_cap = compressBound(static_cast<uLong>(raw.size()));
    std::vector<uint8_t> comp(comp_cap);
    EXPECT_EQ(compress2(comp.data(), &comp_cap, raw.data(), static_cast<uLong>(raw.size()), Z_BEST_SPEED), Z_OK);
    comp.resize(comp_cap);
    AppendPngChunk(png, "IDAT", comp);
    AppendPngChunk(png, "IEND", {});
    return png;
}

TEST(SimdAndPngFastTests, ActiveTargetIsNonEmpty) {
    const char* name = qv::codecs::simd::GetActiveTargetName();
    ASSERT_NE(name, nullptr);
    EXPECT_GT(std::strlen(name), 0u);
}

TEST(SimdAndPngFastTests, OddWidthsExactMatchAndZeroOverrun) {
    constexpr std::array<uint32_t, 8> kWidths = {1u, 3u, 7u, 15u, 17u, 33u, 63u, 65u};

    for (uint32_t w : kWidths) {
        // 1. RGB24 -> BGRA8
        std::vector<uint8_t> rgb(w * 3u);
        for (size_t i = 0; i < rgb.size(); ++i) rgb[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xFFu);
        std::vector<uint8_t> bgra(w * 4u, 0u);
        qv::codecs::simd::ConvertRgb24ToBgraRow(rgb.data(), bgra.data(), w);
        for (uint32_t x = 0; x < w; ++x) {
            EXPECT_EQ(bgra[x * 4u + 0u], rgb[x * 3u + 2u]);
            EXPECT_EQ(bgra[x * 4u + 1u], rgb[x * 3u + 1u]);
            EXPECT_EQ(bgra[x * 4u + 2u], rgb[x * 3u + 0u]);
            EXPECT_EQ(bgra[x * 4u + 3u], 255u);
        }

        // 2. RGB16 (BE & LE) -> BGRA8
        std::vector<uint8_t> rgb16(w * 6u);
        for (size_t i = 0; i < rgb16.size(); ++i) rgb16[i] = static_cast<uint8_t>((i * 53u + 7u) & 0xFFu);
        std::vector<uint8_t> out_be(w * 4u, 0u);
        std::vector<uint8_t> out_le(w * 4u, 0u);
        qv::codecs::simd::ConvertRgb16ToBgraRow(rgb16.data(), out_be.data(), w, false);
        qv::codecs::simd::ConvertRgb16ToBgraRow(rgb16.data(), out_le.data(), w, true);
        for (uint32_t x = 0; x < w; ++x) {
            EXPECT_EQ(out_be[x * 4u + 0u], rgb16[x * 6u + 4u]);
            EXPECT_EQ(out_be[x * 4u + 1u], rgb16[x * 6u + 2u]);
            EXPECT_EQ(out_be[x * 4u + 2u], rgb16[x * 6u + 0u]);
            EXPECT_EQ(out_be[x * 4u + 3u], 255u);
            EXPECT_EQ(out_le[x * 4u + 0u], rgb16[x * 6u + 5u]);
            EXPECT_EQ(out_le[x * 4u + 1u], rgb16[x * 6u + 3u]);
            EXPECT_EQ(out_le[x * 4u + 2u], rgb16[x * 6u + 1u]);
            EXPECT_EQ(out_le[x * 4u + 3u], 255u);
        }

        // 3. RGBA16 (BE & LE) -> BGRA8
        std::vector<uint8_t> rgba16(w * 8u);
        for (size_t i = 0; i < rgba16.size(); ++i) rgba16[i] = static_cast<uint8_t>((i * 29u + 3u) & 0xFFu);
        qv::codecs::simd::ConvertRgba16ToBgraRow(rgba16.data(), out_be.data(), w, false);
        qv::codecs::simd::ConvertRgba16ToBgraRow(rgba16.data(), out_le.data(), w, true);
        for (uint32_t x = 0; x < w; ++x) {
            EXPECT_EQ(out_be[x * 4u + 0u], rgba16[x * 8u + 4u]);
            EXPECT_EQ(out_be[x * 4u + 1u], rgba16[x * 8u + 2u]);
            EXPECT_EQ(out_be[x * 4u + 2u], rgba16[x * 8u + 0u]);
            EXPECT_EQ(out_be[x * 4u + 3u], rgba16[x * 8u + 6u]);
            EXPECT_EQ(out_le[x * 4u + 0u], rgba16[x * 8u + 5u]);
            EXPECT_EQ(out_le[x * 4u + 1u], rgba16[x * 8u + 3u]);
            EXPECT_EQ(out_le[x * 4u + 2u], rgba16[x * 8u + 1u]);
            EXPECT_EQ(out_le[x * 4u + 3u], rgba16[x * 8u + 7u]);
        }

        // 4. Swizzle RGBA <-> BGRA (in-place and out-of-place)
        std::vector<uint8_t> swz_src(w * 4u);
        for (size_t i = 0; i < swz_src.size(); ++i) swz_src[i] = static_cast<uint8_t>((i * 19u + 5u) & 0xFFu);
        std::vector<uint8_t> swz_row(w * 4u, 0u);
        qv::codecs::simd::SwizzleRgbaToBgraRow(swz_src.data(), swz_row.data(), w);
        std::vector<uint8_t> swz_ip = swz_src;
        qv::codecs::simd::SwizzleRgbaToBgraInPlace(swz_ip.data(), w);
        EXPECT_EQ(swz_row, swz_ip);
        for (uint32_t x = 0; x < w; ++x) {
            EXPECT_EQ(swz_row[x * 4u + 0u], swz_src[x * 4u + 2u]);
            EXPECT_EQ(swz_row[x * 4u + 1u], swz_src[x * 4u + 1u]);
            EXPECT_EQ(swz_row[x * 4u + 2u], swz_src[x * 4u + 0u]);
            EXPECT_EQ(swz_row[x * 4u + 3u], swz_src[x * 4u + 3u]);
        }

        // 5. Premultiply BGRA in-place
        std::vector<uint8_t> pm = swz_src;
        qv::codecs::simd::PremultiplyBgraInPlace(pm.data(), w, 1u, w * 4u);
        for (uint32_t x = 0; x < w; ++x) {
            const uint32_t a = swz_src[x * 4u + 3u];
            EXPECT_EQ(pm[x * 4u + 0u], static_cast<uint8_t>((swz_src[x * 4u + 0u] * a + 127u) / 255u));
            EXPECT_EQ(pm[x * 4u + 1u], static_cast<uint8_t>((swz_src[x * 4u + 1u] * a + 127u) / 255u));
            EXPECT_EQ(pm[x * 4u + 2u], static_cast<uint8_t>((swz_src[x * 4u + 2u] * a + 127u) / 255u));
            EXPECT_EQ(pm[x * 4u + 3u], swz_src[x * 4u + 3u]);
        }

        // 6. Pack16To8
        std::vector<uint16_t> s16(w);
        for (uint32_t i = 0; i < w; ++i) s16[i] = static_cast<uint16_t>((i * 2571u) & 0xFFFFu);
        std::vector<uint8_t> d8(w, 0u);
        qv::codecs::simd::Pack16To8(s16.data(), d8.data(), w);
        for (uint32_t i = 0; i < w; ++i) {
            EXPECT_EQ(d8[i], static_cast<uint8_t>(s16[i] >> 8));
        }
    }
}

TEST(SimdAndPngFastTests, PngUnfilterAllFiltersAndBppsOddWidths) {
    constexpr std::array<uint32_t, 5> kWidths = {1u, 3u, 7u, 17u, 65u};
    constexpr std::array<uint32_t, 6> kBpps = {1u, 2u, 3u, 4u, 6u, 8u};

    for (uint32_t bpp : kBpps) {
        for (uint32_t w : kWidths) {
            const size_t len = static_cast<size_t>(w) * bpp;
            std::vector<uint8_t> prev(len);
            for (size_t i = 0; i < len; ++i) prev[i] = static_cast<uint8_t>((i * 41u + 13u) & 0xFFu);

            for (uint8_t f = 1u; f <= 4u; ++f) {
                std::vector<uint8_t> simd_row(len);
                for (size_t i = 0; i < len; ++i) simd_row[i] = static_cast<uint8_t>((i * 73u + f * 17u) & 0xFFu);
                std::vector<uint8_t> ref_row = simd_row;

                qv::codecs::simd::PngUnfilterRow(f, simd_row.data(), prev.data(), len, bpp);
                RefPngUnfilter(f, ref_row.data(), prev.data(), len, bpp);
                EXPECT_EQ(simd_row, ref_row) << "bpp=" << bpp << " w=" << w << " filter=" << int(f);
            }
        }
    }
}

TEST(SimdAndPngFastTests, FloatSanitizeAndPeakLuminanceOddWidths) {
    constexpr std::array<uint32_t, 4> kWidths = {1u, 7u, 17u, 33u};
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float pinf = std::numeric_limits<float>::infinity();
    const float ninf = -std::numeric_limits<float>::infinity();

    for (uint32_t w : kWidths) {
        std::vector<float> px(w * 4u, 0.5f);
        px[0] = qnan;
        px[1] = pinf;
        px[2] = ninf;
        px[3] = qnan;
        if (w > 1u) {
            px[(w - 1u) * 4u + 0u] = 2.0f;
            px[(w - 1u) * 4u + 1u] = 3.0f;
            px[(w - 1u) * 4u + 2u] = 1.0f;
            px[(w - 1u) * 4u + 3u] = 2.5f;
        }
        qv::codecs::simd::SanitizeRgba32F(px.data(), w);
        EXPECT_FLOAT_EQ(px[0], 0.0f);
        EXPECT_FLOAT_EQ(px[1], 65504.0f);
        EXPECT_FLOAT_EQ(px[2], -65504.0f);
        EXPECT_FLOAT_EQ(px[3], 1.0f);
        if (w > 1u) {
            EXPECT_FLOAT_EQ(px[(w - 1u) * 4u + 3u], 1.0f);
        }
    }

    std::vector<float> lum_px = {
        qnan, pinf, -5.0f, 1.0f,
        1.0f, 2.0f, 3.0f, 1.0f,
        -1.0f, -2.0f, -3.0f, 1.0f
    };
    const float peak = qv::codecs::simd::FindPeakLuminanceFloat(lum_px.data(), 3u);
    EXPECT_NEAR(peak, 0.2627f * 1.0f + 0.6780f * 2.0f + 0.0593f * 3.0f, 1e-4f);
}

TEST(SimdAndPngFastTests, Png16HdrPreserves16BitWhenPreferred) {
    const auto png = MakeSyntheticPng16(17u, 9u, true);
    MemSource src(png);
    auto dec = qv::codecs::CreateWuffsDecoder();

    qv::codecs::DecodeRequest hdr_req{};
    hdr_req.prefer_hdr_fp16 = true;
    auto hdr_res = dec->Decode(src, hdr_req);
    ASSERT_TRUE(hdr_res.has_value());
    EXPECT_EQ(hdr_res->format, qv::core::PixelFormat::RGBA16U);
    EXPECT_EQ(hdr_res->color.nominal_bits, 16u);
    EXPECT_EQ(hdr_res->color.primaries, qv::core::ColorPrimaries::Rec2020);
    EXPECT_EQ(hdr_res->color.transfer, qv::core::TransferFn::PQ);

    qv::codecs::DecodeRequest sdr_req{};
    sdr_req.prefer_hdr_fp16 = false;
    auto sdr_res = dec->Decode(src, sdr_req);
    ASSERT_TRUE(sdr_res.has_value());
    EXPECT_EQ(sdr_res->format, qv::core::PixelFormat::BGRA8);
    EXPECT_EQ(sdr_res->color.nominal_bits, 8u);
}

TEST(SimdAndPngFastTests, ConvertRgba32FToRgba16FAndPng16BeOddWidths) {
    constexpr std::array<uint32_t, 6> kWidths = {1u, 3u, 7u, 15u, 17u, 65u};
    constexpr std::array<float, 8> kSamples = {
        0.0f, -0.5f, 1.0f, 12.5f, 125.0f, 65504.0f, 1e-4f, 0.3333333f
    };

    for (uint32_t w : kWidths) {
        std::vector<float> src(w * 4u);
        for (size_t i = 0; i < src.size(); ++i) {
            src[i] = kSamples[i % kSamples.size()];
        }
        std::vector<uint16_t> dst(w * 4u, 0u);
        qv::codecs::simd::ConvertRgba32FToRgba16F(src.data(), dst.data(), w);
        for (size_t i = 0; i < src.size(); ++i) {
            const uint16_t ref = qv::codecs::FloatToHalf(src[i]);
            const float got_f = qv::codecs::HalfToFloat(dst[i]);
            const float ref_f = qv::codecs::HalfToFloat(ref);
            EXPECT_NEAR(got_f, ref_f, std::max(1e-4f, std::fabs(ref_f) * 1e-3f))
                << "width=" << w << " idx=" << i;
        }

        // Big-endian RGB16 -> RGBA16U
        std::vector<uint8_t> rgb16_be(w * 6u);
        for (size_t i = 0; i < rgb16_be.size(); ++i) {
            rgb16_be[i] = static_cast<uint8_t>((i * 53u + 7u) & 0xFFu);
        }
        std::vector<uint16_t> out_rgb(w * 4u, 0u);
        qv::codecs::simd::ConvertRgb16BeToRgba16URow(rgb16_be.data(), out_rgb.data(), w);
        for (uint32_t x = 0; x < w; ++x) {
            const uint8_t* p = rgb16_be.data() + static_cast<size_t>(x) * 6u;
            EXPECT_EQ(out_rgb[x * 4u + 0u], static_cast<uint16_t>((p[0] << 8) | p[1]));
            EXPECT_EQ(out_rgb[x * 4u + 1u], static_cast<uint16_t>((p[2] << 8) | p[3]));
            EXPECT_EQ(out_rgb[x * 4u + 2u], static_cast<uint16_t>((p[4] << 8) | p[5]));
            EXPECT_EQ(out_rgb[x * 4u + 3u], 65535u);
        }

        // Big-endian RGBA16 -> RGBA16U
        std::vector<uint8_t> rgba16_be(w * 8u);
        for (size_t i = 0; i < rgba16_be.size(); ++i) {
            rgba16_be[i] = static_cast<uint8_t>((i * 97u + 13u) & 0xFFu);
        }
        std::vector<uint16_t> out_rgba(w * 4u, 0u);
        qv::codecs::simd::ConvertRgba16BeToRgba16URow(rgba16_be.data(), out_rgba.data(), w);
        for (uint32_t x = 0; x < w; ++x) {
            const uint8_t* p = rgba16_be.data() + static_cast<size_t>(x) * 8u;
            EXPECT_EQ(out_rgba[x * 4u + 0u], static_cast<uint16_t>((p[0] << 8) | p[1]));
            EXPECT_EQ(out_rgba[x * 4u + 1u], static_cast<uint16_t>((p[2] << 8) | p[3]));
            EXPECT_EQ(out_rgba[x * 4u + 2u], static_cast<uint16_t>((p[4] << 8) | p[5]));
            EXPECT_EQ(out_rgba[x * 4u + 3u], static_cast<uint16_t>((p[6] << 8) | p[7]));
        }
    }
}

TEST(SimdAndPngFastTests, EstimateFramePeakScRgbSupportsP010AndYuv444P10Pq) {
    // Gray PQ 1000 nits (12.5 scRGB) -> Y = LinearScRgbToPq(12.5), U = V = 0.5 (full range).
    const float pq_1000 = qv::codecs::LinearScRgbToPq(1000.0f / 80.0f);
    const uint16_t y16_val = static_cast<uint16_t>(pq_1000 * 65535.0f + 0.5f);
    const uint16_t uv16_mid = 32768u;

    // 1. P010 (16x16)
    qv::core::PixelFrame p010{};
    p010.width = 16;
    p010.height = 16;
    p010.format = qv::core::PixelFormat::P010;
    p010.color.primaries = qv::core::ColorPrimaries::Rec2020;
    p010.color.transfer = qv::core::TransferFn::PQ;
    p010.color.yuv_matrix = qv::core::YuvMatrix::BT2020;
    p010.color.yuv_full_range = true;
    uint8_t* y_buf = qv::core::AllocFrameBytes(16u * 16u * 2u);
    uint8_t* uv_buf = qv::core::AllocFrameBytes(8u * 8u * 4u);
    for (size_t i = 0; i < 256u; ++i) reinterpret_cast<uint16_t*>(y_buf)[i] = y16_val;
    for (size_t i = 0; i < 128u; ++i) reinterpret_cast<uint16_t*>(uv_buf)[i] = uv16_mid;
    p010.planes[0] = {y_buf, 16, 16, 32};
    p010.planes[1] = {uv_buf, 8, 8, 32};
    p010.free_fn = &qv::core::FreeFrameBytes;
    p010.total_cpu_bytes = 512u + 256u;

    const float p010_peak = qv::codecs::EstimateFramePeakScRgb(p010, qv::core::TransferFn::PQ, 99.9f);
    EXPECT_NEAR(p010_peak, 12.5f, 0.4f);

    // 2. YUV444P10 (16x16)
    qv::core::PixelFrame y444{};
    y444.width = 16;
    y444.height = 16;
    y444.format = qv::core::PixelFormat::YUV444P10;
    y444.color.primaries = qv::core::ColorPrimaries::Rec2020;
    y444.color.transfer = qv::core::TransferFn::PQ;
    y444.color.yuv_matrix = qv::core::YuvMatrix::BT2020;
    y444.color.yuv_full_range = true;
    uint8_t* py = qv::core::AllocFrameBytes(16u * 16u * 2u);
    uint8_t* pu = qv::core::AllocFrameBytes(16u * 16u * 2u);
    uint8_t* pv = qv::core::AllocFrameBytes(16u * 16u * 2u);
    for (size_t i = 0; i < 256u; ++i) {
        reinterpret_cast<uint16_t*>(py)[i] = y16_val;
        reinterpret_cast<uint16_t*>(pu)[i] = uv16_mid;
        reinterpret_cast<uint16_t*>(pv)[i] = uv16_mid;
    }
    y444.planes[0] = {py, 16, 16, 32};
    y444.planes[1] = {pu, 16, 16, 32};
    y444.planes[2] = {pv, 16, 16, 32};
    y444.free_fn = &qv::core::FreeFrameBytes;
    y444.total_cpu_bytes = 512u * 3u;

    const float y444_peak = qv::codecs::EstimateFramePeakScRgb(y444, qv::core::TransferFn::PQ, 99.9f);
    EXPECT_NEAR(y444_peak, 12.5f, 0.4f);
}

TEST(SimdAndPngFastTests, TryParseIccCicpRecognizesPqAndRejectsNonIdentityMatrix) {
    auto make_icc_with_cicp = [](uint8_t prim, uint8_t tf, uint8_t mat, uint8_t full) {
        // 132 header + 12 tag entry + 12 cicp payload = 156 bytes
        std::vector<uint8_t> icc(156u, 0u);
        icc[3] = 156u;
        icc[36] = 'a'; icc[37] = 'c'; icc[38] = 's'; icc[39] = 'p';
        icc[131] = 1u; // tag_count = 1
        icc[132] = 'c'; icc[133] = 'i'; icc[134] = 'c'; icc[135] = 'p';
        icc[139] = 144u; // offset = 144
        icc[143] = 12u;  // length = 12
        icc[144] = 'c'; icc[145] = 'i'; icc[146] = 'c'; icc[147] = 'p';
        icc[152] = prim;
        icc[153] = tf;
        icc[154] = mat;
        icc[155] = full;
        return icc;
    };

    const auto ok_icc = make_icc_with_cicp(9u, 16u, 0u, 1u);
    qv::core::ColorPrimaries prim = qv::core::ColorPrimaries::Unknown;
    qv::core::TransferFn tf = qv::core::TransferFn::Unknown;
    EXPECT_TRUE(qv::codecs::TryParseIccCicp(ok_icc.data(), ok_icc.size(), &prim, &tf));
    EXPECT_EQ(prim, qv::core::ColorPrimaries::Rec2020);
    EXPECT_EQ(tf, qv::core::TransferFn::PQ);

    const auto bad_mat = make_icc_with_cicp(9u, 16u, 9u, 1u);
    EXPECT_FALSE(qv::codecs::TryParseIccCicp(bad_mat.data(), bad_mat.size(), &prim, &tf));
}

} // namespace
