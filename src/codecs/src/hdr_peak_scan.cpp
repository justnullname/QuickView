// Zero-pow HDR peak luminance scan (65536-entry PQ/HLG LUTs + IEEE-754 bit histogram)
// and ICC 'cicp' tag parsing. Pure C++23, no platform headers.
#include "qv_codecs/color_math.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <memory>

namespace qv::codecs {

namespace {

constexpr uint32_t kLutSize = 65536u;
constexpr uint32_t kHistBins = 32768u; // Positive float bit patterns >> 16
constexpr float kInv65535 = 1.0f / 65535.0f;
constexpr float kInv255 = 1.0f / 255.0f;

struct Lut16 {
    float v[kLutSize];
};

std::unique_ptr<Lut16> BuildLut(float (*fn)(float) noexcept) noexcept {
    auto lut = std::make_unique<Lut16>();
    for (uint32_t i = 0; i < kLutSize; ++i) {
        lut->v[i] = fn(static_cast<float>(i) * kInv65535);
    }
    return lut;
}

float HlgOotfFn(float ys) noexcept {
    // BT.2100 HLG OOTF luminance at 1000 nits reference (12.5 scRGB): Ys^1.2 * 12.5.
    return (ys > 0.0f) ? std::pow(ys, 1.2f) * 12.5f : 0.0f;
}

const float* PqLut() noexcept {
    static const std::unique_ptr<Lut16> lut = BuildLut(&PqToLinearScRgb);
    return lut->v;
}

const float* HlgLut() noexcept {
    static const std::unique_ptr<Lut16> lut = BuildLut(&HlgInverseOetf);
    return lut->v;
}

const float* HlgOotfLut() noexcept {
    static const std::unique_ptr<Lut16> lut = BuildLut(&HlgOotfFn);
    return lut->v;
}

inline bool IsHalfFinite(uint16_t h) noexcept { return (h & 0x7C00u) != 0x7C00u; }

inline uint32_t Quant16(float v) noexcept {
    if (!(v > 0.0f)) return 0u;
    if (v >= 1.0f) return 65535u;
    return static_cast<uint32_t>(v * 65535.0f + 0.5f);
}

inline float Bt2020Luma(float r, float g, float b) noexcept {
    return 0.2627f * r + 0.6780f * g + 0.0593f * b;
}

enum class Curve : uint8_t { Linear, Pq, Hlg };

// Accumulates linear-light luminance into a 32768-bin IEEE-754 bit histogram (v6 parity).
struct PeakHistogram {
    std::array<uint32_t, kHistBins> hist{};
    uint64_t count = 0;
    float max_luma = 0.0f;

    void Add(float luma) noexcept {
        uint32_t bits = 0;
        std::memcpy(&bits, &luma, sizeof(bits));
        // Rejects negative (sign bit), NaN and +Inf (exponent all ones).
        if (bits >= 0x7F800000u) return;
        if (luma > max_luma) max_luma = luma;
        hist[bits >> 16]++;
        count++;
    }

    float Resolve(float peak_percentile) const noexcept {
        if (count == 0) return 1.0f;
        if (peak_percentile >= 100.0f) return std::max(max_luma, 1e-4f);
        const double pct = std::clamp(static_cast<double>(peak_percentile), 50.0, 100.0);
        const uint64_t exclude = static_cast<uint64_t>(static_cast<double>(count) * (100.0 - pct) / 100.0);
        uint64_t acc = 0;
        for (int32_t i = static_cast<int32_t>(kHistBins) - 1; i >= 0; --i) {
            acc += hist[static_cast<size_t>(i)];
            if (acc > exclude) {
                const uint32_t bits = static_cast<uint32_t>(i) << 16;
                float v = 0.0f;
                std::memcpy(&v, &bits, sizeof(v));
                return std::max(v, 1e-4f);
            }
        }
        return std::max(max_luma, 1e-4f);
    }
};

// Maps 16-bit code values (already quantized) through the transfer LUT into luminance.
struct CurveMapper {
    Curve curve = Curve::Linear;
    const float* lut = nullptr;      // PQ -> scRGB or HLG inverse OETF
    const float* ootf = nullptr;     // HLG OOTF over normalized scene luma

    float Luma16(uint32_t r, uint32_t g, uint32_t b) const noexcept {
        if (curve == Curve::Linear) {
            return Bt2020Luma(r * kInv65535, g * kInv65535, b * kInv65535);
        }
        const float lr = lut[r], lg = lut[g], lb = lut[b];
        if (curve == Curve::Pq) return Bt2020Luma(lr, lg, lb);
        return ootf[Quant16(Bt2020Luma(lr, lg, lb))];
    }
};

// Mirrors uber_canvas.hlsl ConvertYuvToRgb() exactly (matrix id + full/limited range).
inline void YuvToRgb01(float y_raw, float u_raw, float v_raw, qv::core::YuvMatrix mat, bool full,
                       float& r, float& g, float& b) noexcept {
    float y, cb, cr;
    if (full) {
        y = y_raw; cb = u_raw - 0.5f; cr = v_raw - 0.5f;
    } else {
        y = (y_raw - (16.0f / 255.0f)) * (255.0f / 219.0f);
        cb = (u_raw - (128.0f / 255.0f)) * (255.0f / 224.0f);
        cr = (v_raw - (128.0f / 255.0f)) * (255.0f / 224.0f);
    }
    if (mat == qv::core::YuvMatrix::BT709) {
        r = y + 1.5748f * cr; g = y - 0.187324f * cb - 0.468124f * cr; b = y + 1.8556f * cb;
    } else if (mat == qv::core::YuvMatrix::BT2020) {
        r = y + 1.4746f * cr; g = y - 0.164553f * cb - 0.571353f * cr; b = y + 1.8814f * cb;
    } else {
        r = y + 1.402f * cr; g = y - 0.344136f * cb - 0.714136f * cr; b = y + 1.772f * cb;
    }
}

void ScanYuv(const qv::core::PixelFrame& f, uint32_t step, const CurveMapper& cm, PeakHistogram& h) noexcept {
    using PF = qv::core::PixelFormat;
    const bool is16 = (f.format == PF::P010 || f.format == PF::YUV444P10);
    const bool interleaved = (f.format == PF::P010 || f.format == PF::NV12);
    const uint32_t cs = (f.format == PF::YUV444P8 || f.format == PF::YUV444P10) ? 0u : 1u;
    const auto& py = f.planes[0];
    const auto& pu = f.planes[1];
    const auto& pv = f.planes[2];
    if (!pu.ptr || pu.stride == 0 || pu.width == 0 || pu.height == 0) return;
    if (!interleaved && (!pv.ptr || pv.stride == 0)) return;
    const float inv = is16 ? kInv65535 : kInv255;
    const auto mat = f.color.yuv_matrix;
    const bool full = f.color.yuv_full_range;

    auto load = [is16](const uint8_t* row, uint32_t idx) noexcept -> uint32_t {
        return is16 ? reinterpret_cast<const uint16_t*>(row)[idx] : row[idx];
    };

    for (uint32_t y = 0; y < f.height; y += step) {
        const uint8_t* yrow = py.ptr + static_cast<size_t>(y) * py.stride;
        const uint32_t cy = std::min(y >> cs, pu.height - 1u);
        const uint8_t* urow = pu.ptr + static_cast<size_t>(cy) * pu.stride;
        const uint8_t* vrow = interleaved ? nullptr : pv.ptr + static_cast<size_t>(cy) * pv.stride;
        for (uint32_t x = 0; x < f.width; x += step) {
            const uint32_t cx = std::min(x >> cs, pu.width - 1u);
            const float yv = static_cast<float>(load(yrow, x)) * inv;
            float uv, vv;
            if (interleaved) {
                uv = static_cast<float>(load(urow, cx * 2u)) * inv;
                vv = static_cast<float>(load(urow, cx * 2u + 1u)) * inv;
            } else {
                uv = static_cast<float>(load(urow, cx)) * inv;
                vv = static_cast<float>(load(vrow, cx)) * inv;
            }
            float r, g, b;
            YuvToRgb01(yv, uv, vv, mat, full, r, g, b);
            h.Add(cm.Luma16(Quant16(r), Quant16(g), Quant16(b)));
        }
    }
}

void ScanPacked(const qv::core::PixelFrame& f, uint32_t step, const CurveMapper& cm, PeakHistogram& h) noexcept {
    using PF = qv::core::PixelFormat;
    const uint8_t* base = f.planes[0].ptr;
    const uint32_t stride = f.planes[0].stride;
    for (uint32_t y = 0; y < f.height; y += step) {
        const uint8_t* row = base + static_cast<size_t>(y) * stride;
        if (f.format == PF::RGBA16F) {
            // Raw half-float exponent check before conversion keeps /fp:fast from eliding NaN/Inf filtering.
            const auto* p = reinterpret_cast<const uint16_t*>(row);
            for (uint32_t x = 0; x < f.width; x += step) {
                const size_t i = static_cast<size_t>(x) * 4u;
                if (!IsHalfFinite(p[i]) || !IsHalfFinite(p[i + 1u]) || !IsHalfFinite(p[i + 2u])) continue;
                const float r = HalfToFloat(p[i]), g = HalfToFloat(p[i + 1u]), b = HalfToFloat(p[i + 2u]);
                if (cm.curve == Curve::Linear) {
                    h.Add(Bt2020Luma(r, g, b));
                } else {
                    h.Add(cm.Luma16(Quant16(r), Quant16(g), Quant16(b)));
                }
            }
        } else if (f.format == PF::RGBA32F) {
            const auto* p = reinterpret_cast<const uint32_t*>(row);
            for (uint32_t x = 0; x < f.width; x += step) {
                const size_t i = static_cast<size_t>(x) * 4u;
                if (((p[i] & 0x7F800000u) == 0x7F800000u) ||
                    ((p[i + 1u] & 0x7F800000u) == 0x7F800000u) ||
                    ((p[i + 2u] & 0x7F800000u) == 0x7F800000u)) {
                    continue;
                }
                float r, g, b;
                std::memcpy(&r, &p[i], sizeof(float));
                std::memcpy(&g, &p[i + 1u], sizeof(float));
                std::memcpy(&b, &p[i + 2u], sizeof(float));
                if (cm.curve == Curve::Linear) {
                    h.Add(Bt2020Luma(r, g, b));
                } else {
                    h.Add(cm.Luma16(Quant16(r), Quant16(g), Quant16(b)));
                }
            }
        } else if (f.format == PF::RGBA16U) {
            const auto* p = reinterpret_cast<const uint16_t*>(row);
            for (uint32_t x = 0; x < f.width; x += step) {
                const size_t i = static_cast<size_t>(x) * 4u;
                h.Add(cm.Luma16(p[i], p[i + 1u], p[i + 2u]));
            }
        } else { // BGRA8 / BGRX8 / RGBA8
            const bool bgra = (f.format != PF::RGBA8);
            for (uint32_t x = 0; x < f.width; x += step) {
                const uint8_t* p = row + static_cast<size_t>(x) * 4u;
                h.Add(cm.Luma16(p[bgra ? 2 : 0] * 257u, p[1] * 257u, p[bgra ? 0 : 2] * 257u));
            }
        }
    }
}

} // namespace

float EstimateFramePeakScRgb(const qv::core::PixelFrame& frame,
                             qv::core::TransferFn transfer,
                             float peak_percentile) noexcept {
    using PF = qv::core::PixelFormat;
    if (!frame.IsValid() || frame.planes[0].stride == 0) return 1.0f;

    const bool packed = (frame.format == PF::RGBA16F || frame.format == PF::RGBA32F ||
                         frame.format == PF::RGBA16U || frame.format == PF::BGRA8 ||
                         frame.format == PF::BGRX8 || frame.format == PF::RGBA8);
    if (!packed && !frame.IsYuv()) return 1.0f;

    CurveMapper cm{};
    if (transfer == qv::core::TransferFn::PQ) {
        cm.curve = Curve::Pq;
        cm.lut = PqLut();
    } else if (transfer == qv::core::TransferFn::HLG) {
        cm.curve = Curve::Hlg;
        cm.lut = HlgLut();
        cm.ootf = HlgOotfLut();
    }

    const uint64_t npix = static_cast<uint64_t>(frame.width) * frame.height;
    const uint32_t step = (npix > 12000000ull) ? 4u : ((npix > 4000000ull) ? 2u : 1u);
    auto hist = std::make_unique<PeakHistogram>();
    if (packed) {
        ScanPacked(frame, step, cm, *hist);
    } else {
        ScanYuv(frame, step, cm, *hist);
    }
    return hist->Resolve(peak_percentile);
}

bool TryParseIccCicp(const uint8_t* data, size_t size,
                     qv::core::ColorPrimaries* out_primaries,
                     qv::core::TransferFn* out_transfer) noexcept {
    if (!data || size < 132u) return false;
    auto rd32 = [](const uint8_t* p) noexcept -> uint32_t {
        return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
               (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
    };
    const uint32_t declared = rd32(data);
    if (declared < 132u || static_cast<size_t>(declared) > size) return false;
    const size_t eff = declared;
    if (std::memcmp(data + 36, "acsp", 4) != 0) return false;

    const uint32_t tag_count = rd32(data + 128);
    if (static_cast<uint64_t>(tag_count) > (eff - 132u) / 12u) return false;

    for (uint32_t i = 0; i < tag_count; ++i) {
        const uint8_t* entry = data + 132u + static_cast<size_t>(i) * 12u;
        if (std::memcmp(entry, "cicp", 4) != 0) continue;
        const uint32_t off = rd32(entry + 4);
        const uint32_t len = rd32(entry + 8);
        if (len < 12u || static_cast<uint64_t>(off) + len > eff) return false;
        const uint8_t* tag = data + off;
        if (std::memcmp(tag, "cicp", 4) != 0) return false;
        // Accept identity RGB matrix + full range only.
        if (tag[10] != 0u || tag[11] != 1u) return false;

        qv::core::ColorPrimaries prim = qv::core::ColorPrimaries::Unknown;
        switch (tag[8]) {
            case 1u:  prim = qv::core::ColorPrimaries::SRGB; break;
            case 9u:  prim = qv::core::ColorPrimaries::Rec2020; break;
            case 11u:
            case 12u: prim = qv::core::ColorPrimaries::DisplayP3; break;
            default: break;
        }
        qv::core::TransferFn tf = qv::core::TransferFn::Unknown;
        switch (tag[9]) {
            case 1u: case 6u: case 14u: case 15u: tf = qv::core::TransferFn::Rec709; break;
            case 8u:  tf = qv::core::TransferFn::Linear; break;
            case 13u: tf = qv::core::TransferFn::SRGB; break;
            case 16u: tf = qv::core::TransferFn::PQ; break;
            case 18u: tf = qv::core::TransferFn::HLG; break;
            default: break;
        }
        if (prim == qv::core::ColorPrimaries::Unknown && tf == qv::core::TransferFn::Unknown) return false;
        if (out_primaries && prim != qv::core::ColorPrimaries::Unknown) *out_primaries = prim;
        if (out_transfer && tf != qv::core::TransferFn::Unknown) *out_transfer = tf;
        return true;
    }
    return false;
}

} // namespace qv::codecs
