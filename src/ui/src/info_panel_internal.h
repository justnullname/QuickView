#pragma once
#include "qv_ui/info_panel.h"
#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace qv::ui::detail {

float MeasureUtf8WidthInfo(std::string_view text, float font_size_px,
                           const qv::rhi::ISdfUiBatcher* batcher) noexcept;

std::string EndEllipsizeUtf8Info(std::string_view utf8, float max_w_px, float font_size_px,
                                 const qv::rhi::ISdfUiBatcher* batcher, bool& out_truncated);

std::string_view TrimAsciiInfo(std::string_view s) noexcept;

bool HasCsvTokenInfo(std::string_view csv, std::string_view target) noexcept;

template <typename Fn>
void ForEachCsvTokenInfo(std::string_view csv, Fn&& fn) {
    size_t pos = 0u;
    while (pos <= csv.size()) {
        const size_t comma = csv.find(',', pos);
        const std::string_view raw = (comma == std::string_view::npos)
                                         ? csv.substr(pos)
                                         : csv.substr(pos, comma - pos);
        const std::string_view tok = TrimAsciiInfo(raw);
        if (!tok.empty()) fn(tok);
        if (comma == std::string_view::npos) break;
        pos = comma + 1u;
    }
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
                     std::string value_sub = {},
                     std::string copy_payload = {},
                     StringId copy_osd_id = StringId::OSD_Copied,
                     std::string tooltip_text = {},
                     bool is_hdr_pro_toggle = false);

} // namespace qv::ui::detail
