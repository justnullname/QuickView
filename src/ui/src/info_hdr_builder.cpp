#include "qv_ui/info_panel.h"
#include "info_panel_internal.h"
#include <cstdio>

namespace qv::ui {

namespace {

std::string BuildScientificTooltip(Language lang,
                                   StringId desc_id,
                                   StringId high_id,
                                   StringId low_id,
                                   StringId ref_id) {
    std::string out(GetString(lang, desc_id));
    out += '\n';
    out += GetString(lang, StringId::HUD_Label_High);
    out += GetString(lang, high_id);
    out += '\n';
    out += GetString(lang, StringId::HUD_Label_Low);
    out += GetString(lang, low_id);
    out += '\n';
    out += GetString(lang, StringId::HUD_Label_Ref);
    out += GetString(lang, ref_id);
    return out;
}

std::string BuildHdrSummaryTooltip(const InfoPanelData& data) {
    const auto& hp = data.hdr_pro;
    std::string detail;
    if (!hp.max_cll_utf8.empty()) {
        detail += "MaxCLL ";
        detail += hp.max_cll_utf8;
    }
    if (!hp.max_fall_utf8.empty()) {
        if (!detail.empty()) detail += "  ";
        detail += "MaxFALL ";
        detail += hp.max_fall_utf8;
    }
    if (hp.has_gain_map && !hp.alt_headroom_utf8.empty()) {
        if (!detail.empty()) detail += "  ";
        detail += hp.alt_headroom_utf8;
    }
    if (data.hdr_summary_utf8.empty()) return detail;
    if (detail.empty()) return data.hdr_summary_utf8;
    return data.hdr_summary_utf8 + "\n" + detail;
}

} // namespace

void InfoPanel::AppendHdrRows(const InfoPanelData& data,
                              float value_max_w_px,
                              float font_size_px,
                              const qv::rhi::ISdfUiBatcher* batcher,
                              float s,
                              bool& io_first_row) const {
    const auto& hp = data.hdr_pro;
    if (!hp.is_hdr_content && data.hdr_summary_utf8.empty()) return;

    auto push = [&](std::string_view icon, std::string_view key,
                    std::string val, std::string sub = {},
                    std::string tip = {}, bool is_toggle = false) {
        detail::PushInfoRowItem(rows_, language_, value_max_w_px, font_size_px, batcher, s, io_first_row,
                                icon, key, std::move(val), std::move(sub), {},
                                StringId::OSD_Copied, std::move(tip), is_toggle);
    };

    const std::string summary_val = data.hdr_summary_utf8.empty() ? std::string("Metadata") : data.hdr_summary_utf8;
    const std::string summary_sub = (!hdr_pro_expanded_ && hp.has_gain_map && !hp.alt_headroom_utf8.empty())
                                        ? hp.alt_headroom_utf8
                                        : std::string{};
    push("ui.star", "HDR", summary_val, summary_sub, BuildHdrSummaryTooltip(data));

    const std::string toggle_val(GetString(language_, hdr_pro_expanded_ ? StringId::Info_HdrPro_Hide
                                                                         : StringId::Info_HdrPro_Show));
    const std::string toggle_sub = hdr_pro_expanded_ ? std::string("\xE2\x96\xBE") : std::string("\xE2\x96\xB8");
    push("view.info", "HDR Pro", toggle_val, toggle_sub, {}, true);

    if (!hdr_pro_expanded_) return;

    if (!hp.dynamic_range_utf8.empty()) push("info.profile", "D.Range", hp.dynamic_range_utf8);
    if (!hp.bit_depth_utf8.empty()) push("info.size", "BitDepth", hp.bit_depth_utf8);
    if (!hp.transfer_utf8.empty()) push("info.wb", "Transfer", hp.transfer_utf8);
    if (data.color_profile_utf8.empty() && !hp.gamut_utf8.empty()) {
        push("info.profile", "Gamut", hp.gamut_utf8);
    }
    if (!hp.max_cll_utf8.empty()) push("info.wb", "MaxCLL", hp.max_cll_utf8);
    if (!hp.max_fall_utf8.empty()) push("info.wb", "MaxFALL", hp.max_fall_utf8);
    if (!hp.mastering_utf8.empty()) push("info.program", "Mastering", hp.mastering_utf8);
    if (!hp.pipeline_utf8.empty()) push("info.program", "Pipeline", hp.pipeline_utf8);
    if (!hp.image_peak_utf8.empty()) {
        push("info.wb", "ImagePeak", hp.image_peak_utf8, {},
             "Max content luminance detected by SIMD scan");
    }
    if (!hp.display_headroom_utf8.empty()) push("info.program", "Display", hp.display_headroom_utf8);

    if (hp.has_gain_map) {
        push("info.format", "Base", "SDR Base Layer");
        push("info.profile", "GainMap", "Present (ISO 21496-1)",
             hp.gain_map_applied ? std::string("Applied") : std::string("Detected"));
        if (!hp.gain_ratio_utf8.empty()) push("info.focal", "GainRatio", hp.gain_ratio_utf8);
        if (!hp.gain_blend_utf8.empty()) push("info.exposure", "Blend", hp.gain_blend_utf8);
    }
}

void InfoPanel::AppendScientificRow(std::string_view key,
                                    const InfoPanelData& data,
                                    float value_max_w_px,
                                    float font_size_px,
                                    const qv::rhi::ISdfUiBatcher* batcher,
                                    float s,
                                    bool& io_first_row) const {
    char buf[48]{};
    if (key == "Sharp") {
        if (!data.has_sharpness) return;
        std::snprintf(buf, sizeof(buf), "%.0f", data.sharpness);
        detail::PushInfoRowItem(
            rows_, language_, value_max_w_px, font_size_px, batcher, s, io_first_row,
            "info.focal", "Sharp", buf, {}, {}, StringId::OSD_Copied,
            BuildScientificTooltip(language_, StringId::HUD_Tip_Sharp_Desc,
                                   StringId::HUD_Tip_Sharp_High, StringId::HUD_Tip_Sharp_Low,
                                   StringId::HUD_Tip_Sharp_Ref));
    } else if (key == "Ent") {
        if (!data.has_entropy) return;
        std::snprintf(buf, sizeof(buf), "%.2f", data.entropy);
        detail::PushInfoRowItem(
            rows_, language_, value_max_w_px, font_size_px, batcher, s, io_first_row,
            "view.info", "Ent", buf, {}, {}, StringId::OSD_Copied,
            BuildScientificTooltip(language_, StringId::HUD_Tip_Ent_Desc,
                                   StringId::HUD_Tip_Ent_High, StringId::HUD_Tip_Ent_Low,
                                   StringId::HUD_Tip_Ent_Ref));
    } else if (key == "BPP") {
        if (data.image_width == 0u || data.image_height == 0u || data.file_size_bytes == 0u) return;
        const double bpp = (static_cast<double>(data.file_size_bytes) * 8.0) /
                           (static_cast<double>(data.image_width) * static_cast<double>(data.image_height));
        std::snprintf(buf, sizeof(buf), "%.2f bpp", bpp);
        detail::PushInfoRowItem(
            rows_, language_, value_max_w_px, font_size_px, batcher, s, io_first_row,
            "info.size", "BPP", buf, {}, {}, StringId::OSD_Copied,
            BuildScientificTooltip(language_, StringId::HUD_Tip_BPP_Desc,
                                   StringId::HUD_Tip_BPP_High, StringId::HUD_Tip_BPP_Low,
                                   StringId::HUD_Tip_BPP_Ref));
    }
}

} // namespace qv::ui
