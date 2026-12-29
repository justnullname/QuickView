#include "qv_ui/settings_view.h"
#include "qv_core/plugin_host.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace qv::ui {

namespace {

constexpr float kPluginBarDp = 34.0f;
constexpr float kPluginBarGapDp = 8.0f;
constexpr float kCardHdrDp = 58.0f;
constexpr float kDescLineStepDp = 16.0f;
constexpr float kCardGapDp = 10.0f;
constexpr float kParamRowDp = 38.0f;
constexpr float kGroupHdrDp = 24.0f;
constexpr uint8_t kMaxExpandedDescLines = 4u;

[[clang::noinline]] void PushPlRect(qv::rhi::ISdfUiBatcher& b, const Rect& r, float radius, uint32_t fill,
                uint32_t border = 0u, float bw = 0.0f, const Rect* clip = nullptr) noexcept {
    if (r.Empty()) return;
    qv::rhi::SdfPrimitive p{};
    r.ToArray(p.rect);
    p.corner_radius = std::min(radius, std::min(r.w, r.h) * 0.5f);
    p.squircle_n = 2.0f;
    p.fill_rgba8 = fill;
    p.border_rgba8 = border;
    p.border_width = bw;
    if (clip && !clip->Empty()) clip->ToBoundsArray(p.clip_rect);
    b.PushPrimitive(p);
}

// UTF-8-safe single-line ellipsis truncation so card titles/descriptions never overflow card edges.
[[clang::noinline]] std::string_view FitSingleLineUtf8(
    qv::rhi::ISdfUiBatcher& b, std::string_view text, float max_w,
    float font_px, std::string_view locale, bool bold, char buf[256]) noexcept {
    if (text.empty() || max_w <= 6.0f) return {};
    if (b.MeasureTextWidthPx(text, font_px, locale, bold) <= max_w) return text;
    constexpr std::string_view kEll = "...";
    const float ell_w = b.MeasureTextWidthPx(kEll, font_px, locale, bold);
    if (ell_w >= max_w) return kEll;
    size_t best = 0u, pos = 0u;
    while (pos < text.size()) {
        const uint8_t c = static_cast<uint8_t>(text[pos]);
        const size_t step = (c < 0x80u) ? 1u : ((c & 0xE0u) == 0xC0u) ? 2u :
                            ((c & 0xF0u) == 0xE0u) ? 3u : 4u;
        const size_t next = std::min(text.size(), pos + step);
        if (next + kEll.size() >= 255u) break;
        if (b.MeasureTextWidthPx(text.substr(0u, next), font_px, locale, bold) + ell_w > max_w) break;
        best = next;
        pos = next;
    }
    if (best == 0u) return kEll;
    std::memcpy(buf, text.data(), best);
    std::memcpy(buf + best, kEll.data(), kEll.size());
    return std::string_view(buf, best + kEll.size());
}

// Fast UTF-8 wrapped line count estimator used before Emit() measures exact DirectWrite widths.
[[clang::noinline]] uint8_t EstimateWrappedDescLines(std::string_view text, float max_w, float font_px) noexcept {
    if (text.empty() || max_w <= 6.0f || font_px <= 1.0f) return 1u;
    float est_w = 0.0f;
    for (size_t pos = 0u; pos < text.size();) {
        const uint8_t c = static_cast<uint8_t>(text[pos]);
        const size_t step = (c < 0x80u) ? 1u : ((c & 0xE0u) == 0xC0u) ? 2u :
                            ((c & 0xF0u) == 0xE0u) ? 3u : 4u;
        est_w += (c < 0x80u) ? (font_px * 0.56f) : (font_px * 1.02f);
        pos = std::min(text.size(), pos + step);
    }
    const uint32_t lines = static_cast<uint32_t>(std::ceil(est_w / std::max(16.0f, max_w)));
    return static_cast<uint8_t>(std::clamp<uint32_t>(lines, 1u, kMaxExpandedDescLines));
}

// UTF-8 multi-line word/CJK wrapper (up to 4 lines; only ellipsizes line 4 if still overflowing).
[[clang::noinline]] uint8_t WrapMultiLineUtf8(
    qv::rhi::ISdfUiBatcher& b, std::string_view text, float max_w,
    float font_px, std::string_view locale,
    std::string_view out_lines[kMaxExpandedDescLines], char last_buf[256]) noexcept {
    if (text.empty() || max_w <= 6.0f) return 0u;
    uint8_t count = 0u;
    size_t start = 0u;
    while (start < text.size() && count < kMaxExpandedDescLines) {
        while (start < text.size() && text[start] == ' ') ++start;
        if (start >= text.size()) break;
        const std::string_view rem = text.substr(start);
        if (count + 1u == kMaxExpandedDescLines) {
            out_lines[count++] = FitSingleLineUtf8(b, rem, max_w, font_px, locale, false, last_buf);
            break;
        }
        if (b.MeasureTextWidthPx(rem, font_px, locale, false) <= max_w) {
            out_lines[count++] = rem;
            break;
        }
        size_t pos = 0u, best = 0u, last_space = 0u;
        while (pos < rem.size()) {
            const uint8_t c = static_cast<uint8_t>(rem[pos]);
            const size_t step = (c < 0x80u) ? 1u : ((c & 0xE0u) == 0xC0u) ? 2u :
                                ((c & 0xF0u) == 0xE0u) ? 3u : 4u;
            const size_t next = std::min(rem.size(), pos + step);
            if (b.MeasureTextWidthPx(rem.substr(0u, next), font_px, locale, false) > max_w) break;
            best = next;
            if (c == ' ') last_space = next;
            pos = next;
        }
        if (best == 0u) {
            const uint8_t c = static_cast<uint8_t>(rem[0]);
            best = std::min<size_t>(rem.size(), (c < 0x80u) ? 1u : ((c & 0xE0u) == 0xC0u) ? 2u :
                                                ((c & 0xF0u) == 0xE0u) ? 3u : 4u);
        } else if (last_space > best / 2u && best < rem.size() && static_cast<uint8_t>(rem[best]) < 0x80u) {
            best = last_space;
        }
        std::string_view line = rem.substr(0u, best);
        while (!line.empty() && line.back() == ' ') line.remove_suffix(1u);
        out_lines[count++] = line;
        start += best;
    }
    return count;
}

std::string_view InterfaceBadge(uint32_t mask) noexcept {
    if (mask & (1u << QVX_IFACE_DECODER))         return "Decoder";
    if (mask & (1u << QVX_IFACE_IMAGE_PROCESSOR)) return "Processor";
    if (mask & (1u << QVX_IFACE_ANALYZER))        return "Analyzer";
    if (mask & (1u << QVX_IFACE_INDEXER))         return "Indexer";
    if (mask & (1u << QVX_IFACE_SHELL_EXT))       return "Shell";
    if (mask & (1u << QVX_IFACE_PEEK))            return "Peek";
    if (mask & (1u << QVX_IFACE_MEDIA_STREAM))    return "Media";
    return "Plugin";
}

std::string FindActivePresetValue(const qv::core::AppConfig& cfg,
                                  const std::string& plugin_id,
                                  const std::vector<qv::core::PluginParamReflect>& params) {
    if (const auto* pc = cfg.FindPluginConfig(plugin_id); pc && !pc->active_preset.empty()) {
        return pc->active_preset;
    }
    for (const auto& pr : params) {
        if (pr.binding == qv::core::PluginParamBinding::ActivePreset && !pr.enum_keys.empty()) {
            const int32_t idx = std::clamp<int32_t>(pr.enum_default, 0, static_cast<int32_t>(pr.enum_keys.size()) - 1);
            return pr.enum_keys[static_cast<size_t>(idx)];
        }
        if (pr.id != "preset") continue;
        if (pr.type == QVX_PARAM_TYPE_STRING) {
            std::string val = pr.str_default;
            (void)cfg.GetPluginParamString(plugin_id, pr.id, val);
            return val;
        }
        if (pr.type == QVX_PARAM_TYPE_ENUM) {
            float num = static_cast<float>(pr.enum_default);
            (void)cfg.GetPluginParamNumber(plugin_id, pr.id, num);
            return std::to_string(static_cast<int32_t>(std::lround(num)));
        }
    }
    return {};
}

void FormatSliderValueWithUnit(const qv::core::PluginParamReflect& pr, float val, char buf[32]) noexcept {
    // Generic zero-value semantic format_str: "0=<Label>|<fmt>" (e.g. "0=自动|%d px", "0=Unlimited|%d px").
    std::string_view fmt = pr.format_str;
    if (fmt.starts_with("0=")) {
        const size_t bar = fmt.find('|');
        if (bar != std::string_view::npos) {
            if (std::fabs(val) < 0.0005f) {
                const std::string_view zlbl = fmt.substr(2u, bar - 2u);
                const size_t n = std::min<size_t>(zlbl.size(), 31u);
                std::memcpy(buf, zlbl.data(), n);
                buf[n] = '\0';
                return;
            }
            fmt = fmt.substr(bar + 1u);
        }
    }
    const bool is_i = (pr.type == QVX_PARAM_TYPE_INT);
    const char* unit = "";
    if (fmt.find("px") != std::string_view::npos) unit = " px";
    else if (fmt.find("ms") != std::string_view::npos) unit = " ms";
    else if (fmt.find("pt") != std::string_view::npos) unit = " pt";
    else if (fmt.find("%%") != std::string_view::npos) unit = "%";
    if (is_i) std::snprintf(buf, 32u, "%.0f%s", static_cast<double>(val), unit);
    else std::snprintf(buf, 32u, "%.2f%s", static_cast<double>(val), unit);
}

} // namespace

void SettingsView::SetPluginHost(qv::core::IPluginHost* host) noexcept {
    plugin_host_ = host;
    plugin_cards_.clear();
    ClearPluginPopupState();
    CancelPluginStringEdit();
    if (!host) {
        installed_plugins_ = 0u;
        return;
    }
    const auto& list = host->Plugins();
    installed_plugins_ = static_cast<uint32_t>(list.size());
    plugin_cards_.reserve(list.size());
    for (const auto& p : list) {
        PluginCardState cs{};
        cs.plugin_id = p.id;
        plugin_cards_.push_back(std::move(cs));
    }
}

bool SettingsView::IsPluginExpanded(std::string_view plugin_id) const noexcept {
    for (const auto& c : plugin_cards_) {
        if (c.plugin_id == plugin_id) return c.expanded;
    }
    return false;
}

bool SettingsView::ExpandPluginCardForTest(std::string_view plugin_id) noexcept {
    if (!plugin_host_) return false;
    const Language lang = (last_placeholder_lang_ != Language::Auto) ? last_placeholder_lang_ : Language::EnUs;
    for (auto& c : plugin_cards_) {
        if (c.plugin_id != plugin_id) continue;
        if (!plugin_host_->EnsurePluginLoaded(c.plugin_id)) return false;
        PopulatePluginCardParams(c, lang);
        c.expanded = true;
        return true;
    }
    return false;
}

size_t SettingsView::ReflectedParamCount(std::string_view plugin_id) const noexcept {
    for (const auto& c : plugin_cards_) {
        if (c.plugin_id == plugin_id) return c.params.size();
    }
    return 0u;
}

float SettingsView::ComputePluginListHeight(float dpi_scale, const qv::core::AppConfig& cfg) const noexcept {
    const float s = (dpi_scale > 0.25f) ? dpi_scale : 1.0f;
    float h = DpToPx(kPluginBarDp, s);
    if (!plugin_host_ || plugin_cards_.empty()) return h;
    h += DpToPx(kPluginBarGapDp, s);
    const auto& descs = plugin_host_->Plugins();
    const float desc_max = std::max(40.0f, content_rect_.w - DpToPx(44.0f, s));
    const float cap_px = 12.0f * s;
    for (size_t i = 0; i < plugin_cards_.size(); ++i) {
        const auto& cs = plugin_cards_[i];
        uint8_t dlines = 1u;
        if (cs.expanded && i < descs.size()) {
            if (cs.expanded_desc_lines >= 1u && std::fabs(cs.expanded_desc_wrap_w - desc_max) < 4.0f) {
                dlines = cs.expanded_desc_lines;
            } else {
                const std::string_view raw = descs[i].description_utf8.empty()
                                                 ? std::string_view(descs[i].id)
                                                 : std::string_view(descs[i].description_utf8);
                dlines = EstimateWrappedDescLines(raw, desc_max, cap_px);
            }
        }
        h += DpToPx(kCardHdrDp, s) + static_cast<float>(dlines - 1u) * DpToPx(kDescLineStepDp, s);
        if (cs.expanded && !cs.params.empty()) {
            const std::string preset_val = FindActivePresetValue(cfg, cs.plugin_id, cs.params);
            std::string last_grp;
            float bh = 0.0f;
            for (const auto& pr : cs.params) {
                if (!IsPluginParamVisible(cfg, cs.plugin_id, cs.params, pr, preset_val)) continue;
                if (!pr.group_utf8.empty() && pr.group_utf8 != last_grp) {
                    last_grp = pr.group_utf8;
                    bh += DpToPx(kGroupHdrDp, s);
                }
                bh += DpToPx(kParamRowDp, s);
            }
            if (bh > 0.0f) h += bh + DpToPx(12.0f, s);
        }
        if (i + 1u < plugin_cards_.size()) h += DpToPx(kCardGapDp, s);
    }
    return h;
}

void SettingsView::EmitPluginList(qv::rhi::ISdfUiBatcher& b, const UiTokens& tok,
                                  const Rect& row_rect, const qv::core::AppConfig& cfg) noexcept {
    const float s = tok.dpi_scale, bw1 = std::max(1.0f, DpToPx(1.0f, s));
    const float body_px = tok.font_body_dip * s, cap_px = tok.font_caption_dip * s;
    const auto lang = tok.resolved_language;
    const uint32_t card_fill = tok.is_dark ? 0x26080A10u : 0x10000000u;
    const uint32_t recessed = tok.is_dark ? 0x2E000000u : 0x12000000u;

    // 1. Compact top action bar: [ Open Plugins Folder ]  [ Rescan ]
    const float bar_h = DpToPx(kPluginBarDp, s), btn_h = DpToPx(26.0f, s), gap = DpToPx(8.0f, s);
    const std::string_view open_lbl = GetString(lang, StringId::Settings_Action_OpenPluginsDir);
    const std::string_view scan_lbl = GetString(lang, StringId::Settings_Action_RescanPlugins);
    const float scan_w = std::max(DpToPx(76.0f, s), b.MeasureTextWidthPx(scan_lbl, body_px, tok.locale_bcp47, false) + DpToPx(24.0f, s));
    const float open_w = std::max(DpToPx(108.0f, s), b.MeasureTextWidthPx(open_lbl, body_px, tok.locale_bcp47, false) + DpToPx(24.0f, s));
    const float bar_by = row_rect.y + (bar_h - btn_h) * 0.5f;
    pl_rescan_rect_ = Rect{row_rect.Right() - DpToPx(4.0f, s) - scan_w, bar_by, scan_w, btn_h};
    pl_open_dir_rect_ = Rect{pl_rescan_rect_.x - gap - open_w, bar_by, open_w, btn_h};
    if (bar_by >= content_rect_.y - 1.0f && bar_by + btn_h <= content_rect_.Bottom() + 1.0f) {
        widgets::ButtonOpts obo{};
        obo.variant = widgets::ButtonVariant::Secondary;
        obo.label = open_lbl;
        obo.pill_shape = true;
        obo.hovered = (hover_pl_bar_btn_ == 0);
        widgets::DrawButton(b, tok, pl_open_dir_rect_, obo);

        widgets::ButtonOpts sbo{};
        sbo.variant = widgets::ButtonVariant::Secondary;
        sbo.label = scan_lbl;
        sbo.pill_shape = true;
        sbo.hovered = (hover_pl_bar_btn_ == 1);
        widgets::DrawButton(b, tok, pl_rescan_rect_, sbo);
    }

    if (!plugin_host_ || plugin_cards_.empty()) return;

    float y = row_rect.y + bar_h + DpToPx(kPluginBarGapDp, s);
    const auto& descs = plugin_host_->Plugins();
    char fit_buf[256]{};

    for (size_t ci = 0; ci < plugin_cards_.size() && ci < descs.size(); ++ci) {
        auto& cs = plugin_cards_[ci];
        const auto& d = descs[ci];
        const float px = row_rect.x + DpToPx(12.0f, s);
        const float tx = px + DpToPx(18.0f, s);
        const float desc_max = std::max(40.0f, row_rect.Right() - tx - DpToPx(14.0f, s));
        const std::string_view raw_desc = (d.incompatible_abi && !d.abi_status_note.empty())
                                              ? std::string_view(d.abi_status_note)
                                              : (d.description_utf8.empty() ? std::string_view(d.id) : std::string_view(d.description_utf8));

        std::string_view desc_lines[kMaxExpandedDescLines]{};
        char desc_tail_buf[256]{};
        uint8_t desc_line_cnt = 1u;
        if (cs.expanded) {
            desc_line_cnt = std::max<uint8_t>(1u, WrapMultiLineUtf8(b, raw_desc, desc_max, cap_px, tok.locale_bcp47, desc_lines, desc_tail_buf));
            cs.expanded_desc_lines = desc_line_cnt;
            cs.expanded_desc_wrap_w = desc_max;
        } else {
            desc_lines[0] = FitSingleLineUtf8(b, raw_desc, desc_max, cap_px, tok.locale_bcp47, false, desc_tail_buf);
        }
        const float desc_step = DpToPx(kDescLineStepDp, s);
        const float hdr_h = DpToPx(kCardHdrDp, s) + static_cast<float>(desc_line_cnt - 1u) * desc_step;
        cs.header_rect = Rect{row_rect.x, y, row_rect.w, hdr_h};
        cs.ctrl_rects.assign(cs.params.size(), Rect{});
        cs.info_rects.assign(cs.params.size(), Rect{});
        cs.reset_rects.assign(cs.params.size(), Rect{});

        const std::string preset_val = FindActivePresetValue(cfg, cs.plugin_id, cs.params);
        float body_h = 0.0f;
        if (cs.expanded && !cs.params.empty()) {
            std::string last_grp;
            for (const auto& pr : cs.params) {
                if (!IsPluginParamVisible(cfg, cs.plugin_id, cs.params, pr, preset_val)) continue;
                if (!pr.group_utf8.empty() && pr.group_utf8 != last_grp) {
                    last_grp = pr.group_utf8;
                    body_h += DpToPx(kGroupHdrDp, s);
                }
                body_h += DpToPx(kParamRowDp, s);
            }
            if (body_h > 0.0f) body_h += DpToPx(12.0f, s);
        }

        const Rect card_r{row_rect.x, y, row_rect.w, hdr_h + body_h};
        if (card_r.Bottom() >= content_rect_.y && card_r.y <= content_rect_.Bottom()) {
            PushPlRect(b, card_r, DpToPx(10.0f, s), card_fill,
                       cs.expanded ? ScaleColorAlpha(tok.border_strong, 0.72f) : ScaleColorAlpha(tok.border_subtle, 0.55f),
                       bw1, &content_rect_);
            const bool hdr_hov = (hover_pl_card_ == static_cast<int32_t>(ci) && hover_pl_param_ == -1);
            if (hdr_hov) {
                PushPlRect(b, cs.header_rect, DpToPx(10.0f, s), ScaleColorAlpha(tok.bg_hover, 0.45f), 0u, 0.0f, &content_rect_);
            }
        }

        // Row 1 (Title + aligned chevron + right badges + enable toggle) — strictly guarded inside vertical content_rect_!
        const float title_y = cs.header_rect.y + DpToPx(11.0f, s);
        const float title_cy = title_y + body_px * 0.60f;
        const float ph = DpToPx(20.0f, s), py = title_cy - ph * 0.5f;
        const float tog_w = DpToPx(36.0f, s), tog_h = DpToPx(20.0f, s);
        float rx = cs.header_rect.Right() - DpToPx(12.0f, s);
        cs.enable_rect = Rect{rx - tog_w, title_cy - tog_h * 0.5f, tog_w, tog_h};
        rx = cs.enable_rect.x - DpToPx(8.0f, s);
        const std::string_view badge = d.incompatible_abi
                                           ? GetString(lang, StringId::Settings_Badge_UpdateRequired)
                                           : InterfaceBadge(d.interfaces_mask);
        const float bw_px = b.MeasureTextWidthPx(badge, cap_px, tok.locale_bcp47, false) + DpToPx(14.0f, s);
        const Rect br{rx - bw_px, py, bw_px, ph};
        rx = br.x - DpToPx(6.0f, s);
        const std::string ver_lbl = "v" + d.version_str;
        const float vw_px = b.MeasureTextWidthPx(ver_lbl, cap_px, tok.locale_bcp47, false) + DpToPx(12.0f, s);
        const Rect vr{rx - vw_px, py, vw_px, ph};

        if (py >= content_rect_.y && py + ph <= content_rect_.Bottom() &&
            title_y >= content_rect_.y && title_y + body_px * 1.25f <= content_rect_.Bottom()) {
            if (cs.expanded) {
                const float csz = DpToPx(11.0f, s);
                (void)b.PushVectorIcon("ui.chevron_down", px, title_cy - csz * 0.5f, csz, tok.fg_muted);
            } else {
                const std::string_view chev("\xE2\x96\xB8");
                b.PushTextRun(chev, px + DpToPx(1.0f, s), title_y, DpToPx(14.0f, s), body_px, tok.fg_muted, tok.locale_bcp47, true);
            }
            const float title_max = std::max(32.0f, vr.x - tx - DpToPx(10.0f, s));
            const std::string_view title_fit = FitSingleLineUtf8(b, d.display_name_utf8, title_max, body_px, tok.locale_bcp47, true, fit_buf);
            b.PushTextRun(title_fit, tx, title_y, title_max, body_px, tok.fg_normal, tok.locale_bcp47, true);

            PushPlRect(b, br, ph * 0.5f, d.incompatible_abi ? ScaleColorAlpha(tok.danger, 0.25f) : ScaleColorAlpha(tok.accent, 0.18f),
                       d.incompatible_abi ? tok.danger : ScaleColorAlpha(tok.accent, 0.45f), bw1, &content_rect_);
            b.PushTextRun(badge, br.x + DpToPx(7.0f, s), br.CenterY() - cap_px * 0.65f, bw_px, cap_px,
                          d.incompatible_abi ? tok.danger : tok.accent, tok.locale_bcp47, false);
            PushPlRect(b, vr, ph * 0.5f, recessed, tok.border_subtle, bw1, &content_rect_);
            b.PushTextRun(ver_lbl, vr.x + DpToPx(6.0f, s), vr.CenterY() - cap_px * 0.65f, vw_px, cap_px,
                          tok.fg_muted, tok.locale_bcp47, false);
            const auto* pc = cfg.FindPluginConfig(cs.plugin_id);
            widgets::ToggleOpts eno{};
            eno.checked = !d.incompatible_abi && (!pc || pc->enabled);
            eno.disabled = d.incompatible_abi;
            eno.hovered = !d.incompatible_abi && (hover_pl_card_ == static_cast<int32_t>(ci) && hover_pl_param_ == -2);
            widgets::DrawToggle(b, tok, cs.enable_rect, eno);
        }

        // Row 2 (Description or incompatible version note) — collapsed: 1-line ellipsis; expanded: full wrapped multi-line!
        const float desc_y0 = cs.header_rect.y + DpToPx(33.0f, s);
        const uint32_t desc_col = d.incompatible_abi ? ScaleColorAlpha(tok.danger, 0.88f) : tok.fg_muted;
        for (uint8_t li = 0u; li < desc_line_cnt; ++li) {
            const float ly = desc_y0 + static_cast<float>(li) * desc_step;
            if (!desc_lines[li].empty() && ly >= content_rect_.y && ly + cap_px * 1.25f <= content_rect_.Bottom()) {
                b.PushTextRun(desc_lines[li], tx, ly, desc_max, cap_px, desc_col, tok.locale_bcp47, false);
            }
        }

        y += hdr_h;
        if (cs.expanded && !cs.params.empty()) {
            if (body_h > 0.0f && y >= content_rect_.y && y <= content_rect_.Bottom()) {
                PushPlRect(b, Rect{row_rect.x + DpToPx(14.0f, s), y, std::max(10.0f, row_rect.w - DpToPx(28.0f, s)), 1.0f},
                           0.0f, ScaleColorAlpha(tok.divider, 0.42f), 0u, 0.0f, &content_rect_);
            }
            y += DpToPx(4.0f, s);
            std::string last_grp;
            for (size_t pi = 0; pi < cs.params.size(); ++pi) {
                const auto& pr = cs.params[pi];
                if (!IsPluginParamVisible(cfg, cs.plugin_id, cs.params, pr, preset_val)) continue;
                if (!pr.group_utf8.empty() && pr.group_utf8 != last_grp) {
                    last_grp = pr.group_utf8;
                    if (y >= content_rect_.y && y + DpToPx(kGroupHdrDp, s) <= content_rect_.Bottom()) {
                        const float bar_w = DpToPx(3.0f, s), bar_h_g = DpToPx(13.0f, s);
                        PushPlRect(b, Rect{row_rect.x + DpToPx(16.0f, s), y + DpToPx(5.5f, s), bar_w, bar_h_g},
                                   bar_w * 0.5f, tok.accent, 0u, 0.0f, &content_rect_);
                        const float gm = std::max(30.0f, row_rect.w - DpToPx(44.0f, s));
                        b.PushTextRun(FitSingleLineUtf8(b, pr.group_utf8, gm, cap_px, tok.locale_bcp47, true, fit_buf),
                                      row_rect.x + DpToPx(24.0f, s), y + DpToPx(5.0f, s), gm, cap_px, tok.fg_normal, tok.locale_bcp47, true);
                    }
                    y += DpToPx(kGroupHdrDp, s);
                }
                const float rh = DpToPx(kParamRowDp, s), ch = DpToPx(24.0f, s);
                const float cw = (pr.type == QVX_PARAM_TYPE_BOOL) ? DpToPx(42.0f, s) : std::min(DpToPx(200.0f, s), row_rect.w * 0.44f);
                const Rect cr{row_rect.Right() - DpToPx(14.0f, s) - cw, y + (rh - ch) * 0.5f, cw, ch};
                cs.ctrl_rects[pi] = cr;
                if (y >= content_rect_.y && y + rh <= content_rect_.Bottom()) {
                    const bool modified = IsPluginParamModified(cfg, cs.plugin_id, pr);
                    const float rd = DpToPx(22.0f, s);
                    if (modified) {
                        const Rect rr{cr.x - DpToPx(6.0f, s) - rd, y + (rh - rd) * 0.5f, rd, rd};
                        cs.reset_rects[pi] = rr;
                        const bool rhov = (hover_pl_reset_card_ == static_cast<int32_t>(ci) && hover_pl_reset_param_ == static_cast<int32_t>(pi));
                        if (rhov) PushPlRect(b, rr, rd * 0.5f, tok.bg_hover, 0u, 0.0f, &content_rect_);
                        const Rect ic = CenterIn(rr, DpToPx(12.0f, s), DpToPx(12.0f, s));
                        (void)b.PushVectorIcon("transform.rotate_left", ic.x, ic.y, ic.w, rhov ? tok.accent : tok.fg_muted);
                    }
                    const float lbl_x = row_rect.x + DpToPx(18.0f, s);
                    const float max_lbl_r = modified ? (cs.reset_rects[pi].x - DpToPx(6.0f, s)) : (cr.x - DpToPx(10.0f, s));
                    const bool has_tip = !pr.tooltip_utf8.empty();
                    const float info_box = DpToPx(18.0f, s), info_gap = DpToPx(4.0f, s);
                    const float lm = std::max(30.0f, max_lbl_r - lbl_x - (has_tip ? (info_box + info_gap) : 0.0f));
                    const std::string_view fitted = FitSingleLineUtf8(b, pr.label_utf8, lm, body_px, tok.locale_bcp47, false, fit_buf);
                    b.PushTextRun(fitted, lbl_x, y + (rh - body_px) * 0.5f - 1.0f, lm, body_px, tok.fg_normal, tok.locale_bcp47, false);
                    if (has_tip) {
                        const float tw = std::min(lm, b.MeasureTextWidthPx(fitted, body_px, tok.locale_bcp47, false));
                        const Rect ir{std::min(max_lbl_r - info_box, lbl_x + tw + info_gap), y + (rh - info_box) * 0.5f, info_box, info_box};
                        cs.info_rects[pi] = ir;
                        const Rect ic = CenterIn(ir, DpToPx(13.0f, s), DpToPx(13.0f, s));
                        const bool ihov = (hover_pl_info_card_ == static_cast<int32_t>(ci) && hover_pl_info_param_ == static_cast<int32_t>(pi));
                        (void)b.PushVectorIcon("view.info", ic.x, ic.y, ic.w, ihov ? tok.accent : ScaleColorAlpha(tok.fg_muted, 0.72f));
                    }
                    const bool phov = (hover_pl_card_ == static_cast<int32_t>(ci) && hover_pl_param_ == static_cast<int32_t>(pi));
                    switch (pr.type) {
                        case QVX_PARAM_TYPE_BOOL: {
                            const float val = ReadPluginParamNum(cfg, cs.plugin_id, pr);
                            widgets::ToggleOpts to{};
                            to.checked = (val >= 0.5f);
                            to.hovered = phov;
                            widgets::DrawToggle(b, tok, cr, to);
                            break;
                        }
                        case QVX_PARAM_TYPE_INT:
                        case QVX_PARAM_TYPE_FLOAT: {
                            const bool is_i = (pr.type == QVX_PARAM_TYPE_INT);
                            const float mn = is_i ? static_cast<float>(pr.int_min) : pr.float_min;
                            const float mx = is_i ? static_cast<float>(pr.int_max) : pr.float_max;
                            const float val = ReadPluginParamNum(cfg, cs.plugin_id, pr);
                            char vb[32]{};
                            FormatSliderValueWithUnit(pr, val, vb);
                            widgets::PillSliderOpts ps{};
                            ps.value_01 = std::clamp((val - mn) / std::max(0.0001f, mx - mn), 0.0f, 1.0f);
                            ps.value_text = vb;
                            ps.hovered = phov;
                            ps.sub_hover = (phov && drag_pl_card_ < 0) ? hover_pl_slider_sub_ : 0;
                            widgets::DrawPillSlider(b, tok, cr, ps);
                            break;
                        }
                        case QVX_PARAM_TYPE_ENUM: {
                            const float val = ReadPluginParamNum(cfg, cs.plugin_id, pr);
                            const int32_t iv = static_cast<int32_t>(std::lround(val));
                            std::string_view cur_lbl = "\xE2\x80\x94";
                            for (const auto& op : pr.enum_options) if (op.value == iv) { cur_lbl = op.label_utf8; break; }
                            PushPlRect(b, cr, ch * 0.5f, recessed, phov ? tok.accent : tok.border_subtle, bw1);
                            const float em = std::max(12.0f, cr.w - DpToPx(28.0f, s));
                            b.PushTextRun(FitSingleLineUtf8(b, cur_lbl, em, body_px, tok.locale_bcp47, false, fit_buf),
                                          cr.x + DpToPx(10.0f, s), cr.CenterY() - body_px * 0.65f, em, body_px, tok.fg_normal, tok.locale_bcp47, false);
                            const float csz = DpToPx(11.0f, s);
                            (void)b.PushVectorIcon("ui.chevron_down", cr.Right() - DpToPx(18.0f, s), cr.CenterY() - csz * 0.5f, csz, tok.fg_muted);
                            break;
                        }
                        case QVX_PARAM_TYPE_STRING: {
                            if (edit_pl_card_ == static_cast<int32_t>(ci) && edit_pl_param_ == static_cast<int32_t>(pi)) {
                                edit_pl_rect_ = cr;
                                plugin_str_field_.Emit(b, tok, cr, 1.0f);
                            } else {
                                std::string sv = pr.str_default;
                                (void)cfg.GetPluginParamString(cs.plugin_id, pr.id, sv);
                                PushPlRect(b, cr, ch * 0.5f, recessed, phov ? tok.accent : tok.border_subtle, bw1);
                                const float sm = std::max(12.0f, cr.w - DpToPx(20.0f, s));
                                const std::string_view disp = sv.empty() ? std::string_view("...") : FitSingleLineUtf8(b, sv, sm, body_px, tok.locale_bcp47, false, fit_buf);
                                b.PushTextRun(disp, cr.x + DpToPx(10.0f, s), cr.CenterY() - body_px * 0.65f, sm, body_px,
                                              sv.empty() ? tok.fg_muted : tok.fg_normal, tok.locale_bcp47, false);
                            }
                            break;
                        }
                        case QVX_PARAM_TYPE_ACTION: {
                            widgets::ButtonOpts abo{};
                            abo.variant = widgets::ButtonVariant::Secondary;
                            abo.pill_shape = true;
                            abo.label = pr.label_utf8;
                            abo.hovered = phov;
                            widgets::DrawButton(b, tok, cr, abo);
                            break;
                        }
                        default: break;
                    }
                }
                y += rh;
            }
            if (body_h > 0.0f) y += DpToPx(8.0f, s);
        }
        if (ci + 1u < plugin_cards_.size()) y += DpToPx(kCardGapDp, s);
    }
}

void SettingsView::EmitPluginDropdownPopup(qv::rhi::ISdfUiBatcher& b, const UiTokens& tok,
                                           const qv::core::AppConfig& cfg) noexcept {
    if (open_pl_enum_card_ < 0 || open_pl_enum_param_ < 0) return;
    if (static_cast<size_t>(open_pl_enum_card_) >= plugin_cards_.size()) return;
    const auto& cs = plugin_cards_[static_cast<size_t>(open_pl_enum_card_)];
    if (static_cast<size_t>(open_pl_enum_param_) >= cs.params.size()) return;
    const auto& pr = cs.params[static_cast<size_t>(open_pl_enum_param_)];
    const float s = tok.dpi_scale, pad = DpToPx(4.0f, s), item_h = DpToPx(26.0f, s), bw1 = std::max(1.0f, DpToPx(1.0f, s));
    const float pop_h = std::min(DpToPx(240.0f, s), static_cast<float>(pr.enum_options.size()) * item_h + pad * 2.0f);
    float py = pl_enum_anchor_.Bottom() + DpToPx(3.0f, s);
    if (py + pop_h > panel_rect_.Bottom() - DpToPx(8.0f, s)) {
        py = std::max(panel_rect_.y + DpToPx(8.0f, s), pl_enum_anchor_.y - pop_h - DpToPx(3.0f, s));
    }
    const Rect pop{pl_enum_anchor_.x, py, std::max(pl_enum_anchor_.w, DpToPx(160.0f, s)), pop_h};
    qv::rhi::SdfPrimitive pp{};
    pop.ToArray(pp.rect);
    pp.corner_radius = DpToPx(10.0f, s);
    pp.squircle_n = 4.0f;
    pp.fill_rgba8 = tok.is_dark ? 0xFA1B1E26u : 0xFAF7F9FCu;
    pp.border_rgba8 = tok.border_strong;
    pp.border_width = bw1;
    pp.shadow_sigma = DpToPx(10.0f, s);
    pp.shadow_alpha = tok.is_dark ? 0.38f : 0.18f;
    b.PushPrimitive(pp);

    const float cur_v = ReadPluginParamNum(cfg, cs.plugin_id, pr);
    const int32_t iv = static_cast<int32_t>(std::lround(cur_v));
    const float font_px = tok.font_body_dip * s;
    const int32_t max_vis = static_cast<int32_t>(std::max(1.0f, std::floor((pop.h - pad * 2.0f) / item_h)));
    const int32_t cnt = static_cast<int32_t>(pr.enum_options.size());
    dropdown_scroll_off_ = std::clamp(dropdown_scroll_off_, 0, std::max(0, cnt - max_vis));
    char fit_buf[256]{};
    for (int32_t k = 0; k < max_vis && (dropdown_scroll_off_ + k) < cnt; ++k) {
        const auto& op = pr.enum_options[static_cast<size_t>(dropdown_scroll_off_ + k)];
        const Rect ir{pop.x + pad, pop.y + pad + static_cast<float>(k) * item_h, pop.w - pad * 2.0f, item_h};
        const bool sel = (op.value == iv), hov = ((dropdown_scroll_off_ + k) == hover_dropdown_opt_);
        if (sel) PushPlRect(b, ir, DpToPx(6.0f, s), tok.accent);
        else if (hov) PushPlRect(b, ir, DpToPx(6.0f, s), tok.bg_hover);
        const float om = std::max(12.0f, ir.w - DpToPx(20.0f, s));
        b.PushTextRun(FitSingleLineUtf8(b, op.label_utf8, om, font_px, tok.locale_bcp47, sel, fit_buf),
                      ir.x + DpToPx(10.0f, s), ir.CenterY() - font_px * 0.65f,
                      om, font_px, sel ? tok.accent_fg : tok.fg_normal, tok.locale_bcp47, sel);
    }
}

} // namespace qv::ui
