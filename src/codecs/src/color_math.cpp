#include "qv_codecs/color_math.h"
#include "qv_codecs/color_pipeline.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace qv::codecs {

namespace {

constexpr float kFp16MaxFinite = 65504.0f;
constexpr float kPqM1 = 2610.0f / 16384.0f;
constexpr float kPqM2 = (2523.0f / 4096.0f) * 128.0f;
constexpr float kPqC1 = 3424.0f / 4096.0f;
constexpr float kPqC2 = (2413.0f / 4096.0f) * 32.0f;
constexpr float kPqC3 = (2392.0f / 4096.0f) * 32.0f;

inline bool IsFiniteFast(float v) noexcept {
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return (bits & 0x7F800000u) != 0x7F800000u;
}

inline bool IsHalfFinite(uint16_t h) noexcept {
    return (h & 0x7C00u) != 0x7C00u;
}

inline float ComputeBt2020Luma(float r, float g, float b) noexcept {
    return 0.2627f * r + 0.6780f * g + 0.0593f * b;
}

inline float HlgOotfScRgb(float r, float g, float b) noexcept {
    const float ys = std::max(0.0f, ComputeBt2020Luma(r, g, b));
    if (!(ys > 0.0f)) return 0.0f;
    return ys * std::pow(ys, 0.2f) * 12.5f;
}

} // namespace

ColorMatrix3 MultiplyColorMatrices(const ColorMatrix3& a, const ColorMatrix3& b) noexcept {
    ColorMatrix3 out{};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            out.m[r][c] = a.m[r][0] * b.m[0][c] +
                          a.m[r][1] * b.m[1][c] +
                          a.m[r][2] * b.m[2][c];
        }
    }
    return out;
}

bool InvertColorMatrix(const ColorMatrix3& m, ColorMatrix3& out_inverse) noexcept {
    const float a = m.m[0][0], b = m.m[0][1], c = m.m[0][2];
    const float d = m.m[1][0], e = m.m[1][1], f = m.m[1][2];
    const float g = m.m[2][0], h = m.m[2][1], i = m.m[2][2];

    const float A = e * i - f * h;
    const float B = -(d * i - f * g);
    const float C = d * h - e * g;
    const float D = -(b * i - c * h);
    const float E = a * i - c * g;
    const float F = -(a * h - b * g);
    const float G = b * f - c * e;
    const float H = -(a * f - c * d);
    const float I = a * e - b * d;

    const float det = a * A + b * B + c * C;
    if (!IsFiniteFast(det) || std::fabs(det) < 1e-8f) {
        return false;
    }
    const float inv = 1.0f / det;
    out_inverse = {{{A * inv, D * inv, G * inv},
                    {B * inv, E * inv, H * inv},
                    {C * inv, F * inv, I * inv}}};
    return true;
}

bool BuildRgbToXyzMatrix(ChromaticityPoint red, ChromaticityPoint green,
                         ChromaticityPoint blue, ChromaticityPoint white,
                         ColorMatrix3& out_matrix) noexcept {
    if (red.x <= 0.0f || red.y <= 0.0f || green.x <= 0.0f || green.y <= 0.0f ||
        blue.x <= 0.0f || blue.y <= 0.0f || white.x <= 0.0f || white.y <= 0.0f) {
        return false;
    }
    const ColorMatrix3 prim = {{
        {red.x / red.y, green.x / green.y, blue.x / blue.y},
        {1.0f, 1.0f, 1.0f},
        {(1.0f - red.x - red.y) / red.y,
         (1.0f - green.x - green.y) / green.y,
         (1.0f - blue.x - blue.y) / blue.y},
    }};
    ColorMatrix3 inv{};
    if (!InvertColorMatrix(prim, inv)) return false;

    const float wx = white.x / white.y;
    const float wy = 1.0f;
    const float wz = (1.0f - white.x - white.y) / white.y;
    const float sr = inv.m[0][0] * wx + inv.m[0][1] * wy + inv.m[0][2] * wz;
    const float sg = inv.m[1][0] * wx + inv.m[1][1] * wy + inv.m[1][2] * wz;
    const float sb = inv.m[2][0] * wx + inv.m[2][1] * wy + inv.m[2][2] * wz;
    const ColorMatrix3 scales = {{{sr, 0.0f, 0.0f}, {0.0f, sg, 0.0f}, {0.0f, 0.0f, sb}}};
    out_matrix = MultiplyColorMatrices(prim, scales);
    return true;
}

ColorMatrix3 GetRgbToXyzMatrix(qv::core::ColorPrimaries primaries) noexcept {
    switch (primaries) {
    case qv::core::ColorPrimaries::DisplayP3:
        return {{{0.486571f, 0.265668f, 0.198217f},
                 {0.228975f, 0.691739f, 0.079287f},
                 {0.000000f, 0.045113f, 1.043944f}}};
    case qv::core::ColorPrimaries::Rec2020:
        return {{{0.636958f, 0.144617f, 0.168881f},
                 {0.262700f, 0.677998f, 0.059302f},
                 {0.000000f, 0.028073f, 1.060985f}}};
    case qv::core::ColorPrimaries::AdobeRGB:
        return {{{0.576670f, 0.185558f, 0.188229f},
                 {0.297345f, 0.627364f, 0.075291f},
                 {0.027031f, 0.070689f, 0.991338f}}};
    case qv::core::ColorPrimaries::ProPhoto:
        return {{{0.797760f, 0.135185f, 0.031349f},
                 {0.288071f, 0.711844f, 0.000085f},
                 {0.000000f, 0.000000f, 0.825210f}}};
    case qv::core::ColorPrimaries::ACES:
        return {{{0.938327f, -0.004436f, 0.016579f},
                 {0.337391f, 0.729515f, -0.066906f},
                 {0.001171f, -0.003700f, 1.091360f}}};
    case qv::core::ColorPrimaries::SRGB:
    case qv::core::ColorPrimaries::Unknown:
    default:
        return {{{0.412456f, 0.357576f, 0.180438f},
                 {0.212673f, 0.715152f, 0.072175f},
                 {0.019334f, 0.119192f, 0.950304f}}};
    }
}

ColorMatrix3 GetXyzToRgbMatrix(qv::core::ColorPrimaries primaries) noexcept {
    switch (primaries) {
    case qv::core::ColorPrimaries::DisplayP3:
        return {{{2.493497f, -0.931384f, -0.402711f},
                 {-0.829489f, 1.762664f, 0.023625f},
                 {0.035846f, -0.076172f, 0.956885f}}};
    case qv::core::ColorPrimaries::Rec2020:
        return {{{1.716651f, -0.355671f, -0.253366f},
                 {-0.666684f, 1.616481f, 0.015769f},
                 {0.017640f, -0.042771f, 0.942103f}}};
    case qv::core::ColorPrimaries::AdobeRGB:
        return {{{2.041587f, -0.565007f, -0.344731f},
                 {-0.969244f, 1.875968f, 0.041555f},
                 {0.013444f, -0.118362f, 1.015175f}}};
    case qv::core::ColorPrimaries::ProPhoto:
        return {{{1.345943f, -0.255608f, -0.051111f},
                 {-0.544599f, 1.508168f, 0.020536f},
                 {0.000000f, 0.000000f, 1.211812f}}};
    case qv::core::ColorPrimaries::ACES:
        return {{{1.063449f, 0.006387f, -0.015764f},
                 {-0.492089f, 1.368245f, 0.091356f},
                 {-0.002809f, 0.004632f, 0.916615f}}};
    case qv::core::ColorPrimaries::SRGB:
    case qv::core::ColorPrimaries::Unknown:
    default:
        return {{{3.240454f, -1.537138f, -0.498531f},
                 {-0.969266f, 1.876011f, 0.041556f},
                 {0.055643f, -0.204026f, 1.057225f}}};
    }
}

float SanitizeFiniteFloat(float v, float fallback) noexcept {
    if (!IsFiniteFast(v)) return fallback;
    return std::clamp(v, -kFp16MaxFinite, kFp16MaxFinite);
}

float SrgbToLinear(float v) noexcept {
    if (!IsFiniteFast(v) || v <= 0.0f) return 0.0f;
    if (v <= 0.04045f) return v / 12.92f;
    return std::pow((v + 0.055f) / 1.055f, 2.4f);
}

float LinearToSrgb(float v) noexcept {
    if (!IsFiniteFast(v) || v <= 0.0f) return 0.0f;
    if (v >= 1.0f) return 1.0f;
    if (v <= 0.0031308f) return v * 12.92f;
    return 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
}

float PqToLinearScRgb(float v) noexcept {
    if (!IsFiniteFast(v)) return 0.0f;
    v = std::clamp(v, 0.0f, 1.0f);
    if (v <= 0.0f) return 0.0f;
    const float vp = std::pow(v, 1.0f / kPqM2);
    const float num = std::max(0.0f, vp - kPqC1);
    const float den = std::max(1e-12f, kPqC2 - kPqC3 * vp);
    return std::pow(num / den, 1.0f / kPqM1) * 125.0f;
}

float LinearScRgbToPq(float l_scrgb) noexcept {
    if (!IsFiniteFast(l_scrgb) || l_scrgb <= 0.0f) return 0.0f;
    const float norm = std::min(l_scrgb / 125.0f, 1.0f);
    const float lp = std::pow(norm, kPqM1);
    return std::pow((kPqC1 + kPqC2 * lp) / (1.0f + kPqC3 * lp), kPqM2);
}

float HlgInverseOetf(float v) noexcept {
    constexpr float kA = 0.17883277f;
    constexpr float kB = 0.28466892f;
    constexpr float kC = 0.55991073f;
    if (!IsFiniteFast(v)) return 0.0f;
    v = std::clamp(v, 0.0f, 1.0f);
    if (v <= 0.5f) return (v * v) / 3.0f;
    return (std::exp((v - kC) / kA) + kB) / 12.0f;
}

uint16_t FloatToHalf(float f) noexcept {
    uint32_t x = 0;
    std::memcpy(&x, &f, sizeof(x));
    const uint32_t sign = (x >> 16u) & 0x8000u;
    const uint32_t exp = (x >> 23u) & 0xFFu;
    const uint32_t mant = x & 0x007FFFFFu;

    if (exp == 255u) {
        return static_cast<uint16_t>(sign | 0x7C00u | (mant ? 0x0200u : 0u));
    }
    const int32_t unbiased = static_cast<int32_t>(exp) - 127 + 15;
    if (unbiased >= 31) {
        return static_cast<uint16_t>(sign | 0x7BFFu); // Clamp to +-65504 finite max
    }
    if (unbiased <= 0) {
        if (unbiased < -10) return static_cast<uint16_t>(sign);
        const uint32_t m = (mant | 0x00800000u) >> static_cast<uint32_t>(1 - unbiased);
        return static_cast<uint16_t>(sign | ((m + 0x00001000u) >> 13u));
    }
    const uint32_t rounded = mant + 0x00001000u;
    if (rounded & 0x00800000u) {
        const int32_t e2 = unbiased + 1;
        if (e2 >= 31) return static_cast<uint16_t>(sign | 0x7BFFu);
        return static_cast<uint16_t>(sign | (static_cast<uint32_t>(e2) << 10u));
    }
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(unbiased) << 10u) | (rounded >> 13u));
}

float HalfToFloat(uint16_t h) noexcept {
    const uint32_t sign = (static_cast<uint32_t>(h) & 0x8000u) << 16u;
    const uint32_t exp = (static_cast<uint32_t>(h) >> 10u) & 0x1Fu;
    const uint32_t mant = static_cast<uint32_t>(h) & 0x03FFu;
    uint32_t fbits = 0;
    if (exp == 0u) {
        if (mant == 0u) {
            fbits = sign;
        } else {
            const float v = static_cast<float>(mant) / 1024.0f * (1.0f / 16384.0f);
            return sign ? -v : v;
        }
    } else if (exp == 31u) {
        fbits = sign | 0x7F800000u | (mant << 13u);
    } else {
        fbits = sign | ((exp + 112u) << 23u) | (mant << 13u);
    }
    float out = 0.0f;
    std::memcpy(&out, &fbits, sizeof(out));
    return out;
}

float EstimateFramePeakScRgb(const qv::core::PixelFrame& frame,
                             qv::core::TransferFn transfer,
                             float peak_percentile) noexcept {
    if (!frame.IsValid()) return 1.0f;
    const uint32_t w = frame.width;
    const uint32_t h = frame.height;
    const uint8_t* base = frame.planes[0].ptr;
    const uint32_t stride = frame.planes[0].stride;
    if (!base || stride == 0) return 1.0f;

    // 32768-bucket PQ-domain histogram (audit 02#12: skips NaN, +-Inf, and negative luminance).
    constexpr uint32_t kBuckets = 32768u;
    std::array<uint32_t, kBuckets> hist{};
    uint64_t valid_count = 0;
    float max_luma = 0.0f;

    const uint32_t step = (static_cast<uint64_t>(w) * h > 4000000ull) ? 2u : 1u;
    const bool is_pq = (transfer == qv::core::TransferFn::PQ);
    const bool is_hlg = (transfer == qv::core::TransferFn::HLG);

    auto record_rgb = [&](float r, float g, float b) noexcept {
        if (!IsFiniteFast(r) || !IsFiniteFast(g) || !IsFiniteFast(b)) return;
        float luma = 0.0f;
        if (is_pq) {
            luma = ComputeBt2020Luma(PqToLinearScRgb(r), PqToLinearScRgb(g), PqToLinearScRgb(b));
        } else if (is_hlg) {
            luma = HlgOotfScRgb(HlgInverseOetf(r), HlgInverseOetf(g), HlgInverseOetf(b));
        } else {
            luma = ComputeBt2020Luma(r, g, b);
        }
        if (!IsFiniteFast(luma) || luma < 0.0f) return;
        if (luma > max_luma) max_luma = luma;
        const float pq = LinearScRgbToPq(luma);
        const uint32_t bin = std::min<uint32_t>(kBuckets - 1u, static_cast<uint32_t>(pq * (kBuckets - 1u) + 0.5f));
        hist[bin]++;
        valid_count++;
    };

    for (uint32_t y = 0; y < h; y += step) {
        const uint8_t* row = base + static_cast<size_t>(y) * stride;
        if (frame.format == qv::core::PixelFormat::RGBA16F) {
            const auto* p = reinterpret_cast<const uint16_t*>(row);
            for (uint32_t x = 0; x < w; x += step) {
                const size_t i = static_cast<size_t>(x) * 4u;
                // Check raw IEEE-754 half-float exponent bits BEFORE converting to float
                // so /fp:fast (-ffinite-math-only) can never elide NaN/Inf filtering.
                if (!IsHalfFinite(p[i]) || !IsHalfFinite(p[i + 1u]) || !IsHalfFinite(p[i + 2u])) {
                    continue;
                }
                record_rgb(HalfToFloat(p[i]), HalfToFloat(p[i + 1u]), HalfToFloat(p[i + 2u]));
            }
        } else if (frame.format == qv::core::PixelFormat::RGBA32F) {
            const auto* p = reinterpret_cast<const uint32_t*>(row);
            for (uint32_t x = 0; x < w; x += step) {
                const size_t i = static_cast<size_t>(x) * 4u;
                if (((p[i] & 0x7F800000u) == 0x7F800000u) ||
                    ((p[i + 1u] & 0x7F800000u) == 0x7F800000u) ||
                    ((p[i + 2u] & 0x7F800000u) == 0x7F800000u)) {
                    continue;
                }
                float r = 0.0f, g = 0.0f, b = 0.0f;
                std::memcpy(&r, &p[i], sizeof(float));
                std::memcpy(&g, &p[i + 1u], sizeof(float));
                std::memcpy(&b, &p[i + 2u], sizeof(float));
                record_rgb(r, g, b);
            }
        } else if (frame.format == qv::core::PixelFormat::RGBA16U) {
            const auto* p = reinterpret_cast<const uint16_t*>(row);
            constexpr float kInv = 1.0f / 65535.0f;
            for (uint32_t x = 0; x < w; x += step) {
                const size_t i = static_cast<size_t>(x) * 4u;
                record_rgb(p[i] * kInv, p[i + 1u] * kInv, p[i + 2u] * kInv);
            }
        } else if (frame.format == qv::core::PixelFormat::BGRA8 ||
                   frame.format == qv::core::PixelFormat::BGRX8 ||
                   frame.format == qv::core::PixelFormat::RGBA8) {
            const bool bgra = (frame.format != qv::core::PixelFormat::RGBA8);
            constexpr float kInv = 1.0f / 255.0f;
            for (uint32_t x = 0; x < w; x += step) {
                const uint8_t* p = row + static_cast<size_t>(x) * 4u;
                record_rgb(p[bgra ? 2 : 0] * kInv, p[1] * kInv, p[bgra ? 0 : 2] * kInv);
            }
        } else {
            return 1.0f;
        }
    }

    if (valid_count == 0) return 1.0f;
    if (peak_percentile >= 100.0f) return std::max(max_luma, 1e-4f);

    const float pct = std::clamp(peak_percentile, 50.0f, 100.0f) * 0.01f;
    const uint64_t target = static_cast<uint64_t>(std::ceil(static_cast<double>(valid_count) * pct));
    uint64_t acc = 0;
    for (uint32_t b = 0; b < kBuckets; ++b) {
        acc += hist[b];
        if (acc >= target) {
            const float pq = static_cast<float>(b) / static_cast<float>(kBuckets - 1u);
            return std::max(PqToLinearScRgb(pq), 1e-4f);
        }
    }
    return std::max(max_luma, 1e-4f);
}

void SolveToneMapSpline(float content_peak_nits,
                        float display_peak_nits,
                        float sdr_white_nits,
                        float exposure,
                        float spline_knee,
                        float desat_threshold,
                        float desat_strength,
                        uint32_t algo_id,
                        float out_params[16]) noexcept {
    if (!out_params) return;
    std::memset(out_params, 0, sizeof(float) * 16u);

    // Audit 02#11 clamps: white <= 0 -> 80, denominator >= 1e-4, exposure [0.18, 10.0].
    const float safe_white = (sdr_white_nits > 0.0f && IsFiniteFast(sdr_white_nits)) ? sdr_white_nits : 80.0f;
    const float safe_disp_nits = std::max(1e-4f, (display_peak_nits > 0.0f && IsFiniteFast(display_peak_nits))
                                                     ? display_peak_nits
                                                     : safe_white);
    const float safe_cont_nits = std::max(1e-4f, (content_peak_nits > 0.0f && IsFiniteFast(content_peak_nits))
                                                     ? content_peak_nits
                                                     : safe_disp_nits);
    const float safe_exp = std::clamp(IsFiniteFast(exposure) ? exposure : 1.0f, 0.18f, 10.0f);

    const float content_peak_scrgb = std::max(1e-4f, safe_cont_nits / 80.0f);
    const float display_peak_scrgb = std::max(1e-4f, safe_disp_nits / 80.0f);

    const float src_peak_pq = LinearScRgbToPq(content_peak_scrgb);
    const float dst_peak_pq = LinearScRgbToPq(display_peak_scrgb);

    // C1-continuous PQ-space Spline: linear up to knee pivot, cubic roll-off to display peak.
    const float auto_knee = std::clamp(dst_peak_pq * 0.72f, 0.10f, std::max(0.11f, dst_peak_pq * 0.90f));
    const float pivot = (spline_knee > 0.0f && IsFiniteFast(spline_knee))
                            ? std::clamp(spline_knee, 0.05f, std::max(0.06f, dst_peak_pq * 0.95f))
                            : auto_knee;
    const float dx = std::max(1e-4f, src_peak_pq - pivot);
    const float dy = std::max(0.0f, dst_peak_pq - pivot);

    // Lower segment (x <= 0): y = x + pivot -> pa = 0, pb = 1.
    const float pa = 0.0f;
    const float pb = 1.0f;
    // Upper cubic (x in [0, dx]): q(0)=0, q'(0)=1, q(dx)=dy, q'(dx)=0.
    // q(x) = qa*x^3 + qb*x^2 + qc*x, with qc = 1.
    const float qc = 1.0f;
    const float qb = (3.0f * dy - 2.0f * dx) / (dx * dx);
    const float qa = (dx - 2.0f * dy) / (dx * dx * dx);

    out_params[0] = content_peak_scrgb;
    out_params[1] = display_peak_scrgb;
    out_params[2] = pivot;
    out_params[3] = pivot;

    out_params[4] = pa;
    out_params[5] = pb;
    out_params[6] = qa;
    out_params[7] = qb;

    out_params[8] = qc;
    out_params[9] = std::clamp(desat_threshold, 0.0f, 1.0f);
    out_params[10] = std::clamp(desat_strength, 0.0f, 1.0f);
    out_params[11] = static_cast<float>(algo_id);

    out_params[12] = 0.25f; // scene_avg_pq
    out_params[13] = 0.25f; // mapped_avg_pq
    out_params[14] = 0.0f;  // contrast_recovery
    out_params[15] = safe_exp;
}

HdrRoutingDecision ComputeHdrRouting(HdrContentKind content_kind,
                                     float pixel_scan_peak_scrgb,
                                     float content_peak_nits_hint,
                                     const qv::core::GainMapData* gain_map,
                                     const DisplayColorProfile& display,
                                     const ColorTransformConfig& cfg) noexcept {
    constexpr float kRelativeHdrPeakThresholdScRgb = 1.05f;
    HdrRoutingDecision out{};

    const float sdr_white = display.EffectiveSdrWhiteNits();
    const float eff_peak_nits = display.EffectivePeakNits(cfg.peak_nits_override);
    const float paper_white_scrgb = std::max(1e-4f, sdr_white / 80.0f);
    // Physical SDR screen with hdr_simulation MUST route through HDR->SDR path (audit 02#11).
    const bool hdr_out = display.is_hdr_active && !cfg.hdr_simulation;

    out.hdr_output_active = hdr_out;
    out.paper_white_scrgb = paper_white_scrgb;
    out.exposure_clamped = std::clamp(IsFiniteFast(cfg.exposure) ? cfg.exposure : 1.0f, 0.18f, 10.0f);

    const float safe_scan_peak = (IsFiniteFast(pixel_scan_peak_scrgb) && pixel_scan_peak_scrgb > 0.0f)
                                     ? pixel_scan_peak_scrgb
                                     : 1.0f;
    const float hint_scrgb = (IsFiniteFast(content_peak_nits_hint) && content_peak_nits_hint > 0.0f)
                                 ? (content_peak_nits_hint / 80.0f)
                                 : 0.0f;
    const float intrinsic_peak = std::max(1.0f, (hint_scrgb > 0.0f) ? std::min(hint_scrgb, safe_scan_peak) : safe_scan_peak);

    if (!hdr_out) {
        out.exposure_gain = 1.0f;
        if (content_kind == HdrContentKind::UltraHdrPending ||
            content_kind == HdrContentKind::RelativeSdr ||
            (content_kind == HdrContentKind::RelativeSceneLinear && safe_scan_peak <= kRelativeHdrPeakThresholdScRgb)) {
            out.display_peak_scrgb = 1.0f;
        } else {
            // Absolute PQ/HLG or RelativeSceneLinear > 1.05 on SDR display: 203 nits BT.2408 target.
            out.display_peak_scrgb = (cfg.peak_nits_override > 0.0f && IsFiniteFast(cfg.peak_nits_override))
                                         ? std::max(1e-4f, cfg.peak_nits_override / 80.0f)
                                         : (203.0f / 80.0f);
        }
    } else {
        switch (content_kind) {
        case HdrContentKind::AbsolutePhotometric:
            out.exposure_gain = 1.0f;
            break;
        case HdrContentKind::RelativeSdr:
        case HdrContentKind::UltraHdrPending:
            out.exposure_gain = paper_white_scrgb;
            break;
        case HdrContentKind::RelativeSceneLinear:
            out.exposure_gain = (safe_scan_peak > kRelativeHdrPeakThresholdScRgb) ? 1.0f : paper_white_scrgb;
            break;
        }
        out.display_peak_scrgb = std::max(1e-4f, eff_peak_nits / 80.0f);
    }

    if (gain_map && content_kind == HdrContentKind::UltraHdrPending) {
        const float headroom = display.HdrHeadroomStops(cfg.peak_nits_override);
        out.gain_map_weight = ComputeGainMapWeight(*gain_map, headroom);
    }

    const bool needs_tm =
        (content_kind == HdrContentKind::AbsolutePhotometric) ||
        (content_kind == HdrContentKind::UltraHdrPending && std::fabs(out.gain_map_weight) > 1e-4f) ||
        (content_kind == HdrContentKind::RelativeSceneLinear && safe_scan_peak > kRelativeHdrPeakThresholdScRgb);

    out.content_peak_scrgb = std::max(intrinsic_peak * out.exposure_clamped * out.exposure_gain, 1e-4f);
    out.apply_tonemap = needs_tm;
    out.effective_algo = needs_tm ? cfg.tone_map_algo : ToneMapAlgo::Colorimetric;
    if (out.effective_algo == ToneMapAlgo::Spline &&
        out.content_peak_scrgb <= out.display_peak_scrgb + 1e-4f) {
        out.effective_algo = ToneMapAlgo::Colorimetric; // Content fits display peak -> passthrough
    }
    return out;
}

} // namespace qv::codecs
