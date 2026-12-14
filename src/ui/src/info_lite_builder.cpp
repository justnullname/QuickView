#include "qv_ui/info_panel.h"
#include "info_panel_internal.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace qv::ui {

namespace {

std::string StripQualityFromDetails(std::string_view details) {
    std::string out(details);
    size_t pos = out.find("Q~");
    if (pos == std::string::npos) pos = out.find("Q=");
    if (pos == std::string::npos) return out;

    size_t end = pos + 2u;
    while (end < out.size() && out[end] >= '0' && out[end] <= '9') ++end;
    while (end < out.size() && out[end] == ' ') ++end;
    if (pos > 0u && out[pos - 1u] == ' ') --pos;
    out.erase(pos, end - pos);

    while (true) {
        const size_t dbl = out.find("  ");
        if (dbl == std::string::npos) break;
        out.erase(dbl, 1u);
    }
    while (!out.empty() && out.front() == ' ') out.erase(out.begin());
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string FormatLiteDiskBytes(uint64_t bytes) {
    char buf[48]{};
    if (bytes >= 1024ull * 1024ull) {
        std::snprintf(buf, sizeof(buf), "%.2fMB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else if (bytes >= 1024ull) {
        std::snprintf(buf, sizeof(buf), "%.2fKB", static_cast<double>(bytes) / 1024.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%lluB", static_cast<unsigned long long>(bytes));
    }
    return buf;
}

std::string FormatLitePosition(const InfoPanelData& data) {
    char buf[64]{};
    if (data.queue_total > 0u) {
        if (data.page_total > 1u) {
            std::snprintf(buf, sizeof(buf), "%u/%u (P%u/%u)",
                          static_cast<unsigned>(data.queue_index),
                          static_cast<unsigned>(data.queue_total),
                          static_cast<unsigned>(data.page_index > 0u ? data.page_index : 1u),
                          static_cast<unsigned>(data.page_total));
        } else {
            std::snprintf(buf, sizeof(buf), "%u/%u",
                          static_cast<unsigned>(data.queue_index),
                          static_cast<unsigned>(data.queue_total));
        }
        return buf;
    }
    if (data.page_total > 1u) {
        std::snprintf(buf, sizeof(buf), "P%u/%u",
                      static_cast<unsigned>(data.page_index > 0u ? data.page_index : 1u),
                      static_cast<unsigned>(data.page_total));
        return buf;
    }
    return {};
}

} // namespace

std::string InfoPanel::BuildCompactLine(const InfoPanelData& data,
                                        float avail_text_w_px,
                                        float font_size_px,
                                        const qv::rhi::ISdfUiBatcher* batcher) const {
    const std::string_view fname = data.file_name_utf8.empty()
                                       ? GetString(language_, StringId::OSD_NoImage)
                                       : std::string_view(data.file_name_utf8);

    // v6 animated Lite bar: "%u / %u   |   %u ms   |   %s   |   %u×%u   |   %s"
    if (data.is_animated) {
        const char* disp_name = "Keep";
        if (data.anim_disposal == 1u) disp_name = "BG";
        else if (data.anim_disposal == 2u) disp_name = "Prev";
        const unsigned fidx = static_cast<unsigned>(data.page_index > 0u ? data.page_index : 1u);
        char prefix[160]{};
        if (data.page_total > 0u) {
            std::snprintf(prefix, sizeof(prefix),
                          "%u / %u   |   %u ms   |   %s   |   %u\xC3\x97%u   |   ",
                          fidx, static_cast<unsigned>(data.page_total),
                          static_cast<unsigned>(data.anim_frame_delay_ms), disp_name,
                          static_cast<unsigned>(data.image_width), static_cast<unsigned>(data.image_height));
        } else {
            std::snprintf(prefix, sizeof(prefix),
                          "%u / ?   |   %u ms   |   %s   |   %u\xC3\x97%u   |   ",
                          fidx, static_cast<unsigned>(data.anim_frame_delay_ms), disp_name,
                          static_cast<unsigned>(data.image_width), static_cast<unsigned>(data.image_height));
        }
        const float prefix_w = detail::MeasureUtf8WidthInfo(prefix, font_size_px, batcher);
        const float max_name_w = std::max(font_size_px * 3.0f, avail_text_w_px - prefix_w);
        std::string out(prefix);
        out += MiddleEllipsizeUtf8(fname, max_name_w, font_size_px, batcher);
        return out;
    }

    const std::string_view sep = cfg_.lite_separator.empty()
                                     ? std::string_view(" \xC2\xB7 ")
                                     : std::string_view(cfg_.lite_separator);
    const std::string_view csv = cfg_.compare_mode ? std::string_view(cfg_.lite_items_compare)
                                                   : std::string_view(cfg_.lite_items_normal);

    struct Part {
        std::string text;
        bool        is_file = false;
    };
    std::vector<Part> parts;
    parts.reserve(10u);

    auto append_token = [&](std::string_view tok) {
        char buf[96]{};
        if (tok == "Zoom") {
            const int pct = std::max(1, static_cast<int>(std::lround(data.zoom_scale * 100.0f)));
            std::snprintf(buf, sizeof(buf), "%d%%", pct);
            parts.push_back(Part{buf, false});
        } else if (tok == "Position" || tok == "Progress") {
            std::string p = FormatLitePosition(data);
            if (!p.empty()) parts.push_back(Part{std::move(p), false});
        } else if (tok == "File") {
            parts.push_back(Part{std::string(fname), true});
        } else if (tok == "Rating") {
            if (data.rating_stars > 0u) {
                const unsigned stars = std::min<unsigned>(data.rating_stars, 5u);
                std::snprintf(buf, sizeof(buf), "%u\xE2\x98\x85", stars);
                parts.push_back(Part{buf, false});
            }
        } else if (tok == "Size") {
            if (data.image_width > 0u && data.image_height > 0u) {
                std::snprintf(buf, sizeof(buf), "%u\xC3\x97%u",
                              static_cast<unsigned>(data.image_width),
                              static_cast<unsigned>(data.image_height));
                parts.push_back(Part{buf, false});
            }
        } else if (tok == "Disk") {
            if (data.file_size_bytes > 0u) {
                parts.push_back(Part{FormatLiteDiskBytes(data.file_size_bytes), false});
            }
        } else if (tok == "Date") {
            if (!data.date_taken_utf8.empty()) parts.push_back(Part{data.date_taken_utf8, false});
        } else if (tok == "Format") {
            std::string fmt;
            if (!data.format_details_utf8.empty()) {
                const std::string compact = StripQualityFromDetails(data.format_details_utf8);
                if (!compact.empty()) fmt = "[" + compact + "]";
            }
            if (data.hdr_pro.is_hdr_content && !data.hdr_pro.dynamic_range_utf8.empty()) {
                if (!fmt.empty()) fmt += ' ';
                fmt += "[" + data.hdr_pro.dynamic_range_utf8 + "]";
            }
            if (!fmt.empty()) parts.push_back(Part{std::move(fmt), false});
        } else if (tok == "Sharp") {
            if (data.has_sharpness) {
                std::snprintf(buf, sizeof(buf), "S:%.0f", data.sharpness);
                parts.push_back(Part{buf, false});
            }
        } else if (tok == "Ent") {
            if (data.has_entropy) {
                std::snprintf(buf, sizeof(buf), "E:%.2f", data.entropy);
                parts.push_back(Part{buf, false});
            }
        } else if (tok == "BPP") {
            if (data.image_width > 0u && data.image_height > 0u && data.file_size_bytes > 0u) {
                const double bpp = (static_cast<double>(data.file_size_bytes) * 8.0) /
                                   (static_cast<double>(data.image_width) * static_cast<double>(data.image_height));
                std::snprintf(buf, sizeof(buf), "%.2fbpp", bpp);
                parts.push_back(Part{buf, false});
            }
        } else if (tok == "Camera") {
            if (!data.camera_utf8.empty()) parts.push_back(Part{data.camera_utf8, false});
        } else if (tok == "Exp") {
            if (!data.exposure_utf8.empty()) {
                std::string exp = data.exposure_utf8;
                if (!data.exposure_bias_utf8.empty()) {
                    exp += ' ';
                    exp += data.exposure_bias_utf8;
                }
                parts.push_back(Part{std::move(exp), false});
            }
        } else if (tok == "Lens") {
            if (!data.lens_utf8.empty()) parts.push_back(Part{data.lens_utf8, false});
        } else if (tok == "Focal") {
            if (!data.focal_utf8.empty()) parts.push_back(Part{data.focal_utf8, false});
        } else if (tok == "Profile") {
            if (!data.color_profile_utf8.empty()) parts.push_back(Part{data.color_profile_utf8, false});
        } else if (tok == "HDR") {
            if (!data.hdr_summary_utf8.empty()) parts.push_back(Part{data.hdr_summary_utf8, false});
        } else if (tok == "Flash") {
            if (!data.flash_utf8.empty()) parts.push_back(Part{data.flash_utf8, false});
        } else if (tok == "W.Bal") {
            if (!data.white_balance_utf8.empty()) parts.push_back(Part{data.white_balance_utf8, false});
        } else if (tok == "Meter") {
            if (!data.metering_mode_utf8.empty()) parts.push_back(Part{data.metering_mode_utf8, false});
        } else if (tok == "Prog") {
            if (!data.exposure_program_utf8.empty()) parts.push_back(Part{data.exposure_program_utf8, false});
        } else if (tok == "Program") {
            if (!data.software_utf8.empty()) parts.push_back(Part{data.software_utf8, false});
        } else if (tok == "GPS") {
            if (data.has_gps) {
                std::snprintf(buf, sizeof(buf), "GPS: %.5f, %.5f", data.gps_lat, data.gps_lon);
                parts.push_back(Part{buf, false});
            }
        } else if (tok == "RAW") {
            if (!data.raw_status_utf8.empty()) parts.push_back(Part{"RAW", false});
        }
    };

    if (!csv.empty()) {
        detail::ForEachCsvTokenInfo(csv, append_token);
    } else {
        append_token("File");
        append_token("Position");
        append_token("Size");
        append_token("Zoom");
        append_token("Disk");
    }

    if (parts.empty()) {
        return std::string(GetString(language_, StringId::OSD_NoImage));
    }

    float non_file_w = 0.0f;
    for (size_t i = 0u; i < parts.size(); ++i) {
        if (i > 0u) non_file_w += detail::MeasureUtf8WidthInfo(sep, font_size_px, batcher);
        if (!parts[i].is_file) non_file_w += detail::MeasureUtf8WidthInfo(parts[i].text, font_size_px, batcher);
    }
    const float max_name_w = std::max(font_size_px * 3.5f, avail_text_w_px - non_file_w);

    std::string line;
    for (size_t i = 0u; i < parts.size(); ++i) {
        if (i > 0u) line.append(sep);
        if (parts[i].is_file) {
            line += MiddleEllipsizeUtf8(parts[i].text, max_name_w, font_size_px, batcher);
        } else {
            line += parts[i].text;
        }
    }
    return line;
}

} // namespace qv::ui
