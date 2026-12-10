#include "qv_ui/info_panel.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

namespace qv::ui {

namespace {

float MeasureUtf8WidthBuilder(std::string_view text, float font_size_dip,
                              const qv::rhi::ISdfUiBatcher* batcher) noexcept {
    if (text.empty()) return 0.0f;
    if (batcher) return batcher->MeasureTextWidthPx(text, font_size_dip);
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
    return units * font_size_dip;
}

std::vector<size_t> CollectUtf8BoundsLocal(std::string_view s) {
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

std::string EndEllipsizeUtf8Builder(std::string_view utf8, float max_w_px, float font_size_dip,
                                    const qv::rhi::ISdfUiBatcher* batcher, bool& out_truncated) {
    out_truncated = false;
    if (utf8.empty() || max_w_px <= 1.0f) return std::string(utf8);
    if (MeasureUtf8WidthBuilder(utf8, font_size_dip, batcher) <= max_w_px) {
        return std::string(utf8);
    }
    out_truncated = true;
    const auto bounds = CollectUtf8BoundsLocal(utf8);
    if (bounds.size() <= 2u) return "...";
    size_t lo = 0u;
    size_t hi = bounds.size() - 1u;
    std::string best = "...";
    while (lo < hi) {
        const size_t mid = (lo + hi + 1u) / 2u;
        std::string cand(utf8.substr(0u, bounds[mid]));
        cand += "...";
        if (MeasureUtf8WidthBuilder(cand, font_size_dip, batcher) <= max_w_px) {
            best = std::move(cand);
            lo = mid;
        } else {
            hi = mid - 1u;
        }
    }
    return best;
}

std::string_view TrimAscii(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1u);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1u);
    return s;
}

template <typename Fn>
void ForEachCsvToken(std::string_view csv, Fn&& fn) {
    size_t pos = 0u;
    while (pos <= csv.size()) {
        const size_t comma = csv.find(',', pos);
        const std::string_view raw = (comma == std::string_view::npos)
                                         ? csv.substr(pos)
                                         : csv.substr(pos, comma - pos);
        const std::string_view tok = TrimAscii(raw);
        if (!tok.empty()) fn(tok);
        if (comma == std::string_view::npos) break;
        pos = comma + 1u;
    }
}

uint32_t LangIndex(Language lang) noexcept {
    const uint8_t raw = static_cast<uint8_t>(lang);
    return (raw >= 1u && raw <= kLanguageCount) ? static_cast<uint32_t>(raw - 1u) : 0u;
}

struct FieldLabelRow {
    std::string_view key;
    std::array<std::string_view, 8> labels; // en, zh-CN, zh-TW, ja, ru, de, es, fr
};

// Compact 8-language InfoPanel field labels (UTF-8, zero-allocation static table).
inline constexpr FieldLabelRow kFieldLabels[] = {
    {"File",     {"File",     "文件", "檔案", "ファイル", "Файл",     "Datei",    "Archivo",  "Fichier"}},
    {"Position", {"Position", "位置", "位置", "位置",     "Поз.",     "Position", "Posición", "Position"}},
    {"RAW",      {"RAW",      "RAW",  "RAW",  "RAW",      "RAW",      "RAW",      "RAW",      "RAW"}},
    {"Rating",   {"Rating",   "评分", "評分", "評価",     "Оценка",   "Bewert.",  "Valor.",   "Note"}},
    {"Size",     {"Size",     "尺寸", "尺寸", "サイズ",   "Размер",   "Größe",    "Tamaño",   "Taille"}},
    {"Disk",     {"Disk",     "大小", "大小", "容量",     "Диск",     "Speicher", "Disco",    "Disque"}},
    {"Date",     {"Date",     "日期", "日期", "日時",     "Дата",     "Datum",    "Fecha",    "Date"}},
    {"Camera",   {"Camera",   "相机", "相機", "カメラ",   "Камера",   "Kamera",   "Cámara",   "Appareil"}},
    {"Exp",      {"Exp",      "曝光", "曝光", "露出",     "Эксп.",    "Belicht.", "Exp.",     "Expo."}},
    {"Lens",     {"Lens",     "镜头", "鏡頭", "レンズ",   "Объект.",  "Objektiv", "Objetivo", "Objectif"}},
    {"Focal",    {"Focal",    "焦距", "焦距", "焦点",     "Фокус",    "Brennw.",  "Focal",    "Focale"}},
    {"Profile",  {"Profile",  "色彩", "色彩", "色域",     "Профиль",  "Profil",   "Perfil",   "Profil"}},
    {"HDR",      {"HDR",      "HDR",  "HDR",  "HDR",      "HDR",      "HDR",      "HDR",      "HDR"}},
    {"Flash",    {"Flash",    "闪光", "閃光", "フラッシュ","Вспышка", "Blitz",    "Flash",    "Flash"}},
    {"W.Bal",    {"W.Bal",    "白平衡","白平衡","WB",     "ББ",       "WB",       "Bal.Bl.",  "Bal.Bl."}},
    {"Meter",    {"Meter",    "测光", "測光", "測光",     "Замер",    "Messung",  "Medición", "Mesure"}},
    {"Prog",     {"Prog",     "模式", "模式", "モード",   "Режим",    "Modus",    "Modo",     "Mode"}},
    {"Program",  {"Program",  "软件", "軟體", "ソフト",   "ПО",       "Software", "Software", "Logiciel"}},
    {"Format",   {"Format",   "格式", "格式", "形式",     "Формат",   "Format",   "Formato",  "Format"}},
    {"GPS",      {"GPS",      "GPS",  "GPS",  "GPS",      "GPS",      "GPS",      "GPS",      "GPS"}},
};

} // namespace

std::string_view InfoPanel::LocalizedFieldLabel(Language lang, std::string_view key) noexcept {
    const uint32_t li = LangIndex(lang);
    for (const auto& row : kFieldLabels) {
        if (row.key == key) return row.labels[li];
    }
    return key;
}

float InfoPanel::ScaleFactor() const noexcept {
    switch (cfg_.scale_preset) {
        case 2: return 1.25f;
        case 3: return 1.50f;
        case 4: return 1.75f;
        case 5: return 2.00f;
        default: return 1.0f;
    }
}

bool InfoPanel::ShouldShowHistogram() const noexcept {
    const std::string_view csv = cfg_.compare_mode ? std::string_view(cfg_.full_items_compare)
                                                   : std::string_view(cfg_.full_items_normal);
    if (csv.empty()) return true;
    bool found = false;
    ForEachCsvToken(csv, [&](std::string_view tok) {
        if (tok == "Histogram") found = true;
    });
    return found;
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

std::string InfoPanel::BuildCompactLine(const InfoPanelData& data,
                                        float avail_text_w_px,
                                        float font_size_dip,
                                        const qv::rhi::ISdfUiBatcher* batcher) const {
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
    parts.reserve(8u);

    auto append_token = [&](std::string_view tok) {
        char buf[64]{};
        if (tok == "Zoom") {
            const int pct = std::max(1, static_cast<int>(std::lround(data.zoom_scale * 100.0f)));
            std::snprintf(buf, sizeof(buf), "%d%%", pct);
            parts.push_back(Part{buf, false});
        } else if (tok == "Position") {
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
                parts.push_back(Part{buf, false});
            }
        } else if (tok == "File") {
            const std::string_view fname = data.file_name_utf8.empty()
                                               ? GetString(language_, StringId::OSD_NoImage)
                                               : std::string_view(data.file_name_utf8);
            parts.push_back(Part{std::string(fname), true});
        } else if (tok == "Size") {
            if (data.image_width > 0u && data.image_height > 0u) {
                std::snprintf(buf, sizeof(buf), "%u\xC3\x97%u",
                              static_cast<unsigned>(data.image_width),
                              static_cast<unsigned>(data.image_height));
                parts.push_back(Part{buf, false});
            }
        } else if (tok == "Disk") {
            if (data.file_size_bytes > 0u) {
                parts.push_back(Part{FormatByteSize(data.file_size_bytes), false});
            }
        } else if (tok == "Format") {
            if (!data.format_details_utf8.empty()) {
                parts.push_back(Part{data.format_details_utf8, false});
            }
        } else if (tok == "Date") {
            if (!data.date_taken_utf8.empty()) {
                parts.push_back(Part{data.date_taken_utf8, false});
            }
        }
    };

    if (!csv.empty()) {
        ForEachCsvToken(csv, append_token);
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
        if (i > 0u) non_file_w += MeasureUtf8WidthBuilder(sep, font_size_dip, batcher);
        if (!parts[i].is_file) non_file_w += MeasureUtf8WidthBuilder(parts[i].text, font_size_dip, batcher);
    }
    const float max_name_w = std::max(48.0f, avail_text_w_px - non_file_w);

    std::string line;
    for (size_t i = 0u; i < parts.size(); ++i) {
        if (i > 0u) line.append(sep);
        if (parts[i].is_file) {
            line += MiddleEllipsizeUtf8(parts[i].text, max_name_w, font_size_dip, batcher);
        } else {
            line += parts[i].text;
        }
    }
    return line;
}

void InfoPanel::BuildRows(const InfoPanelData& data,
                          float value_max_w_px,
                          float font_size_dip,
                          const qv::rhi::ISdfUiBatcher* batcher) const {
    rows_.clear();
    bool first_row = true;

    auto push_row = [&](std::string_view icon_id, std::string_view key,
                        std::string value, std::string value_sub = {},
                        std::string copy_payload = {},
                        StringId copy_osd_id = StringId::OSD_Copied) {
        if (value.empty()) return;
        InfoPanelRow r{};
        r.icon_id = icon_id;
        r.label.assign(LocalizedFieldLabel(language_, key));
        r.value_sub = std::move(value_sub);
        r.copy_payload = copy_payload.empty()
                             ? (r.value_sub.empty() ? value : (value + " " + r.value_sub))
                             : std::move(copy_payload);
        r.copy_label = r.label;
        r.copy_osd_id = copy_osd_id;
        const float max_w = first_row ? std::max(36.0f, value_max_w_px - 38.0f) : value_max_w_px;
        first_row = false;
        float main_max_w = max_w;
        float sub_max_w = 0.0f;
        if (!r.value_sub.empty() && max_w > 24.0f) {
            const float sub_natural = MeasureUtf8WidthBuilder(r.value_sub, font_size_dip, batcher) + 6.0f;
            const float min_main = max_w * 0.42f;
            sub_max_w = std::min(sub_natural, std::max(0.0f, max_w - min_main));
            main_max_w = std::max(24.0f, max_w - sub_max_w);
        }
        if (key == "File" && main_max_w > 10.0f) {
            r.display_value = MiddleEllipsizeUtf8(value, main_max_w, font_size_dip, batcher);
            r.truncated = (r.display_value != value);
        } else {
            r.display_value = EndEllipsizeUtf8Builder(value, main_max_w, font_size_dip, batcher, r.truncated);
        }
        if (!r.value_sub.empty()) {
            bool sub_trunc = false;
            r.display_sub = EndEllipsizeUtf8Builder(r.value_sub, std::max(16.0f, sub_max_w), font_size_dip, batcher, sub_trunc);
            r.truncated = r.truncated || sub_trunc;
        }
        r.value = std::move(value);
        rows_.push_back(std::move(r));
    };

    auto emit_token = [&](std::string_view tok) {
        if (tok == "Histogram") return;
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
            if (!data.hdr_summary_utf8.empty()) push_row("ui.star", "HDR", data.hdr_summary_utf8);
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
            if (!data.format_details_utf8.empty()) push_row("info.format", "Format", data.format_details_utf8);
        } else if (tok == "GPS") {
            if (!data.gps_utf8.empty()) {
                push_row("info.position", "GPS", data.gps_utf8, {},
                         data.gps_copy_utf8.empty() ? data.gps_utf8 : data.gps_copy_utf8,
                         StringId::OSD_CoordinatesCopied);
            }
        }
    };

    const std::string_view csv = cfg_.compare_mode ? std::string_view(cfg_.full_items_compare)
                                                   : std::string_view(cfg_.full_items_normal);
    if (!csv.empty()) {
        ForEachCsvToken(csv, emit_token);
    } else {
        static constexpr std::string_view kFallback[] = {
            "File", "Position", "RAW", "Rating", "Size", "Disk", "Date", "Camera",
            "Exp", "Lens", "Focal", "Profile", "HDR", "Flash", "W.Bal", "Meter",
            "Prog", "Program", "Format", "GPS"
        };
        for (const auto& t : kFallback) emit_token(t);
    }
}

} // namespace qv::ui
