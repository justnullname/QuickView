#include "qv_ui/gallery_view.h"
#include "qv_core/input_arbiter.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cmath>

namespace qv::ui {

void GalleryView::Open(GalleryMode target_mode, int32_t active_index, uint64_t now_ms) noexcept {
    if (target_mode == GalleryMode::Hidden) {
        Close(true);
        return;
    }
    mode_ = target_mode;
    selected_index_ = active_index;
    last_synced_nav_ = active_index;
    policy_.dismissed_by_user = false;
    hovering_hotspot_ = false;
    hotspot_icon_hovered_ = false;
    hotspot_enter_ms_ = 0u;
    hotspot_dwell_progress_ = 0.0f;
    expand_hover_enter_ms_ = 0u;
    filmstrip_leave_ms_ = 0u;
    film_velocity_x_ = 0.0f;
    recenter_pending_ = false;
    last_user_scroll_ms_ = 0u;
    suppress_hover_until_leave_ = false;
    last_hovered_item_rect_ = Rect{};
    (void)now_ms;
}

void GalleryView::CancelDrag() noexcept {
    dragging_handle_ = false;
    slider_dragging_ = false;
    scrollbar_dragging_ = false;
    resizing_filmstrip_ = false;
    body_drag_pending_ = false;
    body_dragging_h_ = false;
    body_dragging_v_ = false;
    body_drag_moved_ = false;
    body_drag_down_idx_ = -1;
}

void GalleryView::Close(bool by_user) noexcept {
    mode_ = GalleryMode::Hidden;
    CancelDrag();
    hovered_index_ = -1;
    preview_btn_hovered_ = false;
    hovering_hotspot_ = false;
    hotspot_icon_hovered_ = false;
    hotspot_enter_ms_ = 0u;
    hotspot_dwell_progress_ = 0.0f;
    expand_hover_enter_ms_ = 0u;
    filmstrip_leave_ms_ = 0u;
    film_velocity_x_ = 0.0f;
    last_hovered_item_rect_ = Rect{};
    if (by_user) {
        policy_.dismissed_by_user = true;
        suppress_hover_until_leave_ = true;
    }
}

void GalleryView::ToggleFullGrid(int32_t active_index, uint64_t now_ms) noexcept {
    if (mode_ == GalleryMode::FullGrid) {
        if (pinned_) Open(GalleryMode::Filmstrip, active_index, now_ms);
        else Close(true);
    } else {
        Open(GalleryMode::FullGrid, active_index, now_ms);
    }
}

void GalleryView::ToggleFilmstrip(int32_t active_index, uint64_t now_ms) noexcept {
    if (mode_ == GalleryMode::Filmstrip) {
        pinned_ = false;
        Close(true);
    } else {
        Open(GalleryMode::Filmstrip, active_index, now_ms);
    }
}

void GalleryView::SetPinned(bool pinned) noexcept {
    pinned_ = pinned;
    if (pinned_) policy_.dismissed_by_user = false;
}

uint32_t GalleryView::ResolveThumbTierPx(float pref_dp, float dpi_scale) noexcept {
    if (pref_dp >= kThumbTierThresholdPx) return kThumbTierLarge;
    const float s = (dpi_scale > 0.25f) ? dpi_scale : 1.0f;
    return (DpToPx(pref_dp, s) <= kThumbMicroMaxCellPx) ? kThumbTierMicro : kThumbTierSmall;
}

void GalleryView::SetPreferredThumbSizePx(float size_px, uint64_t now_ms) noexcept {
    preferred_thumb_px_ = std::clamp(size_px, kThumbMinPx, kThumbMaxPx);
    slider_tier_dirty_ = true;
    slider_last_change_ms_ = now_ms;
}

void GalleryView::SetModalSuspended(bool suspended, bool always_show_cfg,
                                    int32_t active_index, uint64_t now_ms,
                                    FilmstripSuspendReason reason) noexcept {
    if (suspended) {
        if (policy_.BeginSuspend(reason, mode_ == GalleryMode::Filmstrip, pinned_)) {
            if (mode_ == GalleryMode::Filmstrip) Close(false);
        }
    } else {
        bool restore_pinned = false;
        if (policy_.EndSuspend(reason, always_show_cfg, restore_pinned) && restore_pinned) {
            pinned_ = true;
            Open(GalleryMode::Filmstrip, active_index, now_ms);
        }
    }
}

float GalleryView::FilmstripHeightPx(float viewport_w_px, float viewport_h_px, float dpi_scale,
                                     uint32_t img_w, uint32_t img_h) const noexcept {
    if (mode_ != GalleryMode::Filmstrip || viewport_w_px <= 1.0f || viewport_h_px <= 1.0f) return 0.0f;
    const float s = (dpi_scale > 0.25f) ? dpi_scale : 1.0f;
    const float pref_cell_dp = std::clamp(cfg_.filmstrip_height_dp, 80.0f, 300.0f);
    const float cell_dp = FilmstripPolicy::ComputeAdaptiveCellDp(
        pref_cell_dp, viewport_w_px, viewport_h_px, s, img_w, img_h);
    const float cell_px = DpToPx(cell_dp, s);
    const float gap_px = std::max(DpToPx(8.0f, s), std::floor(cell_px * 0.10f + 0.5f));
    return DpToPx(kFilmstripTopMarginDp, s) + cell_px + gap_px * 2.0f + DpToPx(12.0f, s);
}

float GalleryView::PinnedTopInsetPx(float viewport_w_px, float viewport_h_px, float dpi_scale,
                                    uint32_t img_w, uint32_t img_h) const noexcept {
    if (!pinned_ || mode_ != GalleryMode::Filmstrip) return 0.0f;
    return FilmstripHeightPx(viewport_w_px, viewport_h_px, dpi_scale, img_w, img_h);
}

GalleryView::FilmMetrics GalleryView::ComputeFilmMetrics(float vp_w, float vp_h, float dpi,
                                                         const GalleryDataSource& src) const noexcept {
    FilmMetrics fm{};
    const float s = (dpi > 0.25f) ? dpi : 1.0f;
    const float pref_cell_dp = std::clamp(cfg_.filmstrip_height_dp, 80.0f, 300.0f);
    const float cell_dp = FilmstripPolicy::ComputeAdaptiveCellDp(
        pref_cell_dp, vp_w, vp_h, s, src.main_img_oriented_w, src.main_img_oriented_h);
    const float top_m = DpToPx(kFilmstripTopMarginDp, s);
    const bool narrow = (vp_w < DpToPx(520.0f, s));
    const float outer_x = DpToPx(narrow ? 6.0f : 10.0f, s);
    const float inner_side = DpToPx(40.0f, s);
    fm.cell_px = DpToPx(cell_dp, s);
    fm.gap_px = std::max(DpToPx(8.0f, s), std::floor(fm.cell_px * 0.10f + 0.5f));
    fm.island_r = DpToPx(narrow ? 14.0f : 18.0f, s);
    fm.cell_y_px = top_m + fm.gap_px + DpToPx(4.0f, s);
    fm.side_margin_px = outer_x + inner_side;
    fm.strip_h_px = fm.cell_px + fm.gap_px * 2.0f + DpToPx(12.0f, s);
    fm.strip_rect = Rect{outer_x, top_m, std::max(DpToPx(80.0f, s), vp_w - outer_x * 2.0f), fm.strip_h_px};
    fm.thumbs_clip = Rect{fm.side_margin_px - DpToPx(4.0f, s), top_m + DpToPx(4.0f, s),
                          std::max(0.0f, fm.strip_rect.w - inner_side * 2.0f + DpToPx(8.0f, s)),
                          fm.strip_h_px - DpToPx(8.0f, s)};
    const float pin_sz = DpToPx(24.0f, s);
    fm.pin_rect = Rect{outer_x + DpToPx(8.0f, s), top_m + DpToPx(8.0f, s), pin_sz, pin_sz};
    const float arr_w = DpToPx(28.0f, s), arr_h = DpToPx(44.0f, s);
    const float arr_y = top_m + std::floor((fm.strip_h_px - arr_h) * 0.5f + 0.5f);
    fm.left_arrow_rect = Rect{outer_x + DpToPx(6.0f, s), arr_y, arr_w, arr_h};
    fm.right_arrow_rect = Rect{fm.strip_rect.Right() - DpToPx(6.0f, s) - arr_w, arr_y, arr_w, arr_h};
    const float handle_w = DpToPx(48.0f, s), handle_h = DpToPx(20.0f, s);
    fm.handle_rect = Rect{std::floor(fm.strip_rect.CenterX() - handle_w * 0.5f + 0.5f),
                          fm.strip_rect.Bottom() - DpToPx(2.0f, s), handle_w, handle_h};
    return fm;
}

int32_t GalleryView::HitTestFilmstripItem(float x_px, float y_px,
                                          const FilmMetrics& fm, size_t count) const noexcept {
    if (count == 0u || !fm.thumbs_clip.Contains(x_px, y_px)) return -1;
    if (y_px < fm.cell_y_px || y_px > fm.cell_y_px + fm.cell_px) return -1;
    const float stride = fm.cell_px + fm.gap_px;
    const float rel_x = x_px - fm.side_margin_px + film_scroll_x_;
    if (rel_x < 0.0f) return -1;
    const int32_t idx = static_cast<int32_t>(std::floor(rel_x / stride));
    if (idx < 0 || static_cast<size_t>(idx) >= count) return -1;
    const float in_cell = rel_x - static_cast<float>(idx) * stride;
    return (in_cell <= fm.cell_px) ? idx : -1;
}

void GalleryView::EnsureSelectionVisibleFilmstrip(const FilmMetrics& fm, size_t count) noexcept {
    if (selected_index_ < 0 || static_cast<size_t>(selected_index_) >= count) return;
    const float stride = fm.cell_px + fm.gap_px;
    const float local_m = fm.side_margin_px - fm.strip_rect.x;
    const float total_w = local_m * 2.0f + static_cast<float>(count) * stride - fm.gap_px;
    film_max_scroll_x_ = std::max(0.0f, total_w - fm.strip_rect.w);
    const float item_cx = local_m + static_cast<float>(selected_index_) * stride + fm.cell_px * 0.5f;
    film_scroll_x_ = std::clamp(item_cx - fm.strip_rect.w * 0.5f, 0.0f, film_max_scroll_x_);
}

bool GalleryView::Update(uint64_t now_ms,
                         float viewport_w_px, float viewport_h_px, float dpi_scale,
                         const GalleryDataSource& src) noexcept {
    bool keep_ticking = false;
    const bool large_enough = FilmstripPolicy::IsWindowLargeEnough(viewport_w_px, viewport_h_px, dpi_scale);
    if (!large_enough) {
        if (policy_.BeginSuspend(FilmstripSuspendReason::WindowTooSmall,
                                 mode_ == GalleryMode::Filmstrip, pinned_)) {
            if (mode_ == GalleryMode::Filmstrip) Close(false);
        }
    } else if (policy_.HasReason(FilmstripSuspendReason::WindowTooSmall)) {
        bool restore_pinned = false;
        if (policy_.EndSuspend(FilmstripSuspendReason::WindowTooSmall,
                               src.always_show_filmstrip, restore_pinned) && restore_pinned) {
            pinned_ = true;
            Open(GalleryMode::Filmstrip, src.active_nav_index, now_ms);
        }
    }

    if (src.active_nav_index != last_synced_nav_) {
        last_synced_nav_ = src.active_nav_index;
        selected_index_ = src.active_nav_index;
        if (mode_ == GalleryMode::Filmstrip) {
            if (last_user_scroll_ms_ == 0u || (now_ms >= last_user_scroll_ms_ + kRecenterCooldownMs)) {
                EnsureSelectionVisibleFilmstrip(ComputeFilmMetrics(viewport_w_px, viewport_h_px, dpi_scale, src),
                                               src.items.size());
                recenter_pending_ = false;
            } else {
                recenter_pending_ = true;
            }
        }
    }

    if (recenter_pending_ && mode_ == GalleryMode::Filmstrip) {
        if (now_ms >= last_user_scroll_ms_ + kRecenterCooldownMs) {
            EnsureSelectionVisibleFilmstrip(ComputeFilmMetrics(viewport_w_px, viewport_h_px, dpi_scale, src),
                                           src.items.size());
            recenter_pending_ = false;
        } else {
            keep_ticking = true;
        }
    }

    if (mode_ == GalleryMode::Filmstrip && !body_dragging_h_ && std::fabs(film_velocity_x_) > 15.0f) {
        const float dt = (film_last_inertia_ms_ > 0u && now_ms > film_last_inertia_ms_)
                             ? std::min(0.05f, static_cast<float>(now_ms - film_last_inertia_ms_) * 0.001f)
                             : 0.016f;
        film_last_inertia_ms_ = now_ms;
        film_scroll_x_ = std::clamp(film_scroll_x_ + film_velocity_x_ * dt, 0.0f, film_max_scroll_x_);
        film_velocity_x_ *= std::pow(0.05f, dt);
        if (film_scroll_x_ <= 0.0f || film_scroll_x_ >= film_max_scroll_x_ || std::fabs(film_velocity_x_) <= 15.0f) {
            film_velocity_x_ = 0.0f;
            film_last_inertia_ms_ = 0u;
        } else {
            keep_ticking = true;
        }
    }

    if (slider_tier_dirty_) {
        if (!slider_dragging_ && now_ms >= slider_last_change_ms_ + kSliderDebounceMs) {
            applied_thumb_tier_ = ResolveThumbTierPx(preferred_thumb_px_, dpi_scale);
            slider_tier_dirty_ = false;
            pending_writeback_.thumb_size_dirty = true;
            pending_writeback_.thumb_size_px = auto_cols_ ? 0 : static_cast<int32_t>(std::lround(preferred_thumb_px_));
        } else {
            keep_ticking = true;
        }
    }

    if (mode_ == GalleryMode::Hidden && cfg_.trigger_mode == 1 && !policy_.IsSuspended() && !src.items.empty()) {
        const float dwell_sec = std::max(0.05f, cfg_.dwell_time_sec);
        const float dt = (hotspot_last_tick_ms_ > 0u && now_ms > hotspot_last_tick_ms_)
                             ? std::min(0.25f, static_cast<float>(now_ms - hotspot_last_tick_ms_) * 0.001f)
                             : 0.0f;
        if (hovering_hotspot_ && hotspot_icon_hovered_ && hotspot_enter_ms_ != 0u && !suppress_hover_until_leave_) {
            const float elapsed_p = (now_ms >= hotspot_enter_ms_)
                                        ? (static_cast<float>(now_ms - hotspot_enter_ms_) / (dwell_sec * 1000.0f))
                                        : 0.0f;
            hotspot_dwell_progress_ = std::clamp(std::max(hotspot_dwell_progress_ + dt / dwell_sec, elapsed_p), 0.0f, 1.0f);
            hotspot_last_tick_ms_ = now_ms;
            if (hotspot_dwell_progress_ >= 1.0f) {
                Open(GalleryMode::Filmstrip, src.active_nav_index, now_ms);
            } else {
                keep_ticking = true;
            }
        } else if (hotspot_dwell_progress_ > 0.0f) {
            // Smooth ripple decay on pass-through / exit (matching v6 m_hoverDelayTimer -= dt * 2.0).
            hotspot_dwell_progress_ = std::max(0.0f, hotspot_dwell_progress_ - dt * 2.5f);
            hotspot_last_tick_ms_ = now_ms;
            if (hotspot_dwell_progress_ > 0.0f) keep_ticking = true;
        }
    }

    if (mode_ == GalleryMode::Filmstrip && expand_hover_enter_ms_ != 0u &&
        !cfg_.expand_on_click_only && cfg_.trigger_mode != 3 && !body_dragging_h_ && !resizing_filmstrip_) {
        const uint64_t dwell_ms = static_cast<uint64_t>(std::max(0.05f, cfg_.dwell_time_sec) * 1000.0f);
        if (now_ms >= expand_hover_enter_ms_ + dwell_ms) {
            expand_hover_enter_ms_ = 0u;
            Open(GalleryMode::FullGrid, selected_index_, now_ms);
        } else {
            keep_ticking = true;
        }
    }

    if (mode_ == GalleryMode::Filmstrip && !pinned_ && filmstrip_leave_ms_ != 0u) {
        const uint64_t delay_ms = static_cast<uint64_t>(std::max(0.05f, cfg_.exit_delay_sec) * 1000.0f);
        if (now_ms >= filmstrip_leave_ms_ + delay_ms) {
            Close(false);
        } else {
            keep_ticking = true;
        }
    }
    return keep_ticking;
}

void GalleryView::EmitThumbQuadAspectFill(qv::rhi::ISdfUiBatcher& batcher,
                                          const GalleryThumbInfo& th,
                                          const Rect& dst_rect,
                                          const Rect& clip_rect,
                                          float radius_px,
                                          float opacity) noexcept {
    if (th.tex_handle == qv::rhi::kInvalidTexture || dst_rect.Empty()) return;
    qv::rhi::UiTexturedQuad q{};
    q.texture_handle = th.tex_handle;
    dst_rect.ToArray(q.dst_rect);
    clip_rect.ToArray(q.clip_rect);
    q.corner_radius_px = radius_px;
    q.opacity = opacity;
    if (th.tex_w > 0u && th.tex_h > 0u) {
        const float src_ar = static_cast<float>(th.tex_w) / static_cast<float>(th.tex_h);
        const float dst_ar = dst_rect.w / dst_rect.h;
        if (src_ar > dst_ar) {
            const float u0 = (1.0f - dst_ar / src_ar) * 0.5f;
            q.uv_rect[0] = u0; q.uv_rect[1] = 0.0f; q.uv_rect[2] = 1.0f - u0; q.uv_rect[3] = 1.0f;
        } else if (dst_ar > src_ar) {
            const float v0 = (1.0f - src_ar / dst_ar) * 0.5f;
            q.uv_rect[0] = 0.0f; q.uv_rect[1] = v0; q.uv_rect[2] = 1.0f; q.uv_rect[3] = 1.0f - v0;
        }
    }
    batcher.PushTexturedQuad(q);
}

void GalleryView::EmitFilmstrip(qv::rhi::ISdfUiBatcher& batcher, const UiTokens& tokens,
                                float vp_w, float vp_h, const GalleryDataSource& src) noexcept {
    const float s = (tokens.dpi_scale > 0.25f) ? tokens.dpi_scale : 1.0f;
    const FilmMetrics fm = ComputeFilmMetrics(vp_w, vp_h, s, src);
    const size_t count = src.items.size();
    const float stride = fm.cell_px + fm.gap_px;
    const float local_m = fm.side_margin_px - fm.strip_rect.x;
    const float total_w = (count > 0u) ? (local_m * 2.0f + static_cast<float>(count) * stride - fm.gap_px) : 0.0f;
    film_max_scroll_x_ = std::max(0.0f, total_w - fm.strip_rect.w);
    film_scroll_x_ = std::clamp(film_scroll_x_, 0.0f, film_max_scroll_x_);

    last_pin_rect_ = fm.pin_rect;
    widgets::DrawSurface(batcher, tokens, SurfaceVariant::AmbientCloud, fm.strip_rect, fm.island_r, BackdropOpacityScale());

    if (count == 0u) EmitEmptyState(batcher, tokens, fm.strip_rect);
    if (count > 0u) {
        const size_t first_idx = (film_scroll_x_ > local_m)
                                     ? static_cast<size_t>((film_scroll_x_ - local_m) / stride)
                                     : 0u;
        const size_t last_idx = std::min(count - 1u, static_cast<size_t>((film_scroll_x_ + fm.strip_rect.w) / stride) + 1u);
        const size_t center_idx = (selected_index_ >= 0 && static_cast<size_t>(selected_index_) < count)
                                      ? static_cast<size_t>(selected_index_)
                                      : ((first_idx + last_idx) / 2u);
        if (src.notify_visible_range) {
            src.notify_visible_range(src.user_ctx, first_idx, last_idx, center_idx, kThumbTierSmall);
        }

        const float cell_r = DpToPx(6.0f, s);
        const float border_w = (s >= 1.5f) ? 3.0f : 2.0f;
        const float border_off = border_w * 0.5f;
        auto draw_card = [&](size_t i) {
            const float cx = fm.side_margin_px + static_cast<float>(i) * stride - film_scroll_x_;
            const bool is_sel = (static_cast<int32_t>(i) == selected_index_);
            const bool is_hov = (static_cast<int32_t>(i) == hovered_index_);
            float exp_px = 0.0f;
            if (is_hov) exp_px = std::min(fm.cell_px * 0.04f, fm.gap_px * 0.40f);
            else if (is_sel) exp_px = std::min(fm.cell_px * 0.015f, fm.gap_px * 0.15f);
            const Rect cell{std::floor(cx - exp_px + 0.5f), std::floor(fm.cell_y_px - exp_px + 0.5f),
                            std::floor(fm.cell_px + exp_px * 2.0f + 0.5f),
                            std::floor(fm.cell_px + exp_px * 2.0f + 0.5f)};
            if (cell.Right() < fm.thumbs_clip.x || cell.x > fm.thumbs_clip.Right()) return;
            GalleryThumbInfo th{};
            if (src.lookup_thumb && !src.items[i].is_cloud_placeholder) {
                th = src.lookup_thumb(src.user_ctx, i, kThumbTierSmall);
            }
            if (th.tex_handle != qv::rhi::kInvalidTexture) {
                EmitThumbQuadAspectFill(batcher, th, cell, fm.thumbs_clip, cell_r, 1.0f);
            } else {
                widgets::DrawSurface(batcher, tokens, SurfaceVariant::SubCard, cell, cell_r, 1.0f);
                if (src.items[i].is_cloud_placeholder) {
                    const float caption_px = tokens.font_caption_dip * s;
                    batcher.PushTextRun(LocalizedCloudBadge(tokens.resolved_language),
                                        cell.x + DpToPx(6.0f, s), cell.CenterY() - caption_px * 0.5f,
                                        cell.w - DpToPx(12.0f, s), caption_px,
                                        tokens.fg_muted, tokens.locale_bcp47, false);
                }
            }
            if (is_sel || is_hov) {
                qv::rhi::SdfPrimitive br{};
                const Rect br_r = is_sel ? Rect{cell.x - border_off, cell.y - border_off,
                                                cell.w + border_off * 2.0f, cell.h + border_off * 2.0f}
                                         : cell;
                br_r.ToArray(br.rect);
                fm.thumbs_clip.ToBoundsArray(br.clip_rect);
                br.corner_radius = is_sel ? (cell_r + border_off) : cell_r;
                br.squircle_n = 2.0f;
                br.border_rgba8 = is_sel ? tokens.accent : tokens.border_strong;
                br.border_width = is_sel ? border_w : std::max(1.0f, DpToPx(1.0f, s));
                batcher.PushPrimitive(br);
            }
        };
        // 3 Z-order passes: normal -> selected -> hovered so focus/hover rings never clip behind neighbors.
        for (int pass = 0; pass < 3; ++pass) {
            for (size_t i = first_idx; i <= last_idx; ++i) {
                const bool is_hov = (static_cast<int32_t>(i) == hovered_index_);
                const bool is_sel = (static_cast<int32_t>(i) == selected_index_);
                const int p = is_hov ? 2 : (is_sel ? 1 : 0);
                if (p == pass) draw_card(i);
            }
        }
    }

    if (film_scroll_x_ > 1.0f) {
        widgets::ButtonOpts lo{widgets::ButtonVariant::IconGhost};
        lo.icon_id = "nav.prev"; lo.icon_size_dp = 14.0f; lo.hovered = arrow_left_hovered_;
        widgets::DrawButton(batcher, tokens, fm.left_arrow_rect, lo);
    }
    if (film_scroll_x_ < film_max_scroll_x_ - 1.0f) {
        widgets::ButtonOpts ro{widgets::ButtonVariant::IconGhost};
        ro.icon_id = "nav.next"; ro.icon_size_dp = 14.0f; ro.hovered = arrow_right_hovered_;
        widgets::DrawButton(batcher, tokens, fm.right_arrow_rect, ro);
    }

    widgets::ButtonOpts pin_opt{widgets::ButtonVariant::IconGhost};
    pin_opt.icon_id = pinned_ ? "view.unpin" : "view.pin";
    pin_opt.icon_size_dp = 13.0f; pin_opt.hovered = pin_hovered_; pin_opt.active = pinned_;
    widgets::DrawButton(batcher, tokens, fm.pin_rect, pin_opt);

    const float h_cx = fm.handle_rect.CenterX();
    const float pill_w = DpToPx(32.0f, s);
    const float pill_h = std::max(1.5f, DpToPx(1.8f, s));
    const float pill_y = fm.strip_rect.Bottom() + DpToPx(4.5f, s);
    const float sh_off = std::max(1.0f, std::round(DpToPx(1.0f, s)));
    const uint32_t sh_col = tokens.is_dark ? 0x99000000u : 0xB8FFFFFFu;
    const uint32_t fg_col = (handle_hovered_ || border_resize_hovered_ || resizing_filmstrip_)
                                ? tokens.accent
                                : (tokens.is_dark ? 0xD9FFFFFFu : 0xCC1E1E1Eu);

    qv::rhi::SdfPrimitive hp{};
    Rect{h_cx - pill_w * 0.5f, pill_y + sh_off, pill_w, pill_h}.ToArray(hp.rect);
    hp.corner_radius = pill_h * 0.5f; hp.fill_rgba8 = sh_col;
    batcher.PushPrimitive(hp);
    Rect{h_cx - pill_w * 0.5f, pill_y, pill_w, pill_h}.ToArray(hp.rect);
    hp.fill_rgba8 = fg_col;
    batcher.PushPrimitive(hp);

    const float chev_sz = DpToPx(10.0f, s);
    const float chev_x = std::floor(h_cx - chev_sz * 0.5f + 0.5f);
    const float chev_y = pill_y + pill_h + DpToPx(1.0f, s);
    (void)batcher.PushVectorIcon("ui.chevron_down", chev_x, chev_y + sh_off, chev_sz, sh_col);
    (void)batcher.PushVectorIcon("ui.chevron_down", chev_x, chev_y, chev_sz, fg_col);
}

GalleryAction GalleryView::OnWheel(float x_px, float y_px, float delta_y, uint64_t now_ms,
                                   float vp_w, float vp_h, float dpi,
                                   const GalleryDataSource& src, uint8_t mods) noexcept {
    GalleryAction act{};
    if (mode_ == GalleryMode::Hidden) return act;
    const float s = (dpi > 0.25f) ? dpi : 1.0f;

    if (mode_ == GalleryMode::Filmstrip) {
        const FilmMetrics fm = ComputeFilmMetrics(vp_w, vp_h, s, src);
        if (!fm.strip_rect.Contains(x_px, y_px)) return act;
        const float step = (fm.cell_px + fm.gap_px) * 1.5f;
        film_scroll_x_ = std::clamp(film_scroll_x_ - delta_y * step, 0.0f, film_max_scroll_x_);
        film_velocity_x_ = 0.0f;
        last_user_scroll_ms_ = now_ms;
        recenter_pending_ = true;
        act.consumed = true;
        act.needs_redraw = true;
        return act;
    }

    if ((mods & qv::core::MOD_CTRL) != 0u) {
        auto_cols_ = false;
        const float delta = (delta_y >= 0.0f) ? 15.0f : -15.0f;
        SetPreferredThumbSizePx(std::clamp(preferred_thumb_px_ + delta, kThumbMinPx, kThumbMaxPx), now_ms);
        act.consumed = true;
        act.needs_redraw = true;
        return act;
    }

    const GridMetrics gm = ComputeGridMetrics(vp_w, vp_h, s, src.items.size());
    grid_max_scroll_y_ = std::max(0.0f, gm.content_h - gm.grid_rect.h);
    grid_scroll_y_ = std::clamp(grid_scroll_y_ - delta_y * DpToPx(96.0f, s), 0.0f, grid_max_scroll_y_);
    act.consumed = true;
    act.needs_redraw = true;
    return act;
}

GalleryAction GalleryView::OnKeyDown(uint32_t vk_code, uint64_t now_ms,
                                     float vp_w, float vp_h, float dpi,
                                     const GalleryDataSource& src) noexcept {
    static constexpr uint32_t kVkReturn = 0x0Du;
    static constexpr uint32_t kVkEscape = 0x1Bu;
    static constexpr uint32_t kVkLeft   = 0x25u;
    static constexpr uint32_t kVkUp     = 0x26u;
    static constexpr uint32_t kVkRight  = 0x27u;
    static constexpr uint32_t kVkDown   = 0x28u;

    GalleryAction act{};
    if (mode_ == GalleryMode::Hidden) return act;
    const size_t count = src.items.size();

    if (vk_code == kVkEscape) {
        if (mode_ == GalleryMode::Filmstrip && pinned_) {
            return act; // Keep pinned Filmstrip docked (Esc unconsumed).
        }
        if (mode_ == GalleryMode::FullGrid && pinned_) {
            Open(GalleryMode::Filmstrip, selected_index_, now_ms);
        } else {
            Close(true);
            act.closed_overlay = true;
        }
        act.consumed = true;
        act.needs_redraw = true;
        return act;
    }

    if (mode_ == GalleryMode::Filmstrip) {
        if (pinned_ && (vk_code == kVkLeft || vk_code == kVkRight)) {
            return act; // Yield Left/Right to main canvas navigation when pinned.
        }
        if (!pinned_ && count > 0u) {
            const FilmMetrics fm = ComputeFilmMetrics(vp_w, vp_h, dpi, src);
            int32_t cur = std::clamp<int32_t>(selected_index_, 0, static_cast<int32_t>(count) - 1);
            if (vk_code == kVkLeft) {
                selected_index_ = std::max<int32_t>(0, cur - 1);
                EnsureSelectionVisibleFilmstrip(fm, count);
                act.consumed = true; act.needs_redraw = true;
            } else if (vk_code == kVkRight) {
                selected_index_ = std::min<int32_t>(static_cast<int32_t>(count) - 1, cur + 1);
                EnsureSelectionVisibleFilmstrip(fm, count);
                act.consumed = true; act.needs_redraw = true;
            } else if (vk_code == kVkReturn) {
                act.open_index = cur;
                if (!cfg_.keep_visible_on_thumb_click) {
                    Close(false);
                    act.closed_overlay = true;
                }
                act.consumed = true; act.needs_redraw = true;
            }
        }
        return act;
    }

    if (count == 0u) return act;
    const GridMetrics gm = ComputeGridMetrics(vp_w, vp_h, dpi, count);
    int32_t cur = std::clamp<int32_t>(selected_index_, 0, static_cast<int32_t>(count) - 1);
    if (vk_code == kVkLeft)       cur = std::max<int32_t>(0, cur - 1);
    else if (vk_code == kVkRight) cur = std::min<int32_t>(static_cast<int32_t>(count) - 1, cur + 1);
    else if (vk_code == kVkUp)    cur = std::max<int32_t>(0, cur - gm.cols);
    else if (vk_code == kVkDown)  cur = std::min<int32_t>(static_cast<int32_t>(count) - 1, cur + gm.cols);
    else if (vk_code == kVkReturn) {
        act.open_index = cur;
        if (pinned_) Open(GalleryMode::Filmstrip, cur, now_ms);
        else { Close(true); act.closed_overlay = true; }
        act.consumed = true; act.needs_redraw = true;
        return act;
    } else {
        return act;
    }

    selected_index_ = cur;
    EnsureSelectionVisibleGrid(gm, count);
    act.consumed = true;
    act.needs_redraw = true;
    return act;
}

void GalleryView::OnPointerLeave(uint64_t now_ms) noexcept {
    CancelDrag();
    suppress_hover_until_leave_ = false;
    hovering_hotspot_ = false;
    hotspot_icon_hovered_ = false;
    hotspot_enter_ms_ = 0u;
    hotspot_dwell_progress_ = 0.0f;
    expand_hover_enter_ms_ = 0u;
    pin_hovered_ = false;
    arrow_left_hovered_ = false;
    arrow_right_hovered_ = false;
    handle_hovered_ = false;
    border_resize_hovered_ = false;
    seg_hovered_ = -1;
    auto_hovered_ = false;
    slider_hovered_ = false;
    close_hovered_ = false;
    scrollbar_hovered_ = false;
    hovered_index_ = -1;
    preview_btn_hovered_ = false;
    last_hovered_item_rect_ = Rect{};
    if (mode_ == GalleryMode::Filmstrip && !pinned_ && filmstrip_leave_ms_ == 0u) {
        filmstrip_leave_ms_ = now_ms;
    }
}

} // namespace qv::ui
