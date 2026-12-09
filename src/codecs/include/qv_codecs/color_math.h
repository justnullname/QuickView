#pragma once
#include "qv_core/pixel_frame.h"
#include <cstdint>

namespace qv::codecs {

struct ColorMatrix3 {
    float m[3][3] = {
        {1.0f, 0.0f, 0.0f},
        {0.0f, 1.0f, 0.0f},
        {0.0f, 0.0f, 1.0f},
    };
};

struct ChromaticityPoint {
    float x = 0.0f;
    float y = 0.0f;
};

struct ToneMapSplineParams {
    float content_peak_scrgb = 1.0f;
    float display_peak_scrgb = 1.0f;
    float paper_white_scrgb = 1.0f;
    float exposure = 1.0f;
    float spline_src_pivot = 0.0f;
    float spline_dst_pivot = 0.0f;
    float spline_pa = 0.0f;
    float spline_pb = 0.0f;
    float spline_qa = 0.0f;
    float spline_qb = 0.0f;
    float spline_qc = 0.0f;
    float desat_threshold = 0.18f;
    float desat_strength = 0.75f;
    float scene_avg_pq = 0.25f;
    float mapped_avg_pq = 0.25f;
    float contrast_recovery = 0.0f;
};

// Pure C++23 color matrix & transfer utilities (zero Windows headers).
ColorMatrix3 MultiplyColorMatrices(const ColorMatrix3& a, const ColorMatrix3& b) noexcept;
bool InvertColorMatrix(const ColorMatrix3& matrix, ColorMatrix3& out_inverse) noexcept;
bool BuildRgbToXyzMatrix(ChromaticityPoint red, ChromaticityPoint green,
                         ChromaticityPoint blue, ChromaticityPoint white,
                         ColorMatrix3& out_matrix) noexcept;
ColorMatrix3 GetRgbToXyzMatrix(qv::core::ColorPrimaries primaries) noexcept;
ColorMatrix3 GetXyzToRgbMatrix(qv::core::ColorPrimaries primaries) noexcept;

float SanitizeFiniteFloat(float v, float fallback = 0.0f) noexcept;
float SrgbToLinear(float v) noexcept;
float LinearToSrgb(float v) noexcept;
float PqToLinearScRgb(float v) noexcept;
float LinearScRgbToPq(float l_scrgb) noexcept;
float HlgInverseOetf(float v) noexcept;

// Computes linear scRGB luminance peak (percentile) via zero-pow 16-bit PQ/HLG LUTs and a
// 32768-bin IEEE-754 bit histogram (skips NaN/Inf/negative). Supports packed RGB and
// NV12 / P010 / YUV420P8 / YUV444P8 / YUV444P10 frames (YUV->RGB mirrors uber_canvas.hlsl).
float EstimateFramePeakScRgb(const qv::core::PixelFrame& frame,
                             qv::core::TransferFn transfer,
                             float peak_percentile = 99.995f) noexcept;

// Parses an ICC profile 'cicp' tag (identity matrix + full range only). Writes only known
// primaries / transfer values. Returns true when a valid 'cicp' tag was recognized.
bool TryParseIccCicp(const uint8_t* data, size_t size,
                     qv::core::ColorPrimaries* out_primaries,
                     qv::core::TransferFn* out_transfer) noexcept;

// Solves libplacebo pl_tone_map_spline (PQ space, dynamic knee adaptation) tone mapping coefficients & packs into 16 shader floats.
void SolveToneMapSpline(float content_peak_nits,
                        float display_peak_nits,
                        float sdr_white_nits,
                        float exposure,
                        float spline_knee,
                        float desat_threshold,
                        float desat_strength,
                        uint32_t algo_id,
                        float out_params[16]) noexcept;

// Packs/unpacks IEEE 754 binary16 half-float without hardware F16C requirement.
uint16_t FloatToHalf(float f) noexcept;
float HalfToFloat(uint16_t h) noexcept;

} // namespace qv::codecs
