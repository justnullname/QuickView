#include "viewer_info_meta.h"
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

} // namespace qv::app
