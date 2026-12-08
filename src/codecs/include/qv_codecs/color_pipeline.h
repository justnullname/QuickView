#pragma once
#include "qv_core/pixel_frame.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace qv::codecs {

enum class RenderingIntent : uint8_t { Perceptual = 0, RelativeColorimetric = 1 };
enum class ToneMapAlgo : uint8_t { Spline = 0, Colorimetric = 1, Bt2390 = 2 };
enum class FallbackColorSpace : uint8_t { SRGB = 0, DisplayP3, AdobeRGB, ProPhoto };
enum class HdrContentKind : uint8_t {
    AbsolutePhotometric = 0, // PQ / HLG / scRGB with photometric metadata
    UltraHdrPending     = 1, // Base SDR/HDR + ISO 21496-1 Gain Map
    RelativeSceneLinear = 2, // Uncalibrated EXR / Radiance HDR linear float
    RelativeSdr         = 3, // Standard relative SDR content
};

struct HdrRoutingDecision {
    bool        hdr_output_active = false;  // True -> FP16 scRGB output; False -> SDR output
    bool        apply_tonemap = false;
    ToneMapAlgo effective_algo = ToneMapAlgo::Colorimetric;
    float       exposure_gain = 1.0f;       // Relative scaling (sdr_white / 80 on HDR display)
    float       exposure_clamped = 1.0f;    // User exposure clamped to [0.18, 10.0]
    float       display_peak_scrgb = 1.0f;
    float       content_peak_scrgb = 1.0f;
    float       paper_white_scrgb = 1.0f;
    float       gain_map_weight = 0.0f;     // 0 when display headroom <= 0.01 stops
};

struct DisplayColorProfile {
    bool           is_hdr_active = false;
    bool           is_wcg_acm_active = false;
    float          max_luminance_nits = 80.0f;
    float          sdr_white_nits = 80.0f;
    float          red_xy[2] = {0.64f, 0.33f};
    float          green_xy[2] = {0.30f, 0.60f};
    float          blue_xy[2] = {0.15f, 0.06f};
    float          white_xy[2] = {0.3127f, 0.3290f};
    uint64_t       monitor_icc_hash64 = 0;
    const uint8_t* monitor_icc_bytes = nullptr;
    uint32_t       monitor_icc_size = 0;

    // Applies audit 02#11 safety clamps: SDR white <=0 -> 80 nits, HDR peak <400 -> 1000 nits.
    float EffectiveSdrWhiteNits() const noexcept;
    float EffectivePeakNits(float peak_nits_override = 0.0f) const noexcept;
    float HdrHeadroomStops(float peak_nits_override = 0.0f) const noexcept;
};

struct ColorTransformConfig {
    bool               cms_enabled = true;
    RenderingIntent    intent = RenderingIntent::RelativeColorimetric;
    FallbackColorSpace fallback_space = FallbackColorSpace::SRGB;
    bool               soft_proof_enabled = false;
    uint64_t           proof_icc_hash64 = 0;
    const uint8_t*     proof_icc_bytes = nullptr;
    uint32_t           proof_icc_size = 0;
    bool               gamut_warning_enabled = false;
    bool               hdr_simulation = false;
    ToneMapAlgo        tone_map_algo = ToneMapAlgo::Spline;
    float              exposure = 1.0f;
    float              spline_knee = 0.0f;
    float              peak_nits_override = 0.0f;
    float              desat_threshold = 0.18f;
    float              desat_strength = 0.75f;
};

struct Lut3DKey {
    uint64_t src_icc_hash64 = 0;
    uint64_t dst_icc_hash64 = 0;
    uint64_t proof_icc_hash64 = 0;
    uint8_t  src_primaries = 0;
    uint8_t  fallback_space = 0;
    uint8_t  intent = 0;
    uint8_t  dim = 33; // 33 normal, 65 soft-proof / gamut warning
    bool     soft_proof = false;
    bool     gamut_warning = false;
    bool     dst_is_scrgb = false;

    bool operator==(const Lut3DKey& o) const noexcept;
};

struct BakedLut3D {
    Lut3DKey              key{};
    uint32_t              dim = 33;
    bool                  is_identity = false;       // If true, Uber Shader skips 3D texture fetch
    bool                  has_gamut_mask = false;    // Alpha channel encodes out-of-gamut (0.0 or 1.0)
    bool                  proof_rejected = false;    // True if soft-proof ICC was corrupt or input-class
    std::vector<uint16_t> rgba16f_data;              // dim^3 * 4 IEEE-754 half-floats
};

// Strict ICC profile header & tag-table bounds validator (audit 02#10).
// Checks minimum 128-byte header, big-endian 'acsp' signature at offset 36,
// tag count, and every tag (offset, size) within [0, size].
bool ValidateIccProfileBytes(const uint8_t* data, size_t size,
                             bool reject_input_class = false) noexcept;

// Computes deterministic FNV-1a 64-bit hash over ICC bytes (0 if empty).
uint64_t HashIccBytes64(const uint8_t* data, size_t size) noexcept;

// Extracts ICC 'lumi' tag Y luminance in nits (returns 0.0f if absent or invalid).
float ParseIccLumiTagNits(const uint8_t* data, size_t size) noexcept;

// Computes ISO 21496-1 Gain Map signed weight for current display headroom (0 if headroom <= 0.01 stops).
float ComputeGainMapWeight(const qv::core::GainMapData& gm, float display_headroom_stops) noexcept;

// Unified 4-class HDR content routing (matches v6 RenderEngine physics calibration model).
HdrRoutingDecision ComputeHdrRouting(HdrContentKind content_kind,
                                     float pixel_scan_peak_scrgb,
                                     float content_peak_nits_hint,
                                     const qv::core::GainMapData* gain_map,
                                     const DisplayColorProfile& display,
                                     const ColorTransformConfig& cfg) noexcept;

class ColorPipeline {
public:
    virtual ~ColorPipeline() = default;

    // Bakes or hits 16-slot LRU cache via lcms2.
    virtual const BakedLut3D& AcquireLut3D(
        const qv::core::ColorMeta& src_meta,
        const DisplayColorProfile& display,
        const ColorTransformConfig& cfg) = 0;

    virtual void ComputeToneMapSplineUniforms(
        float content_peak_nits, const DisplayColorProfile& display,
        const ColorTransformConfig& cfg, float out_spline_params[16]) const noexcept = 0;

    virtual void ClearCache() noexcept = 0;
    virtual size_t CacheEntryCount() const noexcept = 0;
};

std::unique_ptr<ColorPipeline> CreateLcmsColorPipeline();

} // namespace qv::codecs
