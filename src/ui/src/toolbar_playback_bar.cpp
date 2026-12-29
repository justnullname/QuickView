#include "qv_ui/toolbar_view.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace qv::ui {

void ToolbarView::ComputePlaybackBarLayout(float viewport_w_px,
                                           float dpi_scale,
                                           const ToolbarRuntimeState& state,
                                           const Rect& capsule_rect,
                                           Rect& out_scrub_rect,
                                           Rect& out_frame_pill_rect,
                                           Rect& out_speed_capsule_rect) const noexcept {
    out_scrub_rect = Rect{};
    out_frame_pill_rect = Rect{};
    out_speed_capsule_rect = Rect{};

    const bool has_anim = (state.mode == ToolbarMode::Animated);
    const bool has_doc_scrub = (state.mode == ToolbarMode::Standard && state.doc_page_count > 1u);
    if ((!has_anim && !has_doc_scrub) || capsule_rect.Empty()) return;

    const float s = std::clamp(dpi_scale, 0.75f, 4.0f);

    // v6 blueprint: progress bar sits flush on top edge of capsule (inset 20dp left/right),
    // with frame/page counter pill (20dp tall) centered 6dp above the bar.
    const uint32_t total_steps = has_anim ? state.anim_frame_count : state.doc_page_count;
    if (total_steps > 1u) {
        const float inset_x = std::min(DpToPx(20.0f, s), capsule_rect.w * 0.18f);
        const float scrub_w = std::max(DpToPx(48.0f, s), capsule_rect.w - inset_x * 2.0f);
        const float scrub_hit_h = DpToPx(12.0f, s);
        const float bar_center_y = std::max(DpToPx(6.0f, s), capsule_rect.y - DpToPx(1.0f, s));
        out_scrub_rect = Rect{
            capsule_rect.x + inset_x,
            bar_center_y - scrub_hit_h * 0.5f,
            scrub_w,
            scrub_hit_h
        };

        const float frame_pill_w = DpToPx(68.0f, s);
        const float frame_pill_h = DpToPx(20.0f, s);
        const float pill_y = std::max(DpToPx(4.0f, s), bar_center_y - frame_pill_h - DpToPx(6.0f, s));
        out_frame_pill_rect = Rect{
            std::floor(capsule_rect.CenterX() - frame_pill_w * 0.5f + 0.5f),
            std::floor(pill_y + 0.5f),
            frame_pill_w,
            frame_pill_h
        };
    }

    if (has_anim && speed_popup_open_) {
        const float sp_item_w = DpToPx(42.0f, s);
        const float sp_w = sp_item_w * 6.0f + DpToPx(12.0f, s);
        const float sp_h = capsule_rect.h;
        const float sp_gap = DpToPx(10.0f, s);
        if (capsule_rect.Right() + sp_gap + sp_w <= viewport_w_px - DpToPx(8.0f, s)) {
            out_speed_capsule_rect = Rect{capsule_rect.Right() + sp_gap, capsule_rect.y, sp_w, sp_h};
        } else {
            const float sp_x = std::clamp(
                capsule_rect.CenterX() - sp_w * 0.5f,
                DpToPx(8.0f, s),
                std::max(DpToPx(8.0f, s), viewport_w_px - sp_w - DpToPx(8.0f, s)));
            const float top_anchor = !out_scrub_rect.Empty() ? out_scrub_rect.y : capsule_rect.y;
            out_speed_capsule_rect = Rect{
                sp_x,
                std::max(DpToPx(8.0f, s), top_anchor - sp_h - DpToPx(8.0f, s)),
                sp_w,
                sp_h
            };
        }
    }
}

void ToolbarView::EmitPlaybackBar(qv::rhi::ISdfUiBatcher& batcher,
                                  const UiTokens& tokens,
                                  const ToolbarRuntimeState& state) noexcept {
    const bool has_anim = (state.mode == ToolbarMode::Animated);
    const bool has_doc_scrub = (state.mode == ToolbarMode::Standard && state.doc_page_count > 1u);
    if (!has_anim && !has_doc_scrub) return;
    const float s = tokens.dpi_scale;

    if (has_anim && speed_popup_open_ && !speed_capsule_rect_.Empty()) {
        const Rect inner = Inset(speed_capsule_rect_, DpToPx(4.0f, s));
        (void)SplitRow(inner, 6u, DpToPx(2.0f, s), std::span<Rect>(speed_item_rects_));
        for (int32_t i = 0; i < 6; ++i) {
            char sp_buf[16]{};
            std::snprintf(sp_buf, sizeof(sp_buf), "%.2gx", static_cast<double>(kSpeedSteps[i]));
            widgets::ButtonOpts b{};
            b.variant = widgets::ButtonVariant::Pill;
            b.label = sp_buf;
            b.active = (std::fabs(state.anim_speed - kSpeedSteps[i]) < 0.05f);
            b.hovered = (hovered_speed_idx_ == i);
            b.opacity = opacity_;
            b.font_size_dip_override = tokens.font_caption_dip;
            widgets::DrawButton(batcher, tokens, speed_item_rects_[i], b);
        }
    }

    const uint32_t cur_step = has_anim ? state.anim_frame_index : state.doc_page_index;
    const uint32_t total_steps = has_anim ? state.anim_frame_count : state.doc_page_count;
    if (!scrub_rect_.Empty() && total_steps > 1u) {
        const float ratio = static_cast<float>(std::min(cur_step, total_steps - 1u)) /
                            static_cast<float>(total_steps - 1u);
        widgets::SliderOpts so{
            widgets::SliderVariant::ScrubBar,
            ratio,
            scrub_hovered_,
            scrub_dragging_,
            has_anim ? !state.anim_playing : false,
            opacity_
        };
        widgets::DrawSlider(batcher, tokens, scrub_rect_, so);

        char fbuf[24]{};
        if (has_anim) {
            std::snprintf(fbuf, sizeof(fbuf), "%u / %u",
                          static_cast<unsigned>(cur_step + 1u),
                          static_cast<unsigned>(total_steps));
        } else {
            std::snprintf(fbuf, sizeof(fbuf), "P%u / %u",
                          static_cast<unsigned>(cur_step + 1u),
                          static_cast<unsigned>(total_steps));
        }
        const float font_px = tokens.font_caption_dip * s;
        const float pad_x = DpToPx(8.0f, s);
        const float measured_w = batcher.MeasureTextWidthPx(fbuf, font_px, "mono", true);
        const float pill_w = std::max(DpToPx(48.0f, s), std::ceil(measured_w) + pad_x * 2.0f);
        const Rect pill{
            std::floor(capsule_rect_.CenterX() - pill_w * 0.5f + 0.5f),
            frame_pill_rect_.y,
            pill_w,
            frame_pill_rect_.h
        };
        frame_pill_rect_ = pill;

        widgets::DrawSurface(batcher, tokens, SurfaceVariant::ClearCapsule, pill,
                             pill.h * 0.5f, opacity_);
        const uint32_t text_col = (has_anim && !state.anim_playing) ? tokens.warning : tokens.fg_normal;
        const float tx = std::max(pill.x + pad_x, pill.CenterX() - measured_w * 0.5f);
        const float ty = pill.y + std::floor((pill.h - font_px * 1.25f) * 0.5f + 0.5f);
        batcher.PushTextRun(fbuf, tx, ty, std::max(8.0f, pill.w - pad_x * 2.0f),
                            font_px, ScaleColorAlpha(text_col, opacity_), "mono", true);
    }
}

bool ToolbarView::StepLiquidDroplet(float dt_sec, float dpi_scale, bool anim_enabled) noexcept {
    bool busy = false;
    const float dt = std::clamp(dt_sec, 0.001f, 0.05f);

    if (ripple_t_ < 1.0f) {
        if (!anim_enabled) {
            ripple_t_ = 1.0f;
        } else {
            ripple_t_ = std::min(1.0f, ripple_t_ + dt / 0.28f);
            if (ripple_t_ < 0.999f) busy = true;
            else ripple_t_ = 1.0f;
        }
    }

    const bool has_hover = (hovered_slot_ >= 0 && static_cast<size_t>(hovered_slot_) < slots_.size());
    const float target_a = has_hover ? 1.0f : 0.0f;
    if (!anim_enabled) {
        lens_alpha_ = target_a;
        if (has_hover) {
            const auto& r = slots_[static_cast<size_t>(hovered_slot_)].rect_px;
            lens_cx_ = r.CenterX();
            lens_w_ = r.w;
            lens_vx_ = 0.0f;
            lens_vw_ = 0.0f;
            lens_initialized_ = true;
        } else {
            lens_initialized_ = false;
        }
        return false;
    }

    if (has_hover) {
        const auto& target_r = slots_[static_cast<size_t>(hovered_slot_)].rect_px;
        if (!lens_initialized_ || lens_alpha_ <= 0.01f) {
            lens_cx_ = target_r.CenterX();
            lens_w_ = target_r.w;
            lens_vx_ = 0.0f;
            lens_vw_ = 0.0f;
            lens_initialized_ = true;
        } else {
            // Critically damped spring (zeta ~ 0.88) for tactile liquid inertia without oscillation.
            constexpr float kStiff = 340.0f;
            constexpr float kDamp = 32.5f;
            const float ax = kStiff * (target_r.CenterX() - lens_cx_) - kDamp * lens_vx_;
            const float aw = kStiff * (target_r.w - lens_w_) - kDamp * lens_vw_;
            lens_vx_ += ax * dt;
            lens_vw_ += aw * dt;
            lens_cx_ += lens_vx_ * dt;
            lens_w_ += lens_vw_ * dt;
        }
        lens_alpha_ = std::min(1.0f, lens_alpha_ + dt * 9.0f);

        const float pos_err = std::fabs(target_r.CenterX() - lens_cx_);
        const float w_err = std::fabs(target_r.w - lens_w_);
        const float eps_px = 0.25f * dpi_scale;
        if (pos_err < eps_px && w_err < eps_px &&
            std::fabs(lens_vx_) < 1.5f && std::fabs(lens_vw_) < 1.5f &&
            lens_alpha_ >= 0.995f) {
            lens_cx_ = target_r.CenterX();
            lens_w_ = target_r.w;
            lens_vx_ = 0.0f;
            lens_vw_ = 0.0f;
            lens_alpha_ = 1.0f;
        } else {
            busy = true;
        }
    } else if (lens_alpha_ > 0.0f) {
        lens_alpha_ = std::max(0.0f, lens_alpha_ - dt * 8.5f);
        lens_vx_ *= std::max(0.0f, 1.0f - 12.0f * dt);
        lens_cx_ += lens_vx_ * dt;
        if (lens_alpha_ <= 0.005f) {
            lens_alpha_ = 0.0f;
            lens_vx_ = 0.0f;
            lens_vw_ = 0.0f;
            lens_initialized_ = false;
        } else {
            busy = true;
        }
    }
    return busy;
}

void ToolbarView::EmitLiquidDroplet(qv::rhi::ISdfUiBatcher& batcher,
                                    const UiTokens& tokens) noexcept {
    if (slots_.empty() || opacity_ <= 0.005f) return;

    const float s = tokens.dpi_scale;
    // Horizontal elliptical pill geometry: 38dp wide x 30dp tall (15dp radius),
    // leaving 5dp top/bottom breathing room inside the 40dp outer toolbar capsule.
    const float drop_h = std::max(DpToPx(24.0f, s), capsule_rect_.h - DpToPx(10.0f, s));
    const float drop_y = capsule_rect_.y + (capsule_rect_.h - drop_h) * 0.5f;
    const float min_drop_w = DpToPx(38.0f, s);

    // 1) Analytic Gaussian-plateau radial accent backlight glow for active/locked toggle buttons
    //    (vivid hue-preserved core + wide silky aura, opposite-polarity high-contrast icon ink on top).
    const float glow_h = std::max(drop_h, capsule_rect_.h - DpToPx(2.0f, s));
    const float glow_y = capsule_rect_.y + (capsule_rect_.h - glow_h) * 0.5f;
    const uint32_t glow_fill = ResolveActiveGlowFill(tokens, opacity_);

    Rect active_rects[16]{};
    size_t active_count = 0u;
    for (const auto& sl : slots_) {
        if (!sl.checked || !sl.enabled) continue;
        const float aw = std::max(min_drop_w, sl.rect_px.w + DpToPx(4.0f, s));
        const float gw = std::max(glow_h, sl.rect_px.w + DpToPx(10.0f, s));
        const Rect gr{sl.rect_px.CenterX() - gw * 0.5f, glow_y, gw, glow_h};
        qv::rhi::SdfPrimitive glow{};
        gr.ToArray(glow.rect);
        glow.corner_radius = 0.0f;
        glow.squircle_n = 2.0f;
        glow.fill_rgba8 = glow_fill;
        glow.border_rgba8 = 0u;
        glow.border_width = 0.0f;
        glow.glass_strength = 0.0f;
        glow.smin_k = -3.0f;        // Analytic radial backlight glow mode
        batcher.PushPrimitive(glow);
        if (active_count < 16u) {
            active_rects[active_count++] = Rect{sl.rect_px.CenterX() - aw * 0.5f, drop_y, aw, drop_h};
        }
    }

    // 2) Pure hover liquid droplet lens (glass mode only; spring inertia + press swell + C3 smin fusion).
    if (!tokens.glass_enabled) return;
    const bool show_hover = (lens_initialized_ && lens_alpha_ > 0.01f);
    if (!show_hover) return;

    const float stretch = std::min(std::fabs(lens_vx_) * 0.010f, DpToPx(8.0f, s));
    const float press_swell = (pressed_slot_ >= 0 && pressed_slot_ == hovered_slot_) ? DpToPx(1.0f, s) : 0.0f;
    const float w = std::max(min_drop_w, lens_w_ + DpToPx(4.0f, s)) + stretch + press_swell * 2.0f;
    const float h = drop_h + press_swell;
    const Rect hover_rect{
        lens_cx_ - w * 0.5f,
        drop_y - press_swell * 0.5f,
        w,
        h
    };

    const Rect* partner = nullptr;
    float smin_k = 0.0f;
    float best_dist = 1e9f;
    for (size_t i = 0; i < active_count; ++i) {
        const float dist = std::fabs(hover_rect.CenterX() - active_rects[i].CenterX());
        const float fuse_reach = (hover_rect.w + active_rects[i].w) * 0.5f + DpToPx(22.0f, s);
        if (dist > DpToPx(2.0f, s) && dist <= fuse_reach && dist < best_dist) {
            best_dist = dist;
            partner = &active_rects[i];
            smin_k = DpToPx(12.0f, s);
        }
    }
    widgets::DrawSurface(batcher, tokens, SurfaceVariant::LiquidDroplet,
                         hover_rect, hover_rect.h * 0.5f, opacity_ * lens_alpha_,
                         partner, partner ? (partner->h * 0.5f) : -1.0f, smin_k);
}

} // namespace qv::ui
