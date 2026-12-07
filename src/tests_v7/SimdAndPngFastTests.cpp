#include <gtest/gtest.h>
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

} // namespace
