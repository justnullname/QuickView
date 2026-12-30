#include "qv_ui/gallery_view.h"
#include "qv_ui/info_panel.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace qv::ui {

namespace {

std::string_view ParentFolderNameUtf8(std::string_view full_path) noexcept {
    if (full_path.empty()) return {};
    size_t last_sep = full_path.find_last_of("\\/");
    if (last_sep == std::string_view::npos || last_sep == 0u) return {};
    std::string_view dir = full_path.substr(0u, last_sep);
    while (dir.size() > 1u && (dir.back() == '\\' || dir.back() == '/')) {
        dir.remove_suffix(1u);
    }
    const size_t prev_sep = dir.find_last_of("\\/");
    if (prev_sep == std::string_view::npos) return dir;
    return dir.substr(prev_sep + 1u);
}

void AppendDetailColumn(std::string& dst, std::string_view seg) {
    if (seg.empty()) return;
    if (!dst.empty()) dst += "  |  ";
    dst.append(seg.data(), seg.size());
}

} // namespace

void GalleryView::ApplyConfig(const qv::core::AppConfig& cfg, bool apply_startup_state) noexcept {
    GalleryConfig gc{};
    gc.trigger_mode = std::clamp(cfg.gallery_trigger_mode, 0, 3);
    gc.always_show_filmstrip = cfg.show_filmstrip;
    gc.expand_on_click_only = cfg.gallery_expand_on_click;
    gc.keep_visible_on_thumb_click = cfg.gallery_keep_on_thumb_click;
    gc.trigger_area_height_dp = std::clamp(cfg.gallery_trigger_area_h, 5.0f, 100.0f);
    gc.dwell_time_sec = std::clamp(cfg.gallery_dwell_time, 0.05f, 2.0f);
    gc.exit_delay_sec = std::clamp(cfg.gallery_exit_delay, 0.10f, 3.0f);
    gc.thumbnail_size_px = std::clamp(cfg.gallery_thumbnail_size, 0, 300);
    gc.filmstrip_height_dp = std::clamp(cfg.gallery_filmstrip_height, 80.0f, 300.0f);
    gc.view_style = std::clamp(cfg.gallery_view_style, 0, 1);
    gc.backdrop_opacity_pct = std::clamp(cfg.gallery_backdrop_opacity, 0.0f, 100.0f);
    gc.detail_columns_mask = cfg.gallery_detail_columns_mask & 0x3Fu;
    SetConfig(gc, apply_startup_state);
}

void GalleryView::SetConfig(const GalleryConfig& cfg, bool apply_startup_state) noexcept {
    cfg_ = cfg;
    cfg_.trigger_mode = std::clamp(cfg_.trigger_mode, 0, 3);
    cfg_.filmstrip_height_dp = std::clamp(cfg_.filmstrip_height_dp, 80.0f, 300.0f);
    view_style_ = (cfg_.view_style == 1) ? GalleryViewStyle::Detail : GalleryViewStyle::Grid;
    if (cfg_.thumbnail_size_px <= 0) {
        auto_cols_ = true;
    } else {
        auto_cols_ = false;
        preferred_thumb_px_ = std::clamp(static_cast<float>(cfg_.thumbnail_size_px), kThumbMinPx, kThumbMaxPx);
        applied_thumb_tier_ = ResolveThumbTierPx(preferred_thumb_px_, 1.0f);
    }
    if (apply_startup_state) {
        pinned_ = cfg_.always_show_filmstrip;
        if (pinned_ && mode_ == GalleryMode::Hidden) {
            mode_ = GalleryMode::Filmstrip;
        }
    } else {
        pinned_ = cfg_.always_show_filmstrip;
    }
}

bool GalleryView::ConsumePendingConfigWriteback(GalleryPendingWriteback& out) noexcept {
    if (!pending_writeback_.thumb_size_dirty &&
        !pending_writeback_.view_style_dirty &&
        !pending_writeback_.pin_dirty &&
        !pending_writeback_.filmstrip_height_dirty) {
        return false;
    }
    out = pending_writeback_;
    pending_writeback_ = GalleryPendingWriteback{};
    return true;
}

float GalleryView::BackdropOpacityScale() const noexcept {
    if (cfg_.backdrop_opacity_pct < 10.0f) return 1.0f;
    return std::clamp(cfg_.backdrop_opacity_pct * 0.01f, 0.10f, 1.0f);
}

int32_t GalleryView::ComputeDetailColumnCount(float avail_w_px, float dpi_scale,
                                              uint32_t columns_mask) noexcept {
    const float s = (dpi_scale > 0.25f) ? dpi_scale : 1.0f;
    const uint32_t mask = columns_mask & 0x3Fu;
    int bit_count = 0;
    for (uint32_t m = mask; m != 0u; m &= (m - 1u)) ++bit_count;
    float min_col_w = 320.0f * s;
    if (bit_count >= 5) min_col_w = 480.0f * s;
    else if (bit_count >= 3) min_col_w = 400.0f * s;
    return std::clamp<int32_t>(static_cast<int32_t>(avail_w_px / (min_col_w + 1e-5f)), 1, 4);
}

std::string_view GalleryView::ParentDirPathUtf8(std::string_view full_path) noexcept {
    if (full_path.empty()) return {};
    const size_t last_sep = full_path.find_last_of("\\/");
    if (last_sep == std::string_view::npos || last_sep == 0u) return {};
    std::string_view dir = full_path.substr(0u, last_sep);
    while (dir.size() > 3u && (dir.back() == '\\' || dir.back() == '/')) {
        dir.remove_suffix(1u);
    }
    return dir;
}

std::string GalleryView::FormatFileTimeLocal(int64_t filetime_100ns, int32_t utc_offset_minutes) noexcept {
    // Windows FILETIME: 100ns ticks since 1601-01-01; Unix epoch offset = 11644473600s.
    static constexpr int64_t kTicksPerSec = 10000000LL;
    static constexpr int64_t kWinToUnixSec = 11644473600LL;
    if (filetime_100ns <= kWinToUnixSec * kTicksPerSec) return {};
    const int64_t offset_sec = static_cast<int64_t>(utc_offset_minutes) * 60LL;
    const int64_t local_sec = (filetime_100ns / kTicksPerSec) - kWinToUnixSec + offset_sec;
    int64_t days_total = local_sec / 86400LL;
    int64_t rem_sec = local_sec % 86400LL;
    if (rem_sec < 0) {
        rem_sec += 86400LL;
        --days_total;
    }
    const int32_t hour = static_cast<int32_t>(rem_sec / 3600LL);
    const int32_t minute = static_cast<int32_t>((rem_sec % 3600LL) / 60LL);

    // Howard Hinnant civil-from-days algorithm (pure C++23, zero <ctime>/locale).
    const int64_t z = days_total + 719468LL;
    const int64_t era = (z >= 0 ? z : z - 146096LL) / 146097LL;
    const uint64_t doe = static_cast<uint64_t>(z - era * 146097LL);
    const uint64_t yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    int64_t y = static_cast<int64_t>(yoe) + era * 400LL;
    const uint64_t doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    const uint64_t mp = (5u * doy + 2u) / 153u;
    const uint32_t d = static_cast<uint32_t>(doy - (153u * mp + 2u) / 5u + 1u);
    const uint32_t m = static_cast<uint32_t>(mp < 10u ? mp + 3u : mp - 9u);
    y += (m <= 2u) ? 1 : 0;

    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%04lld-%02u-%02u %02d:%02d",
                  static_cast<long long>(y), m, d, hour, minute);
    return std::string(buf);
}

std::string GalleryView::FormatFileTimeUtc(int64_t filetime_100ns) noexcept {
    return FormatFileTimeLocal(filetime_100ns, 0);
}

std::string GalleryView::FormatDetailMetadataLine(const GalleryItemView& item,
                                                  uint32_t columns_mask,
                                                  Language lang,
                                                  int32_t utc_offset_minutes,
                                                  bool include_location) noexcept {
    std::string out;
    // bit0: Resolution
    if ((columns_mask & 0x01u) != 0u && item.image_width > 0u && item.image_height > 0u) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "%u\xC3\x97%u", item.image_width, item.image_height);
        AppendDetailColumn(out, buf);
    }
    // bit1: Size
    if ((columns_mask & 0x02u) != 0u && item.size_bytes > 0u) {
        AppendDetailColumn(out, InfoPanel::FormatByteSize(item.size_bytes));
    }
    // bit2: Format
    if ((columns_mask & 0x04u) != 0u) {
        const std::string_view fmt = !item.format_utf8.empty() ? item.format_utf8 : item.ext_upper;
        AppendDetailColumn(out, fmt);
    }
    // bit3: Location (parent folder name when inline)
    if (include_location && (columns_mask & 0x08u) != 0u && !item.full_path_utf8.empty()) {
        AppendDetailColumn(out, ParentFolderNameUtf8(item.full_path_utf8));
    }
    // bit4: Modified Time (local offset supplied by PAL)
    if ((columns_mask & 0x10u) != 0u && item.mtime_100ns > 0) {
        AppendDetailColumn(out, FormatFileTimeLocal(item.mtime_100ns, utc_offset_minutes));
    }
    // bit5: Entropy
    if ((columns_mask & 0x20u) != 0u && item.entropy_bits > 0.001f) {
        char buf[24]{};
        std::snprintf(buf, sizeof(buf), "%.2f b", static_cast<double>(item.entropy_bits));
        AppendDetailColumn(out, buf);
    }
    if (item.is_cloud_placeholder) {
        std::string badge = "[";
        badge += LocalizedCloudBadge(lang);
        badge += "]";
        AppendDetailColumn(out, badge);
    }
    return out;
}

std::string_view GalleryView::LocalizedAutoLabel(Language lang) noexcept {
    return GetString(lang, StringId::Settings_Option_Auto);
}

std::string GalleryView::FormatSelectedCount(size_t count, Language lang) noexcept {
    char buf[64]{};
    const std::string_view suf = GetString(lang, StringId::Gallery_SelectedCountSuffix);
    std::snprintf(buf, sizeof(buf), "%zu%.*s", count, static_cast<int>(suf.size()), suf.data());
    return std::string(buf);
}

std::string_view GalleryView::LocalizedCloudBadge(Language lang) noexcept {
    return GetString(lang, StringId::Gallery_CloudBadge);
}

std::string_view GalleryView::LocalizedEmptyState(Language lang) noexcept {
    return GetString(lang, StringId::OSD_FolderEmpty);
}

std::string_view GalleryView::LocalizedPinTooltip(bool pinned, Language lang) noexcept {
    return GetString(lang, pinned ? StringId::Toolbar_Tooltip_Unpin : StringId::Toolbar_Tooltip_Pin);
}

namespace {

std::string TailEllipsizePathUtf8(std::string_view path, float max_w, float font_px,
                                  const qv::rhi::ISdfUiBatcher* batcher) {
    if (path.empty() || max_w <= 1.0f || !batcher) return std::string(path);
    if (batcher->MeasureTextWidthPx(path, font_px, "", false) <= max_w) {
        return std::string(path);
    }
    static constexpr std::string_view kEll = "...";
    size_t lo = 0u;
    size_t hi = path.size();
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2u;
        // Align to UTF-8 lead byte
        size_t start = mid;
        while (start < path.size() && (static_cast<unsigned char>(path[start]) & 0xC0u) == 0x80u) {
            ++start;
        }
        std::string cand(kEll);
        cand.append(path.substr(start));
        if (batcher->MeasureTextWidthPx(cand, font_px, "", false) <= max_w) {
            hi = mid;
        } else {
            lo = mid + 1u;
        }
    }
    while (lo < path.size() && (static_cast<unsigned char>(path[lo]) & 0xC0u) == 0x80u) {
        ++lo;
    }
    std::string out(kEll);
    out.append(path.substr(lo));
    return out;
}

} // namespace

bool GalleryView::GetHoveredTooltip(Rect& out_anchor, std::string_view& out_text,
                                    Language lang, const GalleryDataSource* src) const noexcept {
    if (mode_ == GalleryMode::Filmstrip && pin_hovered_ && !last_pin_rect_.Empty()) {
        out_anchor = last_pin_rect_;
        out_text = LocalizedPinTooltip(pinned_, lang);
        return true;
    }
    if ((mode_ == GalleryMode::Filmstrip || mode_ == GalleryMode::FullGrid) &&
        hovered_index_ >= 0 && src && static_cast<size_t>(hovered_index_) < src->items.size() &&
        !last_hovered_item_rect_.Empty()) {
        const auto& it = src->items[static_cast<size_t>(hovered_index_)];
        cached_tooltip_.assign(it.name_utf8);
        if (it.image_width > 0u && it.image_height > 0u) {
            char dbuf[40]{};
            std::snprintf(dbuf, sizeof(dbuf), "  (%u\xC3\x97%u)", it.image_width, it.image_height);
            cached_tooltip_ += dbuf;
        }
        out_anchor = last_hovered_item_rect_;
        out_text = cached_tooltip_;
        return !cached_tooltip_.empty();
    }
    return false;
}

void GalleryView::EmitDetailCardText(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens,
                                     const Rect& cell, const Rect& thumb_rect,
                                     const GalleryItemView& item,
                                     int32_t utc_offset_minutes) const noexcept {
    const float s = (tokens.dpi_scale > 0.25f) ? tokens.dpi_scale : 1.0f;
    const float body_px = tokens.font_body_dip * s;
    const float caption_px = tokens.font_caption_dip * s;
    const float tx = thumb_rect.Right() + DpToPx(12.0f, s);
    // Leave room on the right for the 24dp hover preview button.
    const float tw = std::max(DpToPx(20.0f, s), cell.Right() - tx - DpToPx(34.0f, s));
    const std::string name = InfoPanel::MiddleEllipsizeUtf8(item.name_utf8, tw, body_px, &batcher);
    batcher.PushTextRun(name, tx, cell.y + DpToPx(8.0f, s), tw, body_px,
                        tokens.fg_normal, tokens.locale_bcp47, false);

    const bool show_loc_line = ((cfg_.detail_columns_mask & 0x08u) != 0u) && !item.full_path_utf8.empty();
    const std::string meta = FormatDetailMetadataLine(
        item, cfg_.detail_columns_mask, tokens.resolved_language, utc_offset_minutes, false);
    if (!meta.empty()) {
        batcher.PushTextRun(meta, tx, cell.y + DpToPx(28.0f, s), tw, caption_px,
                            tokens.fg_muted, tokens.locale_bcp47, false);
    }
    if (show_loc_line && cell.h >= DpToPx(64.0f, s)) {
        const std::string_view dir = ParentDirPathUtf8(item.full_path_utf8);
        if (!dir.empty()) {
            const std::string ell = TailEllipsizePathUtf8(dir, tw, caption_px, &batcher);
            batcher.PushTextRun(ell, tx, cell.y + DpToPx(46.0f, s), tw, caption_px,
                                ScaleColorAlpha(tokens.fg_muted, 0.78f), tokens.locale_bcp47, false);
        }
    }
}

void GalleryView::EmitEmptyState(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens,
                                 const Rect& area) const noexcept {
    const std::string_view msg = LocalizedEmptyState(tokens.resolved_language);
    if (msg.empty() || area.Empty()) return;
    const float s = (tokens.dpi_scale > 0.25f) ? tokens.dpi_scale : 1.0f;
    const float body_px = tokens.font_body_dip * s;
    const float tw = batcher.MeasureTextWidthPx(msg, body_px, tokens.locale_bcp47, false);
    const float x = std::max(area.x + DpToPx(12.0f, s), area.CenterX() - tw * 0.5f);
    const float y = area.CenterY() - body_px * 0.5f;
    batcher.PushTextRun(msg, x, y, std::max(DpToPx(40.0f, s), area.w - DpToPx(24.0f, s)),
                        body_px, tokens.fg_muted, tokens.locale_bcp47, false);
}

size_t GalleryView::MultiSelectedCount() const noexcept {
    size_t c = 0u;
    for (uint8_t v : multi_selected_) {
        if (v != 0u) ++c;
    }
    return c;
}

bool GalleryView::IsMultiSelected(size_t index) const noexcept {
    return index < multi_selected_.size() && multi_selected_[index] != 0u;
}

void GalleryView::ClearMultiSelection() noexcept {
    multi_selected_.clear();
    multi_anchor_ = -1;
}

void GalleryView::ToggleMultiSelect(size_t index, size_t total, bool shift_range) noexcept {
    if (index >= total) return;
    if (multi_selected_.size() < total) {
        multi_selected_.resize(total, 0u);
    }
    if (shift_range && multi_anchor_ >= 0 && static_cast<size_t>(multi_anchor_) < total) {
        const size_t lo = std::min(static_cast<size_t>(multi_anchor_), index);
        const size_t hi = std::max(static_cast<size_t>(multi_anchor_), index);
        for (size_t i = lo; i <= hi; ++i) {
            multi_selected_[i] = 1u;
        }
    } else {
        multi_selected_[index] = (multi_selected_[index] == 0u) ? 1u : 0u;
        multi_anchor_ = static_cast<int32_t>(index);
    }
}

void GalleryView::EmitGridBottomBar(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens,
                                    float vp_w, const GridMetrics& gm) const noexcept {
    (void)vp_w;
    const float s = (tokens.dpi_scale > 0.25f) ? tokens.dpi_scale : 1.0f;
    const float caption_px = tokens.font_caption_dip * s;
    widgets::DrawSurface(batcher, tokens, SurfaceVariant::ClearCapsule, gm.bar_rect, gm.bar_rect.h * 0.5f, 1.0f);

    const float mode_ic = DpToPx(16.0f, s);
    const Rect mode_rects[2] = {gm.grid_btn_rect, gm.detail_btn_rect};
    static constexpr std::string_view kModeIcons[2] = {"view.gallery", "gallery.detail"};
    for (int m = 0; m < 2; ++m) {
        const bool active = (m == 0) ? (view_style_ == GalleryViewStyle::Grid) : (view_style_ == GalleryViewStyle::Detail);
        const bool hov = (seg_hovered_ == m);
        if (hov) {
            qv::rhi::SdfPrimitive hb{};
            mode_rects[m].ToArray(hb.rect);
            hb.corner_radius = DpToPx(5.0f, s);
            hb.fill_rgba8 = tokens.bg_hover;
            batcher.PushPrimitive(hb);
        }
        const Rect ir = CenterIn(mode_rects[m], mode_ic, mode_ic);
        const uint32_t col = active ? tokens.accent_text_primary : ScaleColorAlpha(tokens.fg_normal, hov ? 0.90f : 0.45f);
        (void)batcher.PushVectorIcon(kModeIcons[m], ir.x, ir.y, mode_ic, col);
    }

    if (auto_hovered_) {
        qv::rhi::SdfPrimitive ah{};
        gm.auto_rect.ToArray(ah.rect);
        ah.corner_radius = DpToPx(4.0f, s);
        ah.fill_rgba8 = tokens.bg_hover;
        batcher.PushPrimitive(ah);
    }
    const uint32_t auto_col = auto_cols_ ? tokens.accent_text_primary : ScaleColorAlpha(tokens.fg_normal, auto_hovered_ ? 0.82f : 0.45f);
    const std::string_view auto_lbl = LocalizedAutoLabel(tokens.resolved_language);
    const float auto_tw = batcher.MeasureTextWidthPx(auto_lbl, caption_px, tokens.locale_bcp47, false);
    batcher.PushTextRun(auto_lbl, std::max(gm.auto_rect.x, gm.auto_rect.Right() - auto_tw - DpToPx(2.0f, s)),
                        gm.bar_rect.CenterY() - DpToPx(6.5f, s), gm.auto_rect.w, caption_px, auto_col, tokens.locale_bcp47, false);

    const float sl_v01 = std::clamp((preferred_thumb_px_ - kThumbMinPx) / (kThumbMaxPx - kThumbMinPx), 0.0f, 1.0f);
    const float tr_h = std::max(2.0f, DpToPx(2.0f, s));
    const float tr_y = gm.bar_rect.CenterY() - tr_h * 0.5f;
    const float thumb_x = gm.slider_rect.x + sl_v01 * gm.slider_rect.w;
    qv::rhi::SdfPrimitive tr{};
    Rect{gm.slider_rect.x, tr_y, gm.slider_rect.w, tr_h}.ToArray(tr.rect);
    tr.corner_radius = tr_h * 0.5f;
    tr.fill_rgba8 = ScaleColorAlpha(tokens.fg_normal, 0.20f);
    batcher.PushPrimitive(tr);
    if (!auto_cols_ && sl_v01 > 0.005f) {
        Rect{gm.slider_rect.x, tr_y, std::max(tr_h, sl_v01 * gm.slider_rect.w), tr_h}.ToArray(tr.rect);
        tr.fill_rgba8 = tokens.accent;
        batcher.PushPrimitive(tr);
    }
    const float th_r = DpToPx((slider_hovered_ || slider_dragging_) ? 6.0f : 5.0f, s);
    qv::rhi::SdfPrimitive th{};
    Rect{thumb_x - th_r, gm.bar_rect.CenterY() - th_r, th_r * 2.0f, th_r * 2.0f}.ToArray(th.rect);
    th.corner_radius = th_r;
    th.fill_rgba8 = auto_cols_ ? ScaleColorAlpha(tokens.fg_normal, 0.38f) : tokens.accent;
    batcher.PushPrimitive(th);

    const float plus_sz = DpToPx(10.0f, s);
    (void)batcher.PushVectorIcon("ui.plus", gm.slider_rect.Right() + DpToPx(8.0f, s),
                                 gm.bar_rect.CenterY() - plus_sz * 0.5f, plus_sz, ScaleColorAlpha(tokens.fg_normal, 0.45f));

    if (const size_t msel = MultiSelectedCount(); msel > 0u) {
        const std::string msel_txt = FormatSelectedCount(msel, tokens.resolved_language);
        const float sx = gm.slider_rect.Right() + DpToPx(28.0f, s);
        batcher.PushTextRun(msel_txt, sx, gm.bar_rect.CenterY() - DpToPx(6.0f, s),
                            std::max(DpToPx(40.0f, s), gm.close_rect.x - sx - DpToPx(12.0f, s)),
                            caption_px, tokens.accent_text_primary, tokens.locale_bcp47, false);
    }

    const float cl_sz = DpToPx(14.0f, s);
    const Rect cl_r = CenterIn(gm.close_rect, cl_sz, cl_sz);
    (void)batcher.PushVectorIcon("ui.close", cl_r.x, cl_r.y, cl_sz,
                                 close_hovered_ ? tokens.accent_text_primary : ScaleColorAlpha(tokens.fg_normal, 0.65f));
}

} // namespace qv::ui
