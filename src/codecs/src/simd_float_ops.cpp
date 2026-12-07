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
#define HWY_TARGET_INCLUDE "simd_float_ops.cpp"
#include <hwy/foreach_target.h>
#include <hwy/highway.h>

#include "qv_codecs/simd_pixel_ops.h"
#include <algorithm>
#include <cmath>
#include <cstring>

#ifndef QV_SIMD_FLOAT_SCALAR_HELPERS
#define QV_SIMD_FLOAT_SCALAR_HELPERS
namespace qv::codecs::simd::detail {

inline uint16_t FloatToHalfScalar(float f) noexcept {
    uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const int32_t exp = static_cast<int32_t>((bits >> 23) & 0xFFu) - 127;
    uint32_t mant = bits & 0x007FFFFFu;

    if (exp == 128) { // Inf or NaN
        if (mant != 0u) return static_cast<uint16_t>(sign | 0x7E00u);
        return static_cast<uint16_t>(sign | 0x7C00u);
    }
    if (exp > 15) {
        return static_cast<uint16_t>(sign | 0x7BFFu); // Clamp to finite max 65504
    }
    if (exp < -14) {
        if (exp < -24) return static_cast<uint16_t>(sign);
        mant |= 0x00800000u;
        const uint32_t shift = static_cast<uint32_t>(-14 - exp);
        return static_cast<uint16_t>(sign | (mant >> (shift + 13u)));
    }
    const uint32_t hexp = static_cast<uint32_t>(exp + 15) << 10;
    return static_cast<uint16_t>(sign | hexp | ((mant + 0x00001000u) >> 13));
}

inline uint8_t LinearToSrgb8Scalar(float v) noexcept {
    if (!std::isfinite(v) || v <= 0.0f) return 0u;
    if (v >= 1.0f) return 255u;
    const float s = (v <= 0.0031308f) ? (v * 12.92f) : (1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f);
    return static_cast<uint8_t>(std::clamp(s, 0.0f, 1.0f) * 255.0f + 0.5f);
}

inline float SanitizeRgbScalar(float v) noexcept {
    if (std::isnan(v)) return 0.0f;
    if (std::isinf(v)) return (v > 0.0f) ? 65504.0f : -65504.0f;
    return std::clamp(v, -65504.0f, 65504.0f);
}

inline float SanitizeAlphaScalar(float a) noexcept {
    if (std::isnan(a)) return 1.0f;
    return std::clamp(a, 0.0f, 1.0f);
}

} // namespace qv::codecs::simd::detail
#endif

HWY_BEFORE_NAMESPACE();
namespace qv::codecs::simd {
namespace HWY_NAMESPACE {

namespace hn = hwy::HWY_NAMESPACE;

void SanitizeRgba32FImpl(float* rgba, size_t pixel_count) {
    if (!rgba || pixel_count == 0u) return;
    const hn::ScalableTag<float> df;
    const size_t N = hn::Lanes(df);
    const auto vzero = hn::Zero(df);
    const auto vone = hn::Set(df, 1.0f);
    const auto vmax = hn::Set(df, 65504.0f);
    const auto vmin = hn::Set(df, -65504.0f);

    auto sanitize_rgb = [&](auto v) {
        const auto is_nan = hn::IsNaN(v);
        const auto cleaned = hn::IfThenElse(is_nan, vzero, v);
        return hn::Clamp(cleaned, vmin, vmax);
    };

    size_t i = 0;
    for (; i + N <= pixel_count; i += N) {
        hn::Vec<decltype(df)> vr, vg, vb, va;
        hn::LoadInterleaved4(df, rgba + i * 4u, vr, vg, vb, va);
        vr = sanitize_rgb(vr);
        vg = sanitize_rgb(vg);
        vb = sanitize_rgb(vb);
        va = hn::Clamp(hn::IfThenElse(hn::IsNaN(va), vone, va), vzero, vone);
        hn::StoreInterleaved4(vr, vg, vb, va, df, rgba + i * 4u);
    }
    for (; i < pixel_count; ++i) {
        float* p = rgba + i * 4u;
        p[0] = detail::SanitizeRgbScalar(p[0]);
        p[1] = detail::SanitizeRgbScalar(p[1]);
        p[2] = detail::SanitizeRgbScalar(p[2]);
        p[3] = detail::SanitizeAlphaScalar(p[3]);
    }
}

float FindPeakLuminanceFloatImpl(const float* rgba, size_t pixel_count) {
    if (!rgba || pixel_count == 0u) return 0.0f;
    const hn::ScalableTag<float> df;
    const size_t N = hn::Lanes(df);
    const auto wr = hn::Set(df, 0.2627f);
    const auto wg = hn::Set(df, 0.6780f);
    const auto wb = hn::Set(df, 0.0593f);
    const auto vzero = hn::Zero(df);
    auto vmax = vzero;

    size_t i = 0;
    for (; i + N <= pixel_count; i += N) {
        hn::Vec<decltype(df)> vr, vg, vb, va;
        hn::LoadInterleaved4(df, rgba + i * 4u, vr, vg, vb, va);
        (void)va;
        const auto lum = hn::MulAdd(wr, vr, hn::MulAdd(wg, vg, hn::Mul(wb, vb)));
        const auto finite = hn::And(hn::IsFinite(lum), hn::Gt(lum, vzero));
        vmax = hn::Max(vmax, hn::IfThenElseZero(finite, lum));
    }

    float peak = hn::ReduceMax(df, vmax);
    for (; i < pixel_count; ++i) {
        const float* p = rgba + i * 4u;
        const float lum = 0.2627f * p[0] + 0.6780f * p[1] + 0.0593f * p[2];
        if (std::isfinite(lum) && lum > peak) {
            peak = lum;
        }
    }
    return peak;
}

void ConvertLinearRgba32FToBgra8Impl(const float* src_rgba, uint32_t src_stride_floats,
                                     uint8_t* dst_bgra, uint32_t dst_stride_bytes,
                                     uint32_t width, uint32_t height, float exposure) {
    if (!src_rgba || !dst_bgra || width == 0u || height == 0u) return;
    for (uint32_t y = 0; y < height; ++y) {
        const float* srow = src_rgba + static_cast<size_t>(y) * src_stride_floats;
        uint8_t* drow = dst_bgra + static_cast<size_t>(y) * dst_stride_bytes;
        for (uint32_t x = 0; x < width; ++x) {
            const float* p = srow + static_cast<size_t>(x) * 4u;
            drow[x * 4u + 0u] = detail::LinearToSrgb8Scalar(p[2] * exposure);
            drow[x * 4u + 1u] = detail::LinearToSrgb8Scalar(p[1] * exposure);
            drow[x * 4u + 2u] = detail::LinearToSrgb8Scalar(p[0] * exposure);
            drow[x * 4u + 3u] = static_cast<uint8_t>(detail::SanitizeAlphaScalar(p[3]) * 255.0f + 0.5f);
        }
    }
}

void ConvertRgba32FToRgba16FImpl(const float* src_rgba, uint16_t* dst_rgba16f,
                                 size_t pixel_count) {
    if (!src_rgba || !dst_rgba16f || pixel_count == 0u) return;
    const size_t total = pixel_count * 4u;
    for (size_t i = 0; i < total; ++i) {
        dst_rgba16f[i] = detail::FloatToHalfScalar(src_rgba[i]);
    }
}

} // namespace HWY_NAMESPACE
} // namespace qv::codecs::simd
HWY_AFTER_NAMESPACE();

#if HWY_ONCE
namespace qv::codecs::simd {

HWY_EXPORT(SanitizeRgba32FImpl);
HWY_EXPORT(FindPeakLuminanceFloatImpl);
HWY_EXPORT(ConvertLinearRgba32FToBgra8Impl);
HWY_EXPORT(ConvertRgba32FToRgba16FImpl);

void SanitizeRgba32F(float* rgba, size_t pixel_count) noexcept {
    HWY_DYNAMIC_DISPATCH(SanitizeRgba32FImpl)(rgba, pixel_count);
}

float FindPeakLuminanceFloat(const float* rgba, size_t pixel_count) noexcept {
    return HWY_DYNAMIC_DISPATCH(FindPeakLuminanceFloatImpl)(rgba, pixel_count);
}

void ConvertLinearRgba32FToBgra8(const float* src_rgba, uint32_t src_stride_floats,
                                 uint8_t* dst_bgra, uint32_t dst_stride_bytes,
                                 uint32_t width, uint32_t height, float exposure) noexcept {
    HWY_DYNAMIC_DISPATCH(ConvertLinearRgba32FToBgra8Impl)(
        src_rgba, src_stride_floats, dst_bgra, dst_stride_bytes, width, height, exposure);
}

void ConvertRgba32FToRgba16F(const float* src_rgba, uint16_t* dst_rgba16f,
                             size_t pixel_count) noexcept {
    HWY_DYNAMIC_DISPATCH(ConvertRgba32FToRgba16FImpl)(src_rgba, dst_rgba16f, pixel_count);
}

} // namespace qv::codecs::simd
#endif
