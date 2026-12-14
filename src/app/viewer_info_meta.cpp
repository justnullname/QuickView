#include "viewer_info_meta.h"
#include "viewer_color_bridge.h"
#include "qv_codecs/color_pipeline.h"
#include "qv_codecs/image_metadata.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace qv::app {

namespace {

const char* FlashLabel(int16_t flash) noexcept {
    if (flash < 0) return "";
    const bool fired = (flash & 0x01) != 0;
    const int mode = (flash >> 3) & 0x03;
    if (!fired) {
        if (mode == 2) return "Off (Compulsory)";
        if (mode == 3) return "Off (Auto)";
        return "No Flash";
    }
    if (mode == 1) return "Fired (Compulsory)";
    if (mode == 3) return "Fired (Auto)";
    return "Fired";
}

const char* MeteringLabel(int16_t m) noexcept {
    switch (m) {
        case 1: return "Average";
        case 2: return "Center-Weighted";
        case 3: return "Spot";
        case 4: return "Multi-Spot";
        case 5: return "Pattern";
        case 6: return "Partial";
        default: return "";
    }
}

const char* ExposureProgramLabel(int16_t p) noexcept {
    switch (p) {
        case 1: return "Manual";
        case 2: return "Normal";
        case 3: return "Aperture Priority";
        case 4: return "Shutter Priority";
        case 5: return "Creative";
        case 6: return "Action";
        case 7: return "Portrait";
        case 8: return "Landscape";
        default: return "";
    }
}

} // namespace

std::string ExtractIccDescriptionUtf8(std::span<const uint8_t> icc_bytes) {
    return qv::codecs::ExtractIccDescriptionUtf8(icc_bytes);
}

std::string BuildFormatDetailsUtf8(std::span<const uint8_t> header_bytes,
                                   std::string_view loader_name,
                                   std::string_view file_path_utf8,
                                   qv::core::PixelFormat pix_fmt) {
    qv::codecs::MetadataProbeOptions opts{};
    opts.loader_name = loader_name;
    opts.file_path_utf8 = file_path_utf8;
    opts.pixel_format = pix_fmt;
    const auto meta = qv::codecs::ProbeImageMetadata(
        header_bytes.data(), header_bytes.size(), qv::codecs::FormatKind::Unknown, opts);
    return meta.format_details_utf8;
}

std::string BuildColorProfileUtf8(std::span<const uint8_t> icc_bytes,
                                  const qv::core::ColorMeta& color_meta,
                                  uint16_t exif_color_space,
                                  bool has_lut3d) {
    return qv::codecs::FormatColorProfileUtf8(icc_bytes, color_meta, exif_color_space, has_lut3d);
}

void ApplyExifToInfoPanelData(const qv::codecs::ExifData& ex, qv::ui::InfoPanelData& out) {
    out.camera_utf8.clear();
    out.exposure_utf8.clear();
    out.exposure_bias_utf8.clear();
    out.lens_utf8.clear();
    out.focal_utf8.clear();
    out.focal_35mm_utf8.clear();
    out.flash_utf8.clear();
    out.white_balance_utf8.clear();
    out.metering_mode_utf8.clear();
    out.exposure_program_utf8.clear();
    out.software_utf8.clear();
    out.date_taken_utf8.clear();

    if (!ex.valid) return;

    if (!ex.model.empty()) {
        if (!ex.make.empty() && ex.model.find(ex.make) == std::string::npos) {
            out.camera_utf8 = ex.make + " " + ex.model;
        } else {
            out.camera_utf8 = ex.model;
        }
    } else if (!ex.make.empty()) {
        out.camera_utf8 = ex.make;
    }

    char buf[64]{};
    auto append_exp = [&](std::string_view part) {
        if (part.empty()) return;
        if (!out.exposure_utf8.empty()) out.exposure_utf8 += "  ";
        out.exposure_utf8.append(part);
    };
    if (ex.iso_speed > 0u) {
        std::snprintf(buf, sizeof(buf), "ISO %u", static_cast<unsigned>(ex.iso_speed));
        append_exp(buf);
    }
    if (ex.f_number > 0.05) {
        std::snprintf(buf, sizeof(buf), "f/%.1f", ex.f_number);
        append_exp(buf);
    }
    if (ex.exposure_time > 0.0) {
        if (ex.exposure_time < 0.5) {
            const double denom = std::max(1.0, std::round(1.0 / ex.exposure_time));
            std::snprintf(buf, sizeof(buf), "1/%.0fs", denom);
        } else {
            std::snprintf(buf, sizeof(buf), "%.2fs", ex.exposure_time);
        }
        append_exp(buf);
    }

    if (ex.has_exposure_bias && std::fabs(ex.exposure_bias) >= 0.05) {
        std::snprintf(buf, sizeof(buf), "%+.1f EV", ex.exposure_bias);
        out.exposure_bias_utf8 = buf;
    }

    if (!ex.lens_model.empty()) {
        if (!ex.lens_make.empty() && ex.lens_model.find(ex.lens_make) == std::string::npos) {
            out.lens_utf8 = ex.lens_make + " " + ex.lens_model;
        } else {
            out.lens_utf8 = ex.lens_model;
        }
    } else if (!ex.lens_make.empty()) {
        out.lens_utf8 = ex.lens_make;
    }

    if (ex.focal_length > 0.1) {
        if (std::fabs(ex.focal_length - std::round(ex.focal_length)) < 0.05) {
            std::snprintf(buf, sizeof(buf), "%.0fmm", ex.focal_length);
        } else {
            std::snprintf(buf, sizeof(buf), "%.1fmm", ex.focal_length);
        }
        out.focal_utf8 = buf;
        if (ex.focal_length_35mm > 0u &&
            static_cast<int>(std::lround(ex.focal_length)) != static_cast<int>(ex.focal_length_35mm)) {
            std::snprintf(buf, sizeof(buf), "(%umm eq)", static_cast<unsigned>(ex.focal_length_35mm));
            out.focal_35mm_utf8 = buf;
        }
    }

    if (const char* fl = FlashLabel(ex.flash); fl[0] != '\0') out.flash_utf8 = fl;
    if (ex.white_balance == 0) out.white_balance_utf8 = "Auto";
    else if (ex.white_balance == 1) out.white_balance_utf8 = "Manual";
    if (const char* mm = MeteringLabel(ex.metering_mode); mm[0] != '\0') out.metering_mode_utf8 = mm;
    if (const char* ep = ExposureProgramLabel(ex.exposure_program); ep[0] != '\0') out.exposure_program_utf8 = ep;
    out.software_utf8 = ex.software;
    out.date_taken_utf8 = ex.date_time_original;
}

namespace {

const char* TransferName(qv::core::TransferFn t) noexcept {
    switch (t) {
        case qv::core::TransferFn::SRGB: return "sRGB";
        case qv::core::TransferFn::Linear: return "Linear";
        case qv::core::TransferFn::PQ: return "PQ";
        case qv::core::TransferFn::HLG: return "HLG";
        case qv::core::TransferFn::Gamma22: return "Gamma 2.2";
        case qv::core::TransferFn::Gamma28: return "Gamma 2.8";
        case qv::core::TransferFn::Rec709: return "Rec.709";
        default: return "";
    }
}

const char* PrimariesName(qv::core::ColorPrimaries p) noexcept {
    switch (p) {
        case qv::core::ColorPrimaries::SRGB: return "sRGB";
        case qv::core::ColorPrimaries::DisplayP3: return "Display P3";
        case qv::core::ColorPrimaries::Rec2020: return "Rec.2020";
        case qv::core::ColorPrimaries::AdobeRGB: return "Adobe RGB";
        case qv::core::ColorPrimaries::ProPhoto: return "ProPhoto RGB";
        case qv::core::ColorPrimaries::ACES: return "ACES";
        default: return "";
    }
}

std::string FormatHdrNitsStr(float nits) {
    if (!(nits > 0.0f)) return {};
    char buf[32]{};
    std::snprintf(buf, sizeof(buf),
                  (nits >= 1000.0f || std::floor(nits) == nits) ? "%.0f nits" : "%.1f nits",
                  static_cast<double>(nits));
    return buf;
}

int SampleLumaAt(const qv::core::PixelFrame& f, const uint8_t* row, uint32_t x) noexcept {
    switch (f.format) {
        case qv::core::PixelFormat::BGRA8:
        case qv::core::PixelFormat::BGRX8: { const uint8_t* p = row + x * 4u; return (54 * p[2] + 183 * p[1] + 19 * p[0]) >> 8; }
        case qv::core::PixelFormat::RGBA8: { const uint8_t* p = row + x * 4u; return (54 * p[0] + 183 * p[1] + 19 * p[2]) >> 8; }
        case qv::core::PixelFormat::RGBA16U: { const auto* u = reinterpret_cast<const uint16_t*>(row) + x * 4u; return (54 * (u[0] >> 8u) + 183 * (u[1] >> 8u) + 19 * (u[2] >> 8u)) >> 8; }
        case qv::core::PixelFormat::RGBA32F: { const auto* fp = reinterpret_cast<const float*>(row) + x * 4u; return static_cast<int>(std::clamp((fp[0] * 0.299f + fp[1] * 0.587f + fp[2] * 0.114f) * 255.0f, 0.0f, 255.0f)); }
        case qv::core::PixelFormat::GRAY8:
        case qv::core::PixelFormat::NV12:
        case qv::core::PixelFormat::YUV420P8:
        case qv::core::PixelFormat::YUV444P8: return static_cast<int>(row[x]);
        case qv::core::PixelFormat::P010:
        case qv::core::PixelFormat::YUV444P10: return static_cast<int>(reinterpret_cast<const uint16_t*>(row)[x] >> 8u);
        default: return 0;
    }
}

bool SupportsLumaSampling(qv::core::PixelFormat fmt) noexcept {
    using PF = qv::core::PixelFormat;
    return fmt == PF::BGRA8 || fmt == PF::BGRX8 || fmt == PF::RGBA8 || fmt == PF::RGBA16U ||
           fmt == PF::RGBA32F || fmt == PF::GRAY8 || fmt == PF::NV12 || fmt == PF::YUV420P8 ||
           fmt == PF::YUV444P8 || fmt == PF::P010 || fmt == PF::YUV444P10;
}

} // namespace

void PopulateHdrProInfo(const ViewerColorBridge* color_bridge,
                        const qv::codecs::ImageMetadata* ready_meta,
                        qv::core::PixelFormat pix_fmt,
                        const qv::core::AppConfig* cfg,
                        qv::ui::InfoPanelData& out) {
    out.hdr_pro = {};
    out.hdr_summary_utf8.clear();
    if (!color_bridge) return;

    const auto& cm = color_bridge->FrameColorMeta();
    const bool has_gm = color_bridge->HasGainMap();
    const bool is_hdr =
        color_bridge->IsHdrOutputActive() || has_gm ||
        (ready_meta && ready_meta->is_hdr) ||
        pix_fmt == qv::core::PixelFormat::RGBA16F ||
        pix_fmt == qv::core::PixelFormat::RGBA32F ||
        cm.transfer == qv::core::TransferFn::PQ ||
        cm.transfer == qv::core::TransferFn::HLG ||
        cm.transfer == qv::core::TransferFn::Linear;

    auto& hp = out.hdr_pro;
    hp.is_hdr_content = is_hdr;
    if (!is_hdr) return;

    const float cll = (cm.max_cll_nits > 0.0f) ? cm.max_cll_nits : (ready_meta ? ready_meta->max_cll_nits : 0.0f);
    const float fall = (cm.max_fall_nits > 0.0f) ? cm.max_fall_nits : (ready_meta ? ready_meta->max_fall_nits : 0.0f);
    char hbuf[96]{};
    if (cll > 0.0f && fall > 0.0f) {
        std::snprintf(hbuf, sizeof(hbuf), "HDR (%.0f nits \xC2\xB7 CLL %.0f / FALL %.0f)",
                      static_cast<double>(color_bridge->EffectivePeakNits()),
                      static_cast<double>(cll), static_cast<double>(fall));
    } else if (cll > 0.0f) {
        std::snprintf(hbuf, sizeof(hbuf), "HDR (%.0f nits \xC2\xB7 CLL %.0f)",
                      static_cast<double>(color_bridge->EffectivePeakNits()),
                      static_cast<double>(cll));
    } else {
        std::snprintf(hbuf, sizeof(hbuf), "HDR (%.0f nits)",
                      static_cast<double>(color_bridge->EffectivePeakNits()));
    }
    out.hdr_summary_utf8 = hbuf;

    const auto eff_transfer = (cm.transfer != qv::core::TransferFn::Unknown)
                                  ? cm.transfer
                                  : (ready_meta ? ready_meta->transfer : qv::core::TransferFn::Unknown);
    const auto eff_primaries = (cm.primaries != qv::core::ColorPrimaries::Unknown)
                                   ? cm.primaries
                                   : (ready_meta ? ready_meta->primaries : qv::core::ColorPrimaries::Unknown);

    if (has_gm || out.format_details_utf8.find("Ultra HDR") != std::string::npos) {
        hp.dynamic_range_utf8 = "Ultra HDR (Gain Map)";
    } else if (eff_transfer == qv::core::TransferFn::PQ) {
        hp.dynamic_range_utf8 = "HDR10 (PQ)";
    } else if (eff_transfer == qv::core::TransferFn::HLG) {
        hp.dynamic_range_utf8 = "HLG";
    } else if (eff_transfer == qv::core::TransferFn::Linear ||
               pix_fmt == qv::core::PixelFormat::RGBA16F ||
               pix_fmt == qv::core::PixelFormat::RGBA32F) {
        hp.dynamic_range_utf8 = "HDR (Linear)";
    } else {
        hp.dynamic_range_utf8 = "HDR";
    }

    uint8_t bits = cm.nominal_bits;
    if (bits == 0u && ready_meta) bits = ready_meta->bit_depth;
    if (bits == 0u) {
        if (pix_fmt == qv::core::PixelFormat::RGBA32F) bits = 32u;
        else if (pix_fmt == qv::core::PixelFormat::RGBA16F || pix_fmt == qv::core::PixelFormat::RGBA16U) bits = 16u;
        else if (pix_fmt == qv::core::PixelFormat::P010 || pix_fmt == qv::core::PixelFormat::YUV444P10) bits = 10u;
    }
    if (bits > 0u) {
        char bbuf[32]{};
        const bool is_flt = (pix_fmt == qv::core::PixelFormat::RGBA16F ||
                             pix_fmt == qv::core::PixelFormat::RGBA32F ||
                             eff_transfer == qv::core::TransferFn::Linear);
        std::snprintf(bbuf, sizeof(bbuf), is_flt ? "%u-bit Float" : "%u-bit", static_cast<unsigned>(bits));
        hp.bit_depth_utf8 = bbuf;
    }

    hp.transfer_utf8 = TransferName(eff_transfer);
    if (out.color_profile_utf8.empty()) {
        hp.gamut_utf8 = PrimariesName(eff_primaries);
    }
    hp.max_cll_utf8 = FormatHdrNitsStr(cll);
    hp.max_fall_utf8 = FormatHdrNitsStr(fall);
    hp.pipeline_utf8 = color_bridge->IsHdrOutputActive()
                           ? "[HDR Direct] DirectComposition scRGB (FP16)"
                           : "[SDR Fallback] GPU Tone Mapped to SDR";
    if (color_bridge->FramePeakScRgb() > 0.0f) {
        hp.image_peak_utf8 = FormatHdrNitsStr(color_bridge->FramePeakScRgb() * 80.0f);
    }

    const auto& ds = color_bridge->DisplayState();
    const float override_nits = cfg ? cfg->hdr_peak_nits_override : 0.0f;
    const float sdr_w = ds.EffectiveSdrWhiteNits();
    const float peak_n = ds.EffectivePeakNits(override_nits);
    char dbuf[96]{};
    std::snprintf(dbuf, sizeof(dbuf), "%.2fx (%.0f SDR / %.0f Max / %.0f Full)%s",
                  static_cast<double>(peak_n / std::max(1.0f, sdr_w)),
                  static_cast<double>(sdr_w), static_cast<double>(peak_n),
                  static_cast<double>(peak_n),
                  (override_nits > 0.0f) ? " (Override)" : "");
    hp.display_headroom_utf8 = dbuf;

    if (has_gm) {
        hp.has_gain_map = true;
        const auto& gm = color_bridge->FrameGainMapMeta();
        const float stops = ds.HdrHeadroomStops(override_nits);
        const float weight = qv::codecs::ComputeGainMapWeight(gm, stops);
        const bool hdr_en = !cfg || cfg->hdr_enabled;
        hp.gain_map_applied = hdr_en && ds.is_hdr_active && (weight > 0.001f);
        const float min_r = std::exp2(gm.hdr_capacity_min);
        const float max_r = std::exp2(std::max(gm.hdr_capacity_max, gm.hdr_capacity_min));
        char rbuf[64]{};
        std::snprintf(rbuf, sizeof(rbuf), "Min %.2fx, Max %.2fx",
                      static_cast<double>(min_r), static_cast<double>(max_r));
        hp.gain_ratio_utf8 = rbuf;
        char wbuf[64]{};
        std::snprintf(wbuf, sizeof(wbuf), "%.2f (%.2f st target)",
                      static_cast<double>(weight), static_cast<double>(stops));
        hp.gain_blend_utf8 = wbuf;
        if (gm.hdr_capacity_max > 0.0f) {
            char abuf[32]{};
            std::snprintf(abuf, sizeof(abuf), "Alt %+.2f st", static_cast<double>(gm.hdr_capacity_max));
            hp.alt_headroom_utf8 = abuf;
        }
    }
}

double ComputeShannonEntropyFromLumaHist(const uint32_t hist_luma[256], uint32_t total_pixels) noexcept {
    if (!hist_luma) return 0.0;
    uint64_t total = total_pixels;
    if (total == 0ull) {
        for (int i = 0; i < 256; ++i) total += hist_luma[i];
    }
    if (total == 0ull) return 0.0;
    const double inv_total = 1.0 / static_cast<double>(total);
    double entropy = 0.0;
    for (int i = 0; i < 256; ++i) {
        if (hist_luma[i] == 0u) continue;
        const double p = static_cast<double>(hist_luma[i]) * inv_total;
        entropy -= p * std::log2(p);
    }
    return entropy;
}

bool ComputeSampledLaplacianSharpness(const qv::core::PixelFrame& frame, double& out_sharpness) noexcept {
    out_sharpness = 0.0;
    if (!frame.IsValid() || frame.width <= 2u || frame.height <= 2u ||
        !frame.planes[0].ptr || frame.planes[0].stride == 0u ||
        !SupportsLumaSampling(frame.format)) {
        return false;
    }
    const uint32_t step = std::max<uint32_t>(1u, std::max(frame.width, frame.height) / 256u);
    const uint8_t* base = frame.planes[0].ptr;
    const size_t stride = frame.planes[0].stride;
    double sum_sq = 0.0;
    uint64_t count = 0u;
    for (uint32_t y = 1u; y + 1u < frame.height; y += step) {
        const uint8_t* r_prev = base + static_cast<size_t>(y - 1u) * stride;
        const uint8_t* r_curr = base + static_cast<size_t>(y) * stride;
        const uint8_t* r_next = base + static_cast<size_t>(y + 1u) * stride;
        for (uint32_t x = 1u; x + 1u < frame.width; x += step) {
            const int c = SampleLumaAt(frame, r_curr, x);
            const int l = SampleLumaAt(frame, r_curr, x - 1u);
            const int r = SampleLumaAt(frame, r_curr, x + 1u);
            const int u = SampleLumaAt(frame, r_prev, x);
            const int d = SampleLumaAt(frame, r_next, x);
            const int lap = (u + d + l + r) - 4 * c;
            sum_sq += static_cast<double>(lap) * static_cast<double>(lap);
            ++count;
        }
    }
    if (count == 0u) return false;
    out_sharpness = sum_sq / static_cast<double>(count);
    return true;
}

} // namespace qv::app
