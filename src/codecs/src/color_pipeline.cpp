#include "qv_codecs/color_pipeline.h"
#include "qv_codecs/color_math.h"
#include <lcms2.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

namespace qv::codecs {

namespace {

constexpr size_t kMaxLutCacheSlots = 16u;
constexpr uint32_t kIccSigAcsp = 0x61637370u; // 'acsp'
constexpr uint32_t kIccSigScnr = 0x73636E72u; // 'scnr' (Input class)
constexpr uint32_t kIccSigLumi = 0x6C756D69u; // 'lumi'

inline bool IsFiniteBits(float v) noexcept {
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return (bits & 0x7F800000u) != 0x7F800000u;
}

inline uint32_t ReadBe32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24u) |
           (static_cast<uint32_t>(p[1]) << 16u) |
           (static_cast<uint32_t>(p[2]) << 8u) |
           static_cast<uint32_t>(p[3]);
}

cmsUInt32Number ToLcmsIntent(RenderingIntent intent) noexcept {
    return (intent == RenderingIntent::Perceptual)
               ? INTENT_PERCEPTUAL
               : INTENT_RELATIVE_COLORIMETRIC;
}

cmsHPROFILE CreateBuiltInPrimariesProfile(qv::core::ColorPrimaries prim) noexcept {
    if (prim == qv::core::ColorPrimaries::SRGB || prim == qv::core::ColorPrimaries::Unknown) {
        return cmsCreate_sRGBProfile();
    }

    cmsCIExyY white_d65{0.3127, 0.3290, 1.0};
    cmsCIExyY white_d50{0.3457, 0.3585, 1.0};
    cmsCIExyYTRIPLE primaries{};
    cmsCIExyY white = white_d65;
    double gamma_val = 2.2;
    bool use_srgb_trc = true;

    switch (prim) {
    case qv::core::ColorPrimaries::DisplayP3:
        primaries = {{0.680, 0.320, 1.0}, {0.265, 0.690, 1.0}, {0.150, 0.060, 1.0}};
        use_srgb_trc = true;
        break;
    case qv::core::ColorPrimaries::Rec2020:
        primaries = {{0.708, 0.292, 1.0}, {0.170, 0.797, 1.0}, {0.131, 0.046, 1.0}};
        use_srgb_trc = true;
        break;
    case qv::core::ColorPrimaries::AdobeRGB:
        primaries = {{0.640, 0.330, 1.0}, {0.210, 0.710, 1.0}, {0.150, 0.060, 1.0}};
        use_srgb_trc = false;
        gamma_val = 2.19921875;
        break;
    case qv::core::ColorPrimaries::ProPhoto:
        primaries = {{0.7347, 0.2653, 1.0}, {0.1596, 0.8404, 1.0}, {0.0366, 0.0001, 1.0}};
        white = white_d50;
        use_srgb_trc = false;
        gamma_val = 1.8;
        break;
    case qv::core::ColorPrimaries::ACES:
        primaries = {{0.7347, 0.2653, 1.0}, {0.0000, 1.0000, 1.0}, {0.0001, -0.0770, 1.0}};
        white = {0.32168, 0.33767, 1.0};
        use_srgb_trc = false;
        gamma_val = 1.0;
        break;
    default:
        return cmsCreate_sRGBProfile();
    }

    cmsToneCurve* curve = nullptr;
    if (use_srgb_trc) {
        const cmsFloat64Number srgb_params[5] = {2.4, 1.0 / 1.055, 0.055 / 1.055, 1.0 / 12.92, 0.04045};
        curve = cmsBuildParametricToneCurve(nullptr, 4, srgb_params);
    } else {
        curve = cmsBuildGamma(nullptr, gamma_val);
    }
    if (!curve) return cmsCreate_sRGBProfile();

    cmsToneCurve* trc[3] = {curve, curve, curve};
    cmsHPROFILE prof = cmsCreateRGBProfile(&white, &primaries, trc);
    cmsFreeToneCurve(curve);
    return prof;
}

qv::core::ColorPrimaries FallbackToPrimaries(FallbackColorSpace fb) noexcept {
    switch (fb) {
    case FallbackColorSpace::DisplayP3: return qv::core::ColorPrimaries::DisplayP3;
    case FallbackColorSpace::AdobeRGB:  return qv::core::ColorPrimaries::AdobeRGB;
    case FallbackColorSpace::ProPhoto:  return qv::core::ColorPrimaries::ProPhoto;
    case FallbackColorSpace::SRGB:
    default:                            return qv::core::ColorPrimaries::SRGB;
    }
}

bool IsProfileMatrixShaper(cmsHPROFILE prof) noexcept {
    if (!prof) return false;
    return !cmsIsCLUT(prof, INTENT_RELATIVE_COLORIMETRIC, LCMS_USED_AS_OUTPUT) &&
           !cmsIsCLUT(prof, INTENT_RELATIVE_COLORIMETRIC, LCMS_USED_AS_INPUT);
}

struct ScopedLcmsProfile {
    cmsHPROFILE h = nullptr;
    ~ScopedLcmsProfile() { if (h) cmsCloseProfile(h); }
};

struct ScopedLcmsTransform {
    cmsHTRANSFORM h = nullptr;
    ~ScopedLcmsTransform() { if (h) cmsDeleteTransform(h); }
};

class LcmsColorPipeline final : public ColorPipeline {
public:
    const BakedLut3D& AcquireLut3D(
        const qv::core::ColorMeta& src_meta,
        const DisplayColorProfile& display,
        const ColorTransformConfig& cfg) override {
        std::lock_guard<std::mutex> lk(mtx_);

        const bool has_valid_src_icc =
            (src_meta.icc_bytes && src_meta.icc_size > 0 &&
             ValidateIccProfileBytes(src_meta.icc_bytes, src_meta.icc_size, false));
        const bool bypass_mon_icc = display.is_hdr_active || display.is_wcg_acm_active;
        const bool has_valid_mon_icc =
            (!bypass_mon_icc && display.monitor_icc_bytes && display.monitor_icc_size > 0 &&
             ValidateIccProfileBytes(display.monitor_icc_bytes, display.monitor_icc_size, false));

        const bool proof_requested = cfg.soft_proof_enabled || cfg.gamut_warning_enabled;
        bool proof_rejected = false;
        bool has_valid_proof_icc = false;
        if (proof_requested && cfg.proof_icc_bytes && cfg.proof_icc_size > 0) {
            // Audit 02#10: Soft-proof & gamut warning MUST reject corrupt and input-class ('scnr') ICCs.
            if (ValidateIccProfileBytes(cfg.proof_icc_bytes, cfg.proof_icc_size, true)) {
                has_valid_proof_icc = true;
            } else {
                proof_rejected = true;
            }
        }

        const qv::core::ColorPrimaries eff_src_prim =
            (src_meta.primaries != qv::core::ColorPrimaries::Unknown)
                ? src_meta.primaries
                : FallbackToPrimaries(cfg.fallback_space);

        const bool is_src_srgb = !has_valid_src_icc && (eff_src_prim == qv::core::ColorPrimaries::SRGB);
        const bool is_dst_srgb = !has_valid_mon_icc;

        // Zero-cost identity bypass when CMS disabled or sRGB->sRGB with no soft-proof/gamut warning.
        if (!cfg.cms_enabled || (is_src_srgb && is_dst_srgb && !proof_requested)) {
            identity_lut_.is_identity = true;
            identity_lut_.has_gamut_mask = false;
            identity_lut_.proof_rejected = false;
            identity_lut_.dim = 33u;
            identity_lut_.rgba16f_data.clear();
            return identity_lut_;
        }

        if (proof_rejected) {
            rejected_lut_.is_identity = true;
            rejected_lut_.has_gamut_mask = false;
            rejected_lut_.proof_rejected = true;
            rejected_lut_.dim = 33u;
            rejected_lut_.rgba16f_data.clear();
            return rejected_lut_;
        }

        Lut3DKey key{};
        key.src_icc_hash64 = has_valid_src_icc
                                 ? (src_meta.icc_hash64 ? src_meta.icc_hash64
                                                        : HashIccBytes64(src_meta.icc_bytes, src_meta.icc_size))
                                 : 0ull;
        key.dst_icc_hash64 = has_valid_mon_icc
                                 ? (display.monitor_icc_hash64
                                        ? display.monitor_icc_hash64
                                        : HashIccBytes64(display.monitor_icc_bytes, display.monitor_icc_size))
                                 : 0ull;
        key.proof_icc_hash64 = has_valid_proof_icc
                                   ? (cfg.proof_icc_hash64
                                          ? cfg.proof_icc_hash64
                                          : HashIccBytes64(cfg.proof_icc_bytes, cfg.proof_icc_size))
                                   : 0ull;
        key.src_primaries = static_cast<uint8_t>(eff_src_prim);
        key.fallback_space = static_cast<uint8_t>(cfg.fallback_space);
        key.intent = static_cast<uint8_t>(cfg.intent);
        key.dim = proof_requested ? 65u : 33u;
        key.soft_proof = cfg.soft_proof_enabled;
        key.gamut_warning = cfg.gamut_warning_enabled;
        key.dst_is_scrgb = display.is_hdr_active;

        // 16-slot LRU lookup
        for (auto& slot : cache_) {
            if (slot.valid && slot.lut.key == key) {
                slot.last_used = ++use_counter_;
                return slot.lut;
            }
        }

        BakedLut3D baked = BakeLut3D(key, eff_src_prim,
                                     has_valid_src_icc ? src_meta.icc_bytes : nullptr, src_meta.icc_size,
                                     has_valid_mon_icc ? display.monitor_icc_bytes : nullptr, display.monitor_icc_size,
                                     has_valid_proof_icc ? cfg.proof_icc_bytes : nullptr, cfg.proof_icc_size,
                                     cfg.intent);

        size_t target_idx = 0;
        uint64_t oldest_use = UINT64_MAX;
        for (size_t i = 0; i < kMaxLutCacheSlots; ++i) {
            if (!cache_[i].valid) {
                target_idx = i;
                break;
            }
            if (cache_[i].last_used < oldest_use) {
                oldest_use = cache_[i].last_used;
                target_idx = i;
            }
        }
        cache_[target_idx].valid = true;
        cache_[target_idx].last_used = ++use_counter_;
        cache_[target_idx].lut = std::move(baked);
        return cache_[target_idx].lut;
    }

    void ComputeToneMapSplineUniforms(
        float content_peak_nits, const DisplayColorProfile& display,
        const ColorTransformConfig& cfg, float out_spline_params[16]) const noexcept override {
        const float eff_white = display.EffectiveSdrWhiteNits();
        const float eff_peak = display.EffectivePeakNits(cfg.peak_nits_override);
        SolveToneMapSpline(content_peak_nits, eff_peak, eff_white,
                           cfg.exposure, cfg.spline_knee,
                           cfg.desat_threshold, cfg.desat_strength,
                           static_cast<uint32_t>(cfg.tone_map_algo),
                           out_spline_params);
    }

    void ClearCache() noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        for (auto& s : cache_) {
            s.valid = false;
            s.last_used = 0;
            s.lut.rgba16f_data.clear();
        }
    }

    size_t CacheEntryCount() const noexcept override {
        std::lock_guard<std::mutex> lk(mtx_);
        size_t count = 0;
        for (const auto& s : cache_) {
            if (s.valid) ++count;
        }
        return count;
    }

private:
    struct CacheSlot {
        bool       valid = false;
        uint64_t   last_used = 0;
        BakedLut3D lut{};
    };

    static BakedLut3D BakeLut3D(const Lut3DKey& key,
                                qv::core::ColorPrimaries src_prim,
                                const uint8_t* src_icc, uint32_t src_icc_sz,
                                const uint8_t* dst_icc, uint32_t dst_icc_sz,
                                const uint8_t* proof_icc, uint32_t proof_icc_sz,
                                RenderingIntent intent) {
        BakedLut3D out{};
        out.key = key;
        out.dim = key.dim;
        out.is_identity = false;
        out.has_gamut_mask = key.gamut_warning;

        ScopedLcmsProfile owned_src_prof{};
        cmsHPROFILE src_h = nullptr;
        if (src_icc && src_icc_sz > 0) {
            owned_src_prof.h = cmsOpenProfileFromMem(src_icc, src_icc_sz);
            src_h = owned_src_prof.h;
        }
        if (!src_h) {
            src_h = GetCachedBuiltInProfile(src_prim);
        }

        ScopedLcmsProfile owned_dst_prof{};
        cmsHPROFILE dst_h = nullptr;
        if (dst_icc && dst_icc_sz > 0) {
            owned_dst_prof.h = cmsOpenProfileFromMem(dst_icc, dst_icc_sz);
            dst_h = owned_dst_prof.h;
        }
        if (!dst_h) {
            dst_h = GetCachedBuiltInProfile(qv::core::ColorPrimaries::SRGB);
        }

        ScopedLcmsProfile owned_proof_prof{};
        cmsHPROFILE proof_h = nullptr;
        if (key.soft_proof || key.gamut_warning) {
            if (proof_icc && proof_icc_sz > 0) {
                owned_proof_prof.h = cmsOpenProfileFromMem(proof_icc, proof_icc_sz);
                proof_h = owned_proof_prof.h;
                if (proof_h && cmsGetDeviceClass(proof_h) == cmsSigInputClass) {
                    out.is_identity = true;
                    out.proof_rejected = true;
                    return out;
                }
            }
            if (!proof_h) {
                // Default soft-proof target when no custom proof ICC is provided: sRGB display gamut.
                proof_h = GetCachedBuiltInProfile(qv::core::ColorPrimaries::SRGB);
            }
        }

        if (!src_h || !dst_h) {
            out.is_identity = true;
            return out;
        }

        // Use cmsFLAGS_NOOPTIMIZE: we are baking a 33^3/65^3 GPU LUT directly, so skip lcms2's
        // internal ~10 ms 3D CLUT pre-optimization pass!
        ScopedLcmsTransform xform{};
        if (key.soft_proof && proof_h) {
            xform.h = cmsCreateProofingTransform(
                src_h, TYPE_RGB_16,
                dst_h, TYPE_RGB_16,
                proof_h,
                INTENT_RELATIVE_COLORIMETRIC,
                INTENT_RELATIVE_COLORIMETRIC,
                cmsFLAGS_SOFTPROOFING | cmsFLAGS_BLACKPOINTCOMPENSATION | cmsFLAGS_NOOPTIMIZE);
        } else {
            xform.h = cmsCreateTransform(
                src_h, TYPE_RGB_16,
                dst_h, TYPE_RGB_16,
                ToLcmsIntent(intent),
                cmsFLAGS_BLACKPOINTCOMPENSATION | cmsFLAGS_NOOPTIMIZE);
        }

        if (!xform.h) {
            out.is_identity = true;
            return out;
        }

        const uint32_t dim = key.dim;
        const size_t num_pts = static_cast<size_t>(dim) * dim * dim;
        std::vector<uint16_t> in_u16(num_pts * 3u);
        std::vector<uint16_t> out_u16(num_pts * 3u);

        const uint32_t max_idx = dim - 1u;
        size_t idx = 0;
        for (uint32_t b = 0; b < dim; ++b) {
            const uint16_t ub = static_cast<uint16_t>((b * 65535u + max_idx / 2u) / max_idx);
            for (uint32_t g = 0; g < dim; ++g) {
                const uint16_t ug = static_cast<uint16_t>((g * 65535u + max_idx / 2u) / max_idx);
                for (uint32_t r = 0; r < dim; ++r) {
                    in_u16[idx++] = static_cast<uint16_t>((r * 65535u + max_idx / 2u) / max_idx);
                    in_u16[idx++] = ug;
                    in_u16[idx++] = ub;
                }
            }
        }

        cmsDoTransform(xform.h, in_u16.data(), out_u16.data(), static_cast<cmsUInt32Number>(num_pts));

        // Optional gamut-warning alpha mask (audit 02#10: matrix D50 XYZ tolerance 0.005, LUT roundtrip 0.002).
        std::vector<uint8_t> oob_mask;
        if (key.gamut_warning && proof_h) {
            oob_mask.assign(num_pts, 0u);
            bool used_d50_matrix = false;
            if (IsProfileMatrixShaper(proof_h)) {
                const auto* r_xyz = static_cast<const cmsCIEXYZ*>(cmsReadTag(proof_h, cmsSigRedColorantTag));
                const auto* g_xyz = static_cast<const cmsCIEXYZ*>(cmsReadTag(proof_h, cmsSigGreenColorantTag));
                const auto* b_xyz = static_cast<const cmsCIEXYZ*>(cmsReadTag(proof_h, cmsSigBlueColorantTag));
                if (r_xyz && g_xyz && b_xyz) {
                    ColorMatrix3 mat{{{static_cast<float>(r_xyz->X), static_cast<float>(g_xyz->X), static_cast<float>(b_xyz->X)},
                                      {static_cast<float>(r_xyz->Y), static_cast<float>(g_xyz->Y), static_cast<float>(b_xyz->Y)},
                                      {static_cast<float>(r_xyz->Z), static_cast<float>(g_xyz->Z), static_cast<float>(b_xyz->Z)}}};
                    ColorMatrix3 inv_mat{};
                    if (InvertColorMatrix(mat, inv_mat)) {
                        ScopedLcmsProfile xyz_prof{cmsCreateXYZProfile()};
                        ScopedLcmsTransform xyz_xf{xyz_prof.h ? cmsCreateTransform(
                            src_h, TYPE_RGB_16, xyz_prof.h, TYPE_XYZ_FLT,
                            INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOOPTIMIZE) : nullptr};
                        if (xyz_xf.h) {
                            std::vector<float> xyz_out(num_pts * 3u);
                            cmsDoTransform(xyz_xf.h, in_u16.data(), xyz_out.data(), static_cast<cmsUInt32Number>(num_pts));
                            constexpr float kTol = 0.005f;
                            for (size_t i = 0; i < num_pts; ++i) {
                                const float X = xyz_out[i * 3u + 0u], Y = xyz_out[i * 3u + 1u], Z = xyz_out[i * 3u + 2u];
                                const float dr = inv_mat.m[0][0] * X + inv_mat.m[0][1] * Y + inv_mat.m[0][2] * Z;
                                const float dg = inv_mat.m[1][0] * X + inv_mat.m[1][1] * Y + inv_mat.m[1][2] * Z;
                                const float db = inv_mat.m[2][0] * X + inv_mat.m[2][1] * Y + inv_mat.m[2][2] * Z;
                                if (dr < -kTol || dr > 1.0f + kTol || dg < -kTol || dg > 1.0f + kTol || db < -kTol || db > 1.0f + kTol) {
                                    oob_mask[i] = 1u;
                                }
                            }
                            used_d50_matrix = true;
                        }
                    }
                }
            }
            if (!used_d50_matrix) {
                constexpr uint32_t kTolU16 = 131u; // 0.002 * 65535
                ScopedLcmsTransform fwd{cmsCreateTransform(src_h, TYPE_RGB_16, proof_h, TYPE_RGB_16,
                                                           INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOOPTIMIZE)};
                ScopedLcmsTransform rev{cmsCreateTransform(proof_h, TYPE_RGB_16, src_h, TYPE_RGB_16,
                                                           INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOOPTIMIZE)};
                if (fwd.h && rev.h) {
                    std::vector<uint16_t> proof_u16(num_pts * 3u), rt_u16(num_pts * 3u);
                    cmsDoTransform(fwd.h, in_u16.data(), proof_u16.data(), static_cast<cmsUInt32Number>(num_pts));
                    cmsDoTransform(rev.h, proof_u16.data(), rt_u16.data(), static_cast<cmsUInt32Number>(num_pts));
                    for (size_t i = 0; i < num_pts; ++i) {
                        const uint32_t dr = (rt_u16[i * 3u + 0u] > in_u16[i * 3u + 0u]) ? (rt_u16[i * 3u + 0u] - in_u16[i * 3u + 0u]) : (in_u16[i * 3u + 0u] - rt_u16[i * 3u + 0u]);
                        const uint32_t dg = (rt_u16[i * 3u + 1u] > in_u16[i * 3u + 1u]) ? (rt_u16[i * 3u + 1u] - in_u16[i * 3u + 1u]) : (in_u16[i * 3u + 1u] - rt_u16[i * 3u + 1u]);
                        const uint32_t db = (rt_u16[i * 3u + 2u] > in_u16[i * 3u + 2u]) ? (rt_u16[i * 3u + 2u] - in_u16[i * 3u + 2u]) : (in_u16[i * 3u + 2u] - rt_u16[i * 3u + 2u]);
                        if (std::max({dr, dg, db}) > kTolU16) oob_mask[i] = 1u;
                    }
                }
            }
        }

        // Fast 65536-entry uint16->FP16 table (initialized once, eliminates 108k float->half bit ops).
        static uint16_t s_u16_to_half[65536]{};
        static std::once_flag s_half_once;
        std::call_once(s_half_once, []() {
            constexpr float kInv65535 = 1.0f / 65535.0f;
            for (uint32_t v = 0; v < 65536u; ++v) {
                s_u16_to_half[v] = FloatToHalf(static_cast<float>(v) * kInv65535);
            }
        });
        constexpr uint16_t kHalfZero = 0x0000u;
        constexpr uint16_t kHalfOne  = 0x3C00u;

        out.rgba16f_data.resize(num_pts * 4u);
        for (size_t i = 0; i < num_pts; ++i) {
            out.rgba16f_data[i * 4u + 0u] = s_u16_to_half[out_u16[i * 3u + 0u]];
            out.rgba16f_data[i * 4u + 1u] = s_u16_to_half[out_u16[i * 3u + 1u]];
            out.rgba16f_data[i * 4u + 2u] = s_u16_to_half[out_u16[i * 3u + 2u]];
            out.rgba16f_data[i * 4u + 3u] = (!oob_mask.empty() && oob_mask[i] != 0u) ? kHalfOne : kHalfZero;
        }
        return out;
    }

    static cmsHPROFILE GetCachedBuiltInProfile(qv::core::ColorPrimaries prim) noexcept {
        static ScopedLcmsProfile s_profs[7]{};
        static std::once_flag s_once[7]{};
        size_t idx = static_cast<size_t>(prim);
        if (idx >= 7u) idx = 0u;
        std::call_once(s_once[idx], [idx, prim]() {
            s_profs[idx].h = CreateBuiltInPrimariesProfile(prim);
        });
        return s_profs[idx].h;
    }

    mutable std::mutex mtx_;
    CacheSlot          cache_[kMaxLutCacheSlots]{};
    uint64_t           use_counter_ = 0;
    BakedLut3D         identity_lut_{};
    BakedLut3D         rejected_lut_{};
};

} // namespace

float DisplayColorProfile::EffectiveSdrWhiteNits() const noexcept {
    return (IsFiniteBits(sdr_white_nits) && sdr_white_nits > 0.0f) ? sdr_white_nits : 80.0f;
}

float DisplayColorProfile::EffectivePeakNits(float peak_nits_override) const noexcept {
    if (IsFiniteBits(peak_nits_override) && peak_nits_override > 0.0f) {
        return peak_nits_override;
    }
    const float white = EffectiveSdrWhiteNits();
    float peak = (IsFiniteBits(max_luminance_nits) && max_luminance_nits > white)
                     ? max_luminance_nits
                     : white;
    if (is_hdr_active && peak < 400.0f) {
        peak = 1000.0f;
    }
    return peak;
}

float DisplayColorProfile::HdrHeadroomStops(float peak_nits_override) const noexcept {
    const float white = EffectiveSdrWhiteNits();
    if ((!is_hdr_active && peak_nits_override <= 0.0f) || white <= 0.0f) {
        return 0.0f;
    }
    const float ratio = EffectivePeakNits(peak_nits_override) / white;
    return (ratio > 1.0f) ? std::log2(ratio) : 0.0f;
}

bool Lut3DKey::operator==(const Lut3DKey& o) const noexcept {
    return src_icc_hash64 == o.src_icc_hash64 &&
           dst_icc_hash64 == o.dst_icc_hash64 &&
           proof_icc_hash64 == o.proof_icc_hash64 &&
           src_primaries == o.src_primaries &&
           fallback_space == o.fallback_space &&
           intent == o.intent &&
           dim == o.dim &&
           soft_proof == o.soft_proof &&
           gamut_warning == o.gamut_warning &&
           dst_is_scrgb == o.dst_is_scrgb;
}

bool ValidateIccProfileBytes(const uint8_t* data, size_t size,
                             bool reject_input_class) noexcept {
    if (!data || size < 132u || size > 16u * 1024u * 1024u) {
        return false;
    }
    // Check 'acsp' signature at bytes [36..39]
    if (ReadBe32(data + 36u) != kIccSigAcsp) {
        return false;
    }
    // Reject input-class ('scnr') profiles when used as soft-proof / gamut-warning target
    if (reject_input_class && ReadBe32(data + 12u) == kIccSigScnr) {
        return false;
    }
    const uint32_t tag_count = ReadBe32(data + 128u);
    if (tag_count > 1024u) {
        return false;
    }
    const size_t table_end = 132u + static_cast<size_t>(tag_count) * 12u;
    if (table_end > size) {
        return false;
    }
    for (uint32_t i = 0; i < tag_count; ++i) {
        const uint8_t* entry = data + 132u + static_cast<size_t>(i) * 12u;
        const uint32_t tag_off = ReadBe32(entry + 4u);
        const uint32_t tag_sz = ReadBe32(entry + 8u);
        if (static_cast<uint64_t>(tag_off) + static_cast<uint64_t>(tag_sz) > size) {
            return false;
        }
    }
    return true;
}

uint64_t HashIccBytes64(const uint8_t* data, size_t size) noexcept {
    if (!data || size == 0) return 0ull;
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < size; ++i) {
        h ^= static_cast<uint64_t>(data[i]);
        h *= 1099511628211ull;
    }
    return h ? h : 1ull;
}

float ParseIccLumiTagNits(const uint8_t* data, size_t size) noexcept {
    if (!ValidateIccProfileBytes(data, size, false)) return 0.0f;
    const uint32_t tag_count = ReadBe32(data + 128u);
    for (uint32_t i = 0; i < tag_count; ++i) {
        const uint8_t* entry = data + 132u + static_cast<size_t>(i) * 12u;
        if (ReadBe32(entry) != kIccSigLumi) continue;
        const uint32_t off = ReadBe32(entry + 4u);
        const uint32_t sz = ReadBe32(entry + 8u);
        if (sz < 20u || static_cast<uint64_t>(off) + 20u > size) return 0.0f;
        // XYZType: bytes 0..3 'XYZ ', 4..7 reserved, 8..11 X, 12..15 Y (s15Fixed16Number)
        const int32_t y_fixed = static_cast<int32_t>(ReadBe32(data + off + 12u));
        const float nits = static_cast<float>(y_fixed) / 65536.0f;
        return (IsFiniteBits(nits) && nits > 0.0f) ? nits : 0.0f;
    }
    return 0.0f;
}

float ComputeGainMapWeight(const qv::core::GainMapData& gm, float display_headroom_stops) noexcept {
    if (!IsFiniteBits(display_headroom_stops) || display_headroom_stops <= 0.01f) {
        return 0.0f;
    }
    const float cap_range = gm.hdr_capacity_max - gm.hdr_capacity_min;
    if (!(cap_range > 0.001f)) {
        return 0.0f;
    }
    const float w = std::clamp((display_headroom_stops - gm.hdr_capacity_min) / cap_range, 0.0f, 1.0f);
    return gm.base_is_hdr ? -(1.0f - w) : w;
}

std::unique_ptr<ColorPipeline> CreateLcmsColorPipeline() {
    return std::make_unique<LcmsColorPipeline>();
}

} // namespace qv::codecs
