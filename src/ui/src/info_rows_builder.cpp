#include "qv_ui/info_panel.h"
#include "info_panel_internal.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace qv::ui {

namespace detail {

float MeasureUtf8WidthInfo(std::string_view text, float font_size_px,
                           const qv::rhi::ISdfUiBatcher* batcher) noexcept {
    if (text.empty()) return 0.0f;
    if (batcher) return batcher->MeasureTextWidthPx(text, font_size_px);
    float units = 0.0f;
    for (size_t i = 0; i < text.size();) {
        const uint8_t b = static_cast<uint8_t>(text[i]);
        if (b < 0x80u) {
            units += (b == ' ' || b == '.' || b == ':' || b == '/' || b == 'i' || b == 'l') ? 0.34f : 0.56f;
            i += 1u;
        } else if ((b & 0xE0u) == 0xC0u) {
            units += 0.62f;
            i += 2u;
        } else if ((b & 0xF0u) == 0xE0u) {
            units += 1.0f;
            i += 3u;
        } else {
            units += 1.0f;
            i += 4u;
        }
    }
    return units * font_size_px;
}

static std::vector<size_t> CollectUtf8BoundsInfo(std::string_view s) {
    std::vector<size_t> pos;
    pos.reserve(s.size() + 1u);
    for (size_t i = 0; i < s.size();) {
        pos.push_back(i);
        const uint8_t b = static_cast<uint8_t>(s[i]);
        if (b < 0x80u) i += 1u;
        else if ((b & 0xE0u) == 0xC0u) i += std::min<size_t>(2u, s.size() - i);
        else if ((b & 0xF0u) == 0xE0u) i += std::min<size_t>(3u, s.size() - i);
        else i += std::min<size_t>(4u, s.size() - i);
    }
    pos.push_back(s.size());
    return pos;
}

std::string EndEllipsizeUtf8Info(std::string_view utf8, float max_w_px, float font_size_px,
                                 const qv::rhi::ISdfUiBatcher* batcher, bool& out_truncated) {
    out_truncated = false;
    if (utf8.empty() || max_w_px <= 1.0f) return std::string(utf8);
    if (MeasureUtf8WidthInfo(utf8, font_size_px, batcher) <= max_w_px) {
        return std::string(utf8);
    }
    out_truncated = true;
    const auto bounds = CollectUtf8BoundsInfo(utf8);
    if (bounds.size() <= 2u) return "...";
    size_t lo = 0u;
    size_t hi = bounds.size() - 1u;
    std::string best = "...";
    while (lo < hi) {
        const size_t mid = (lo + hi + 1u) / 2u;
        std::string cand(utf8.substr(0u, bounds[mid]));
        cand += "...";
        if (MeasureUtf8WidthInfo(cand, font_size_px, batcher) <= max_w_px) {
            best = std::move(cand);
            lo = mid;
        } else {
            hi = mid - 1u;
        }
    }
    return best;
}

std::string_view TrimAsciiInfo(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1u);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1u);
    return s;
}

bool HasCsvTokenInfo(std::string_view csv, std::string_view target) noexcept {
    if (csv.empty()) return true;
    bool found = false;
    ForEachCsvTokenInfo(csv, [&](std::string_view tok) {
        if (tok == target) found = true;
    });
    return found;
}

void PushInfoRowItem(std::vector<InfoPanelRow>& rows,
                     Language lang,
                     float value_max_w_px,
                     float font_size_px,
                     const qv::rhi::ISdfUiBatcher* batcher,
                     float s,
                     bool& io_first_row,
                     std::string_view icon_id,
                     std::string_view key,
                     std::string value,
                     std::string value_sub,
                     std::string copy_payload,
                     StringId copy_osd_id,
                     std::string tooltip_text,
                     bool is_hdr_pro_toggle) {
    if (value.empty()) return;
    InfoPanelRow r{};
    r.icon_id = icon_id;
    r.label.assign(InfoPanel::LocalizedFieldLabel(lang, key));
    r.value_sub = std::move(value_sub);
    r.is_hdr_pro_toggle = is_hdr_pro_toggle;
    if (!is_hdr_pro_toggle) {
        r.copy_payload = copy_payload.empty()
                             ? (r.value_sub.empty() ? value : (value + " " + r.value_sub))
                             : std::move(copy_payload);
    }
    r.copy_label = r.label;
    r.copy_osd_id = copy_osd_id;

    (void)s;
    io_first_row = false;
    const float max_w = value_max_w_px;

    float main_max_w = max_w;
    float sub_max_w = 0.0f;
    if (!r.value_sub.empty() && max_w > DpToPx(24.0f, s)) {
        const float sub_natural = MeasureUtf8WidthInfo(r.value_sub, font_size_px, batcher) + DpToPx(6.0f, s);
        const float min_main = max_w * 0.42f;
        sub_max_w = std::min(sub_natural, std::max(0.0f, max_w - min_main));
        main_max_w = std::max(DpToPx(12.0f, s), max_w - sub_max_w);
    }
    if (key == "File" && main_max_w > DpToPx(10.0f, s)) {
        r.display_value = InfoPanel::MiddleEllipsizeUtf8(value, main_max_w, font_size_px, batcher);
        r.truncated = (r.display_value != value);
    } else {
        r.display_value = EndEllipsizeUtf8Info(value, main_max_w, font_size_px, batcher, r.truncated);
    }
    if (!r.value_sub.empty()) {
        bool sub_trunc = false;
        r.display_sub = EndEllipsizeUtf8Info(
            r.value_sub, std::max(DpToPx(16.0f, s), sub_max_w), font_size_px, batcher, sub_trunc);
        r.truncated = r.truncated || sub_trunc;
    }
    if (!tooltip_text.empty()) {
        r.tooltip_text = std::move(tooltip_text);
    } else if (r.truncated) {
        r.tooltip_text = value;
        if (!r.value_sub.empty()) {
            r.tooltip_text += ' ';
            r.tooltip_text += r.value_sub;
        }
    }
    r.value = std::move(value);
    rows.push_back(std::move(r));
}

} // namespace detail

std::string_view InfoPanel::LocalizedFieldLabel(Language /*lang*/, std::string_view key) noexcept {
    return key;
}

float InfoPanel::ResolveEffectiveScale(float raw_dpi_scale, float global_ui_scale) const noexcept {
    const float raw_s = (raw_dpi_scale > 0.25f) ? raw_dpi_scale : 1.0f;
    const float global_s = (global_ui_scale > 0.25f) ? global_ui_scale : 1.0f;
    switch (cfg_.scale_preset) {
        case 1: return raw_s * 1.00f;
        case 2: return raw_s * 1.25f;
        case 3: return raw_s * 1.50f;
        case 4: return raw_s * 1.75f;
        case 5: return raw_s * 2.00f;
        default: return global_s;
    }
}

bool InfoPanel::ShouldShowHistogram() const noexcept {
    const std::string_view csv = cfg_.compare_mode ? std::string_view(cfg_.full_items_compare)
                                                   : std::string_view(cfg_.full_items_normal);
    return detail::HasCsvTokenInfo(csv, "Histogram");
}

bool InfoPanel::ShouldShowGps() const noexcept {
    const std::string_view csv = cfg_.compare_mode ? std::string_view(cfg_.full_items_compare)
                                                   : std::string_view(cfg_.full_items_normal);
    return detail::HasCsvTokenInfo(csv, "GPS");
}

void InfoPanel::ApplyConfig(const qv::core::AppConfig& cfg, bool apply_startup_mode) {
    cfg_.scale_preset = cfg.info_panel_scale;
    cfg_.lite_items_normal = cfg.info_panel_lite_normal;
    cfg_.lite_items_compare = cfg.info_panel_lite_compare;
    cfg_.full_items_normal = cfg.info_panel_full_normal;
    cfg_.full_items_compare = cfg.info_panel_full_compare;
    cfg_.lite_separator = cfg.info_panel_lite_separator.empty()
                              ? std::string(" \xC2\xB7 ")
                              : cfg.info_panel_lite_separator;
    SetDock(static_cast<uint8_t>(cfg.info_panel_align_x != 0 ? 1 : 0),
            static_cast<uint8_t>(cfg.info_panel_align_y != 0 ? 1 : 0),
            cfg.info_panel_x,
            cfg.info_panel_y);
    if (apply_startup_mode) {
        if (cfg.exif_panel_mode == 1) SetMode(InfoPanelMode::Compact);
        else if (cfg.exif_panel_mode == 2) SetMode(InfoPanelMode::Full);
        else SetMode(InfoPanelMode::Hidden);
    }
}

void InfoPanel::BuildRows(const InfoPanelData& data,
                          float value_max_w_px,
                          float font_size_px,
                          const qv::rhi::ISdfUiBatcher* batcher,
                          float dpi_scale) const {
    rows_.clear();
    const float s = (dpi_scale > 0.25f) ? dpi_scale : 1.0f;
    bool first_row = true;

    auto push_row = [&](std::string_view icon_id, std::string_view key,
                        std::string value, std::string value_sub = {},
                        std::string copy_payload = {},
                        StringId copy_osd_id = StringId::OSD_Copied) {
        detail::PushInfoRowItem(rows_, language_, value_max_w_px, font_size_px, batcher, s, first_row,
                                icon_id, key, std::move(value), std::move(value_sub),
                                std::move(copy_payload), copy_osd_id);
    };

    auto emit_token = [&](std::string_view tok) {
        if (tok == "Histogram" || tok == "GPS") return; // GPS renders in dedicated footer below histogram (R1).
        if (tok == "File") {
            if (!data.file_name_utf8.empty()) {
                push_row("info.file", "File", data.file_name_utf8, {},
                         data.full_path_utf8.empty() ? data.file_name_utf8 : data.full_path_utf8,
                         StringId::OSD_FilePathCopied);
            }
        } else if (tok == "Position") {
            if (data.queue_total > 0u || data.page_total > 1u) {
                char pos_buf[32]{};
                if (data.queue_total > 0u) {
                    std::snprintf(pos_buf, sizeof(pos_buf), "%u/%u",
                                  static_cast<unsigned>(data.queue_index), static_cast<unsigned>(data.queue_total));
                }
                std::string page_sub;
                if (data.page_total > 1u) {
                    char pbuf[32]{};
                    std::snprintf(pbuf, sizeof(pbuf), "P%u/%u",
                                  static_cast<unsigned>(data.page_index > 0u ? data.page_index : 1u),
                                  static_cast<unsigned>(data.page_total));
                    page_sub = pbuf;
                }
                if (pos_buf[0] != '\0') push_row("info.position", "Position", pos_buf, std::move(page_sub));
                else if (!page_sub.empty()) push_row("info.position", "Position", std::move(page_sub));
            }
        } else if (tok == "RAW") {
            if (!data.raw_status_utf8.empty()) push_row("info.format", "RAW", data.raw_status_utf8);
        } else if (tok == "Rating") {
            if (data.rating_stars > 0u) {
                std::string stars;
                const uint8_t n = std::min<uint8_t>(data.rating_stars, 5u);
                for (uint8_t k = 0u; k < n; ++k) stars += "\xE2\x98\x85";
                push_row("ui.star", "Rating", std::move(stars));
            }
        } else if (tok == "Size") {
            if (data.image_width > 0u && data.image_height > 0u) {
                char dim_buf[48]{};
                char mp_buf[48]{};
                const double mp = (static_cast<double>(data.image_width) * static_cast<double>(data.image_height)) / 1000000.0;
                const int pct = std::max(1, static_cast<int>(std::lround(data.zoom_scale * 100.0f)));
                std::snprintf(dim_buf, sizeof(dim_buf), "%u\xC3\x97%u",
                              static_cast<unsigned>(data.image_width), static_cast<unsigned>(data.image_height));
                std::snprintf(mp_buf, sizeof(mp_buf), "(%.1fMP)@%d%%", mp, pct);
                push_row("info.size", "Size", dim_buf, mp_buf);
            }
        } else if (tok == "Disk") {
            if (data.file_size_bytes > 0u) push_row("info.disk", "Disk", FormatByteSize(data.file_size_bytes));
        } else if (tok == "Date") {
            if (!data.date_taken_utf8.empty()) push_row("info.date", "Date", data.date_taken_utf8);
        } else if (tok == "Camera") {
            if (!data.camera_utf8.empty()) push_row("info.camera", "Camera", data.camera_utf8);
        } else if (tok == "Exp") {
            if (!data.exposure_utf8.empty()) push_row("info.exposure", "Exp", data.exposure_utf8, data.exposure_bias_utf8);
        } else if (tok == "Lens") {
            if (!data.lens_utf8.empty()) push_row("info.lens", "Lens", data.lens_utf8);
        } else if (tok == "Focal") {
            if (!data.focal_utf8.empty()) push_row("info.focal", "Focal", data.focal_utf8, data.focal_35mm_utf8);
        } else if (tok == "Profile") {
            if (!data.color_profile_utf8.empty()) push_row("info.profile", "Profile", data.color_profile_utf8);
        } else if (tok == "HDR") {
            AppendHdrRows(data, value_max_w_px, font_size_px, batcher, s, first_row);
        } else if (tok == "Flash") {
            if (!data.flash_utf8.empty()) push_row("info.exposure", "Flash", data.flash_utf8);
        } else if (tok == "W.Bal") {
            if (!data.white_balance_utf8.empty()) push_row("info.wb", "W.Bal", data.white_balance_utf8);
        } else if (tok == "Meter") {
            if (!data.metering_mode_utf8.empty()) push_row("info.focal", "Meter", data.metering_mode_utf8);
        } else if (tok == "Prog") {
            if (!data.exposure_program_utf8.empty()) push_row("view.info", "Prog", data.exposure_program_utf8);
        } else if (tok == "Program") {
            if (!data.software_utf8.empty()) push_row("info.program", "Program", data.software_utf8);
        } else if (tok == "Format") {
            if (!data.format_details_utf8.empty()) push_row("info.format", "Format", data.format_details_utf8, data.sr_badge_utf8);
        } else if (tok == "Sharp" || tok == "Ent" || tok == "BPP") {
            AppendScientificRow(tok, data, value_max_w_px, font_size_px, batcher, s, first_row);
        }
    };

    const std::string_view csv = cfg_.compare_mode ? std::string_view(cfg_.full_items_compare)
                                                   : std::string_view(cfg_.full_items_normal);
    if (!csv.empty()) {
        detail::ForEachCsvTokenInfo(csv, emit_token);
    } else {
        static constexpr std::string_view kFallback[] = {
            "File", "Position", "RAW", "Rating", "Size", "Disk", "Date", "Camera",
            "Exp", "Lens", "Focal", "Profile", "HDR", "Flash", "W.Bal", "Meter",
            "Prog", "Program", "Format"
        };
        for (const auto& t : kFallback) emit_token(t);
    }
    for (const auto& pr : data.plugin_info_rows) {
        if (!pr.key_utf8.empty() && !pr.value_utf8.empty()) {
            push_row("view.info", pr.key_utf8, pr.value_utf8, {},
                     pr.copy_utf8.empty() ? pr.value_utf8 : pr.copy_utf8);
        }
    }
    if (data.metadata_state == MetadataLoadState::Pending) {
        push_row("view.info", "EXIF", "Loading...");
    }
}

} // namespace qv::ui
