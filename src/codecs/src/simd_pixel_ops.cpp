#include <cstddef>
#include <cstdint>

// Restrict Highway targets to SSE4 + AVX2 on x64 (trim AVX-512/EMU128 bloat).
#if defined(_M_X64) || defined(__x86_64__)
#include <hwy/detect_targets.h>
#undef HWY_BASELINE_TARGETS
#define HWY_BASELINE_TARGETS (HWY_SSE4)
#undef HWY_TARGETS
#define HWY_TARGETS (HWY_SSE4 | HWY_AVX2)
#elif defined(_M_ARM64) || defined(__aarch64__)
#define HWY_TARGETS (HWY_NEON)
#else
#define HWY_TARGETS (HWY_SCALAR)
#endif

#undef HWY_TARGET_INCLUDE
#define HWY_TARGET_INCLUDE "simd_pixel_ops.cpp"
#include <hwy/foreach_target.h>
#include <hwy/highway.h>

#include "qv_codecs/simd_pixel_ops.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifndef QV_SIMD_PIXEL_SCALAR_HELPERS
#define QV_SIMD_PIXEL_SCALAR_HELPERS
namespace qv::codecs::simd::detail {

inline uint8_t PaethScalar(uint8_t a, uint8_t b, uint8_t c) noexcept {
    const int p = static_cast<int>(a) + static_cast<int>(b) - static_cast<int>(c);
    const int pa = std::abs(p - static_cast<int>(a));
    const int pb = std::abs(p - static_cast<int>(b));
    const int pc = std::abs(p - static_cast<int>(c));
    if (pa <= pb && pa <= pc) return a;
    return (pb <= pc) ? b : c;
}

struct BilinearCoeff {
    uint32_t i0;
    uint32_t i1;
    uint16_t w0;
    uint16_t w1;
};

} // namespace qv::codecs::simd::detail
#endif

HWY_BEFORE_NAMESPACE();
namespace qv::codecs::simd {
namespace HWY_NAMESPACE {

namespace hn = hwy::HWY_NAMESPACE;

inline void Store3Bytes(uint8_t* dst, uint32_t v) noexcept {
    const uint16_t lo = static_cast<uint16_t>(v);
    std::memcpy(dst, &lo, 2u);
    dst[2] = static_cast<uint8_t>(v >> 16u);
}

inline void Store6Bytes(uint8_t* dst, uint64_t v) noexcept {
    const uint32_t lo = static_cast<uint32_t>(v);
    const uint16_t hi = static_cast<uint16_t>(v >> 32u);
    std::memcpy(dst, &lo, 4u);
    std::memcpy(dst + 4u, &hi, 2u);
}

void PngUnfilterRowImpl(uint8_t filter_type, uint8_t* curr, const uint8_t* prev,
                        size_t row_bytes, uint32_t bpp) {
    if (!curr || row_bytes == 0u || filter_type == 0u) return;

    const hn::ScalableTag<uint8_t> d8;
    const size_t N = hn::Lanes(d8);

    if (filter_type == 2u) { // Up: purely vertical, full SIMD vectorization
        if (!prev) return;
        size_t i = 0;
        for (; i + N <= row_bytes; i += N) {
            const auto vc = hn::LoadU(d8, curr + i);
            const auto vp = hn::LoadU(d8, prev + i);
            hn::StoreU(hn::Add(vc, vp), d8, curr + i);
        }
        for (; i < row_bytes; ++i) {
            curr[i] = static_cast<uint8_t>(curr[i] + prev[i]);
        }
        return;
    }

    if (filter_type == 1u) { // Sub
        if (bpp == 0u || bpp >= row_bytes) return;
        if (bpp == 3u) {
            const hn::FixedTag<uint8_t, 4> d4;
            const hn::FixedTag<uint32_t, 1> du32;
            size_t i = 3u;
            if (7u <= row_bytes) {
                auto prev_px = hn::LoadU(d4, curr);
                for (; i + 4u <= row_bytes; i += 3u) {
                    prev_px = hn::Add(hn::LoadU(d4, curr + i), prev_px);
                    Store3Bytes(curr + i, hn::GetLane(hn::BitCast(du32, prev_px)));
                }
            }
            for (; i < row_bytes; ++i) {
                curr[i] = static_cast<uint8_t>(curr[i] + curr[i - 3u]);
            }
            return;
        }
        if (bpp == 4u) {
            const hn::FixedTag<uint8_t, 4> d4;
            size_t i = 4u;
            if (8u <= row_bytes) {
                auto prev_px = hn::LoadU(d4, curr);
                for (; i + 4u <= row_bytes; i += 4u) {
                    prev_px = hn::Add(hn::LoadU(d4, curr + i), prev_px);
                    hn::StoreU(prev_px, d4, curr + i);
                }
            }
            for (; i < row_bytes; ++i) {
                curr[i] = static_cast<uint8_t>(curr[i] + curr[i - 4u]);
            }
            return;
        }
        if (bpp == 6u) {
            const hn::FixedTag<uint8_t, 8> d8f;
            const hn::FixedTag<uint64_t, 1> du64;
            size_t i = 6u;
            if (14u <= row_bytes) {
                auto prev_px = hn::LoadU(d8f, curr);
                for (; i + 8u <= row_bytes; i += 6u) {
                    prev_px = hn::Add(hn::LoadU(d8f, curr + i), prev_px);
                    Store6Bytes(curr + i, hn::GetLane(hn::BitCast(du64, prev_px)));
                }
            }
            for (; i < row_bytes; ++i) {
                curr[i] = static_cast<uint8_t>(curr[i] + curr[i - 6u]);
            }
            return;
        }
        if (bpp == 8u) {
            const hn::FixedTag<uint8_t, 8> d8f;
            size_t i = 8u;
            if (16u <= row_bytes) {
                auto prev_px = hn::LoadU(d8f, curr);
                for (; i + 8u <= row_bytes; i += 8u) {
                    prev_px = hn::Add(hn::LoadU(d8f, curr + i), prev_px);
                    hn::StoreU(prev_px, d8f, curr + i);
                }
            }
            for (; i < row_bytes; ++i) {
                curr[i] = static_cast<uint8_t>(curr[i] + curr[i - 8u]);
            }
            return;
        }
        for (size_t i = bpp; i < row_bytes; ++i) {
            curr[i] = static_cast<uint8_t>(curr[i] + curr[i - bpp]);
        }
        return;
    }

    if (filter_type == 3u) { // Average
        if (!prev) {
            for (size_t i = bpp; i < row_bytes; ++i) {
                curr[i] = static_cast<uint8_t>(curr[i] + (curr[i - bpp] >> 1));
            }
            return;
        }
        const size_t first = std::min<size_t>(bpp, row_bytes);
        for (size_t i = 0; i < first; ++i) {
            curr[i] = static_cast<uint8_t>(curr[i] + (prev[i] >> 1));
        }
        if (bpp == 3u || bpp == 4u) {
            const hn::FixedTag<uint8_t, 4> d4;
            const hn::FixedTag<uint16_t, 4> d16;
            const hn::FixedTag<uint32_t, 1> du32;
            size_t i = bpp;
            if (bpp + 4u <= row_bytes) {
                auto left = hn::LoadU(d4, curr);
                if (bpp == 3u) {
                    for (; i + 4u <= row_bytes; i += 3u) {
                        const auto up = hn::LoadU(d4, prev + i);
                        const auto sum = hn::Add(hn::PromoteTo(d16, left), hn::PromoteTo(d16, up));
                        left = hn::Add(hn::LoadU(d4, curr + i), hn::DemoteTo(d4, hn::ShiftRight<1>(sum)));
                        Store3Bytes(curr + i, hn::GetLane(hn::BitCast(du32, left)));
                    }
                } else {
                    for (; i + 4u <= row_bytes; i += 4u) {
                        const auto up = hn::LoadU(d4, prev + i);
                        const auto sum = hn::Add(hn::PromoteTo(d16, left), hn::PromoteTo(d16, up));
                        left = hn::Add(hn::LoadU(d4, curr + i), hn::DemoteTo(d4, hn::ShiftRight<1>(sum)));
                        hn::StoreU(left, d4, curr + i);
                    }
                }
            }
            for (; i < row_bytes; ++i) {
                curr[i] = static_cast<uint8_t>(
                    curr[i] + ((static_cast<unsigned>(curr[i - bpp]) + prev[i]) >> 1));
            }
            return;
        }
        for (size_t i = bpp; i < row_bytes; ++i) {
            curr[i] = static_cast<uint8_t>(
                curr[i] + ((static_cast<unsigned>(curr[i - bpp]) + prev[i]) >> 1));
        }
        return;
    }

    if (filter_type == 4u) { // Paeth
        if (!prev) {
            for (size_t i = bpp; i < row_bytes; ++i) {
                curr[i] = static_cast<uint8_t>(curr[i] + curr[i - bpp]);
            }
            return;
        }
        const size_t first = std::min<size_t>(bpp, row_bytes);
        for (size_t i = 0; i < first; ++i) {
            curr[i] = static_cast<uint8_t>(curr[i] + prev[i]);
        }
        if (bpp == 3u || bpp == 4u) {
            const hn::FixedTag<uint8_t, 4> d4;
            const hn::FixedTag<int16_t, 4> di16;
            const hn::FixedTag<uint32_t, 1> du32;
            const auto mask_ff = hn::Set(di16, static_cast<int16_t>(0xFF));
            size_t i = bpp;
            if (bpp + 4u <= row_bytes) {
                auto a = hn::PromoteTo(di16, hn::LoadU(d4, curr));
                auto c = hn::PromoteTo(di16, hn::LoadU(d4, prev));
                auto step = [&](size_t off) HWY_ATTR {
                    const auto b = hn::PromoteTo(di16, hn::LoadU(d4, prev + off));
                    const auto pa = hn::Abs(hn::Sub(b, c));
                    const auto pb = hn::Abs(hn::Sub(a, c));
                    const auto pc = hn::Abs(hn::Sub(hn::Add(a, b), hn::Add(c, c)));
                    const auto use_a = hn::And(hn::Le(pa, pb), hn::Le(pa, pc));
                    const auto use_b = hn::Le(pb, pc);
                    const auto pred = hn::IfThenElse(use_a, a, hn::IfThenElse(use_b, b, c));
                    a = hn::And(hn::Add(hn::PromoteTo(di16, hn::LoadU(d4, curr + off)), pred), mask_ff);
                    c = b;
                    return hn::DemoteTo(d4, a);
                };
                if (bpp == 3u) {
                    for (; i + 4u <= row_bytes; i += 3u) {
                        Store3Bytes(curr + i, hn::GetLane(hn::BitCast(du32, step(i))));
                    }
                } else {
                    for (; i + 4u <= row_bytes; i += 4u) {
                        hn::StoreU(step(i), d4, curr + i);
                    }
                }
            }
            for (; i < row_bytes; ++i) {
                curr[i] = static_cast<uint8_t>(
                    curr[i] + detail::PaethScalar(curr[i - bpp], prev[i], prev[i - bpp]));
            }
            return;
        }
        if (bpp == 6u || bpp == 8u) {
            const hn::FixedTag<uint8_t, 8> d8f;
            const hn::FixedTag<int16_t, 8> di16;
            const hn::FixedTag<uint64_t, 1> du64;
            const auto mask_ff = hn::Set(di16, static_cast<int16_t>(0xFF));
            size_t i = bpp;
            if (bpp + 8u <= row_bytes) {
                auto a = hn::PromoteTo(di16, hn::LoadU(d8f, curr));
                auto c = hn::PromoteTo(di16, hn::LoadU(d8f, prev));
                auto step = [&](size_t off) HWY_ATTR {
                    const auto b = hn::PromoteTo(di16, hn::LoadU(d8f, prev + off));
                    const auto pa = hn::Abs(hn::Sub(b, c));
                    const auto pb = hn::Abs(hn::Sub(a, c));
                    const auto pc = hn::Abs(hn::Sub(hn::Add(a, b), hn::Add(c, c)));
                    const auto use_a = hn::And(hn::Le(pa, pb), hn::Le(pa, pc));
                    const auto use_b = hn::Le(pb, pc);
                    const auto pred = hn::IfThenElse(use_a, a, hn::IfThenElse(use_b, b, c));
                    a = hn::And(hn::Add(hn::PromoteTo(di16, hn::LoadU(d8f, curr + off)), pred), mask_ff);
                    c = b;
                    return hn::DemoteTo(d8f, a);
                };
                if (bpp == 6u) {
                    for (; i + 8u <= row_bytes; i += 6u) {
                        Store6Bytes(curr + i, hn::GetLane(hn::BitCast(du64, step(i))));
                    }
                } else {
                    for (; i + 8u <= row_bytes; i += 8u) {
                        hn::StoreU(step(i), d8f, curr + i);
                    }
                }
            }
            for (; i < row_bytes; ++i) {
                curr[i] = static_cast<uint8_t>(
                    curr[i] + detail::PaethScalar(curr[i - bpp], prev[i], prev[i - bpp]));
            }
            return;
        }
        for (size_t i = bpp; i < row_bytes; ++i) {
            curr[i] = static_cast<uint8_t>(
                curr[i] + detail::PaethScalar(curr[i - bpp], prev[i], prev[i - bpp]));
        }
    }
}

void ConvertRgb24ToBgraRowImpl(const uint8_t* src, uint8_t* dst, uint32_t width) {
    if (!src || !dst || width == 0u) return;
    const hn::ScalableTag<uint8_t> d8;
    const size_t N = hn::Lanes(d8);
    const auto v255 = hn::Set(d8, static_cast<uint8_t>(255u));

    size_t x = 0;
    for (; x + N <= width; x += N) {
        hn::Vec<decltype(d8)> vr, vg, vb;
        hn::LoadInterleaved3(d8, src + x * 3u, vr, vg, vb);
        hn::StoreInterleaved4(vb, vg, vr, v255, d8, dst + x * 4u);
    }
    for (; x < width; ++x) {
        dst[x * 4u + 0u] = src[x * 3u + 2u];
        dst[x * 4u + 1u] = src[x * 3u + 1u];
        dst[x * 4u + 2u] = src[x * 3u + 0u];
        dst[x * 4u + 3u] = 255u;
    }
}

void ConvertRgb16ToBgraRowImpl(const uint8_t* src, uint8_t* dst, uint32_t width,
                               bool is_little_endian) {
    if (!src || !dst || width == 0u) return;
    const hn::ScalableTag<uint16_t> d16;
    const hn::Repartition<uint8_t, decltype(d16)> d8;
    const hn::Half<decltype(d8)> d8h;
    const size_t N16 = hn::Lanes(d16);
    const auto v255 = hn::Set(d8h, static_cast<uint8_t>(255u));

    size_t x = 0;
    const auto* src16 = reinterpret_cast<const uint16_t*>(src);
    for (; x + N16 <= width; x += N16) {
        hn::Vec<decltype(d16)> r16, g16, b16;
        hn::LoadInterleaved3(d16, src16 + x * 3u, r16, g16, b16);
        hn::Vec<decltype(d8h)> r8, g8, b8;
        if (is_little_endian) {
            r8 = hn::TruncateTo(d8h, hn::ShiftRight<8>(r16));
            g8 = hn::TruncateTo(d8h, hn::ShiftRight<8>(g16));
            b8 = hn::TruncateTo(d8h, hn::ShiftRight<8>(b16));
        } else {
            // Big-endian bytes [hi, lo] loaded as LE uint16 have hi in low byte.
            r8 = hn::TruncateTo(d8h, r16);
            g8 = hn::TruncateTo(d8h, g16);
            b8 = hn::TruncateTo(d8h, b16);
        }
        hn::StoreInterleaved4(b8, g8, r8, v255, d8h, dst + x * 4u);
    }
    const size_t hi_off = is_little_endian ? 1u : 0u;
    for (; x < width; ++x) {
        const uint8_t* p = src + x * 6u;
        dst[x * 4u + 0u] = p[4u + hi_off];
        dst[x * 4u + 1u] = p[2u + hi_off];
        dst[x * 4u + 2u] = p[0u + hi_off];
        dst[x * 4u + 3u] = 255u;
    }
}

void ConvertRgba16ToBgraRowImpl(const uint8_t* src, uint8_t* dst, uint32_t width,
                                bool is_little_endian) {
    if (!src || !dst || width == 0u) return;
    const hn::ScalableTag<uint16_t> d16;
    const hn::Repartition<uint8_t, decltype(d16)> d8;
    const hn::Half<decltype(d8)> d8h;
    const size_t N16 = hn::Lanes(d16);

    size_t x = 0;
    const auto* src16 = reinterpret_cast<const uint16_t*>(src);
    for (; x + N16 <= width; x += N16) {
        hn::Vec<decltype(d16)> r16, g16, b16, a16;
        hn::LoadInterleaved4(d16, src16 + x * 4u, r16, g16, b16, a16);
        hn::Vec<decltype(d8h)> r8, g8, b8, a8;
        if (is_little_endian) {
            r8 = hn::TruncateTo(d8h, hn::ShiftRight<8>(r16));
            g8 = hn::TruncateTo(d8h, hn::ShiftRight<8>(g16));
            b8 = hn::TruncateTo(d8h, hn::ShiftRight<8>(b16));
            a8 = hn::TruncateTo(d8h, hn::ShiftRight<8>(a16));
        } else {
            r8 = hn::TruncateTo(d8h, r16);
            g8 = hn::TruncateTo(d8h, g16);
            b8 = hn::TruncateTo(d8h, b16);
            a8 = hn::TruncateTo(d8h, a16);
        }
        hn::StoreInterleaved4(b8, g8, r8, a8, d8h, dst + x * 4u);
    }
    const size_t hi_off = is_little_endian ? 1u : 0u;
    for (; x < width; ++x) {
        const uint8_t* p = src + x * 8u;
        dst[x * 4u + 0u] = p[4u + hi_off];
        dst[x * 4u + 1u] = p[2u + hi_off];
        dst[x * 4u + 2u] = p[0u + hi_off];
        dst[x * 4u + 3u] = p[6u + hi_off];
    }
}

void SwizzleRgbaToBgraInPlaceImpl(uint8_t* data, size_t pixel_count) {
    if (!data || pixel_count == 0u) return;
    const hn::ScalableTag<uint8_t> d8;
    const size_t N = hn::Lanes(d8);

    size_t i = 0;
    for (; i + N <= pixel_count; i += N) {
        hn::Vec<decltype(d8)> vr, vg, vb, va;
        hn::LoadInterleaved4(d8, data + i * 4u, vr, vg, vb, va);
        hn::StoreInterleaved4(vb, vg, vr, va, d8, data + i * 4u);
    }
    for (; i < pixel_count; ++i) {
        std::swap(data[i * 4u + 0u], data[i * 4u + 2u]);
    }
}

void SwizzleRgbaToBgraRowImpl(const uint8_t* src, uint8_t* dst, uint32_t width) {
    if (!src || !dst || width == 0u) return;
    const hn::ScalableTag<uint8_t> d8;
    const size_t N = hn::Lanes(d8);

    size_t i = 0;
    for (; i + N <= width; i += N) {
        hn::Vec<decltype(d8)> vr, vg, vb, va;
        hn::LoadInterleaved4(d8, src + i * 4u, vr, vg, vb, va);
        hn::StoreInterleaved4(vb, vg, vr, va, d8, dst + i * 4u);
    }
    for (; i < width; ++i) {
        dst[i * 4u + 0u] = src[i * 4u + 2u];
        dst[i * 4u + 1u] = src[i * 4u + 1u];
        dst[i * 4u + 2u] = src[i * 4u + 0u];
        dst[i * 4u + 3u] = src[i * 4u + 3u];
    }
}

void PremultiplyBgraInPlaceImpl(uint8_t* data, uint32_t width, uint32_t height,
                                uint32_t stride) {
    if (!data || width == 0u || height == 0u) return;
    const hn::ScalableTag<uint8_t> d8;
    const hn::Half<decltype(d8)> d8h;
    const hn::ScalableTag<uint16_t> d16;
    const size_t N = hn::Lanes(d8);
    const auto v127 = hn::Set(d16, static_cast<uint16_t>(127u));

    auto pm16 = [&](auto c16, auto a16) {
        const auto t = hn::Add(hn::Mul(c16, a16), v127);
        return hn::ShiftRight<8>(hn::Add(t, hn::ShiftRight<8>(t)));
    };

    for (uint32_t y = 0; y < height; ++y) {
        uint8_t* row = data + static_cast<size_t>(y) * stride;
        size_t x = 0;
        for (; x + N <= width; x += N) {
            hn::Vec<decltype(d8)> vb, vg, vr, va;
            hn::LoadInterleaved4(d8, row + x * 4u, vb, vg, vr, va);
            const auto alo = hn::PromoteTo(d16, hn::LowerHalf(d8h, va));
            const auto ahi = hn::PromoteTo(d16, hn::UpperHalf(d8h, va));
            const auto blo = hn::DemoteTo(d8h, pm16(hn::PromoteTo(d16, hn::LowerHalf(d8h, vb)), alo));
            const auto bhi = hn::DemoteTo(d8h, pm16(hn::PromoteTo(d16, hn::UpperHalf(d8h, vb)), ahi));
            const auto glo = hn::DemoteTo(d8h, pm16(hn::PromoteTo(d16, hn::LowerHalf(d8h, vg)), alo));
            const auto ghi = hn::DemoteTo(d8h, pm16(hn::PromoteTo(d16, hn::UpperHalf(d8h, vg)), ahi));
            const auto rlo = hn::DemoteTo(d8h, pm16(hn::PromoteTo(d16, hn::LowerHalf(d8h, vr)), alo));
            const auto rhi = hn::DemoteTo(d8h, pm16(hn::PromoteTo(d16, hn::UpperHalf(d8h, vr)), ahi));
            hn::StoreInterleaved4(hn::Combine(d8, bhi, blo), hn::Combine(d8, ghi, glo),
                                  hn::Combine(d8, rhi, rlo), va, d8, row + x * 4u);
        }
        for (; x < width; ++x) {
            uint8_t* px = row + x * 4u;
            const uint32_t a = px[3];
            px[0] = static_cast<uint8_t>((px[0] * a + 127u) / 255u);
            px[1] = static_cast<uint8_t>((px[1] * a + 127u) / 255u);
            px[2] = static_cast<uint8_t>((px[2] * a + 127u) / 255u);
        }
    }
}

void Pack16To8Impl(const uint16_t* src, uint8_t* dst, size_t sample_count) {
    if (!src || !dst || sample_count == 0u) return;
    const hn::ScalableTag<uint16_t> d16;
    const hn::Repartition<uint8_t, decltype(d16)> d8;
    const hn::Half<decltype(d8)> d8h;
    const size_t N16 = hn::Lanes(d16);

    size_t i = 0;
    for (; i + N16 <= sample_count; i += N16) {
        const auto v = hn::LoadU(d16, src + i);
        hn::StoreU(hn::TruncateTo(d8h, hn::ShiftRight<8>(v)), d8h, dst + i);
    }
    for (; i < sample_count; ++i) {
        dst[i] = static_cast<uint8_t>(src[i] >> 8);
    }
}

void ResizeBilinearBgraImpl(const uint8_t* src, uint32_t src_w, uint32_t src_h, uint32_t src_stride,
                            uint8_t* dst, uint32_t dst_w, uint32_t dst_h, uint32_t dst_stride) {
    if (!src || !dst || src_w == 0u || src_h == 0u || dst_w == 0u || dst_h == 0u) return;

    std::vector<detail::BilinearCoeff> x_lut(dst_w);
    const double sx_scale = static_cast<double>(src_w) / static_cast<double>(dst_w);
    const double sy_scale = static_cast<double>(src_h) / static_cast<double>(dst_h);

    for (uint32_t dx = 0; dx < dst_w; ++dx) {
        const double fx = (static_cast<double>(dx) + 0.5) * sx_scale - 0.5;
        const double clamped = std::clamp(fx, 0.0, static_cast<double>(src_w - 1u));
        const uint32_t i0 = static_cast<uint32_t>(clamped);
        const uint32_t i1 = std::min(i0 + 1u, src_w - 1u);
        const uint16_t w1 = static_cast<uint16_t>((clamped - static_cast<double>(i0)) * 256.0 + 0.5);
        x_lut[dx] = detail::BilinearCoeff{i0, i1, static_cast<uint16_t>(256u - w1), w1};
    }

    for (uint32_t dy = 0; dy < dst_h; ++dy) {
        const double fy = (static_cast<double>(dy) + 0.5) * sy_scale - 0.5;
        const double clamped = std::clamp(fy, 0.0, static_cast<double>(src_h - 1u));
        const uint32_t y0 = static_cast<uint32_t>(clamped);
        const uint32_t y1 = std::min(y0 + 1u, src_h - 1u);
        const uint32_t wy1 = static_cast<uint32_t>((clamped - static_cast<double>(y0)) * 256.0 + 0.5);
        const uint32_t wy0 = 256u - wy1;

        const uint8_t* r0 = src + static_cast<size_t>(y0) * src_stride;
        const uint8_t* r1 = src + static_cast<size_t>(y1) * src_stride;
        uint8_t* out = dst + static_cast<size_t>(dy) * dst_stride;

        for (uint32_t dx = 0; dx < dst_w; ++dx) {
            const auto& cx = x_lut[dx];
            const uint8_t* p00 = r0 + static_cast<size_t>(cx.i0) * 4u;
            const uint8_t* p01 = r0 + static_cast<size_t>(cx.i1) * 4u;
            const uint8_t* p10 = r1 + static_cast<size_t>(cx.i0) * 4u;
            const uint8_t* p11 = r1 + static_cast<size_t>(cx.i1) * 4u;
            for (int c = 0; c < 4; ++c) {
                const uint32_t top = p00[c] * cx.w0 + p01[c] * cx.w1;
                const uint32_t bot = p10[c] * cx.w0 + p11[c] * cx.w1;
                out[dx * 4u + static_cast<uint32_t>(c)] =
                    static_cast<uint8_t>((top * wy0 + bot * wy1 + 32768u) >> 16);
            }
        }
    }
}

const char* GetActiveTargetNameImpl() {
    return hwy::TargetName(HWY_TARGET);
}

} // namespace HWY_NAMESPACE
} // namespace qv::codecs::simd
HWY_AFTER_NAMESPACE();

#if HWY_ONCE
namespace qv::codecs::simd {

HWY_EXPORT(PngUnfilterRowImpl);
HWY_EXPORT(ConvertRgb24ToBgraRowImpl);
HWY_EXPORT(ConvertRgb16ToBgraRowImpl);
HWY_EXPORT(ConvertRgba16ToBgraRowImpl);
HWY_EXPORT(SwizzleRgbaToBgraInPlaceImpl);
HWY_EXPORT(SwizzleRgbaToBgraRowImpl);
HWY_EXPORT(PremultiplyBgraInPlaceImpl);
HWY_EXPORT(Pack16To8Impl);
HWY_EXPORT(ResizeBilinearBgraImpl);
HWY_EXPORT(GetActiveTargetNameImpl);

const char* GetActiveTargetName() noexcept {
    return HWY_DYNAMIC_DISPATCH(GetActiveTargetNameImpl)();
}

void PngUnfilterRow(uint8_t filter_type, uint8_t* curr, const uint8_t* prev,
                    size_t row_bytes, uint32_t bpp) noexcept {
    HWY_DYNAMIC_DISPATCH(PngUnfilterRowImpl)(filter_type, curr, prev, row_bytes, bpp);
}

void ConvertRgb24ToBgraRow(const uint8_t* src, uint8_t* dst, uint32_t width) noexcept {
    HWY_DYNAMIC_DISPATCH(ConvertRgb24ToBgraRowImpl)(src, dst, width);
}

void ConvertRgb16ToBgraRow(const uint8_t* src, uint8_t* dst, uint32_t width,
                           bool is_little_endian) noexcept {
    HWY_DYNAMIC_DISPATCH(ConvertRgb16ToBgraRowImpl)(src, dst, width, is_little_endian);
}

void ConvertRgba16ToBgraRow(const uint8_t* src, uint8_t* dst, uint32_t width,
                            bool is_little_endian) noexcept {
    HWY_DYNAMIC_DISPATCH(ConvertRgba16ToBgraRowImpl)(src, dst, width, is_little_endian);
}

void SwizzleRgbaToBgraInPlace(uint8_t* data, size_t pixel_count) noexcept {
    HWY_DYNAMIC_DISPATCH(SwizzleRgbaToBgraInPlaceImpl)(data, pixel_count);
}

void SwizzleRgbaToBgraRow(const uint8_t* src, uint8_t* dst, uint32_t width) noexcept {
    HWY_DYNAMIC_DISPATCH(SwizzleRgbaToBgraRowImpl)(src, dst, width);
}

void PremultiplyBgraInPlace(uint8_t* data, uint32_t width, uint32_t height,
                            uint32_t stride) noexcept {
    HWY_DYNAMIC_DISPATCH(PremultiplyBgraInPlaceImpl)(data, width, height, stride);
}

void Pack16To8(const uint16_t* src, uint8_t* dst, size_t sample_count) noexcept {
    HWY_DYNAMIC_DISPATCH(Pack16To8Impl)(src, dst, sample_count);
}

void ResizeBilinearBgra(const uint8_t* src, uint32_t src_w, uint32_t src_h, uint32_t src_stride,
                        uint8_t* dst, uint32_t dst_w, uint32_t dst_h, uint32_t dst_stride) noexcept {
    HWY_DYNAMIC_DISPATCH(ResizeBilinearBgraImpl)(src, src_w, src_h, src_stride, dst, dst_w, dst_h, dst_stride);
}

} // namespace qv::codecs::simd
#endif
