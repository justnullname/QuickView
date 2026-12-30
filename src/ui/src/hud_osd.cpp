#include "qv_ui/hud_osd.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cmath>

namespace qv::ui {

namespace {

bool ContainsStarAccent(std::string_view utf8) noexcept {
    // UTF-8 encoding of U+2605 BLACK STAR (★) is 0xE2 0x98 0x85
    return utf8.find("\xE2\x98\x85") != std::string_view::npos;
}

} // namespace

void HudOsd::SetEnabled(bool enabled) noexcept {
    enabled_ = enabled;
    if (!enabled_) {
        ClearAll();
    }
}

void HudOsd::ShowTransient(std::string_view text_utf8,
                           uint64_t now_ms,
                           uint64_t duration_ms,
                           float progress_01,
                           bool critical) {
    if ((!enabled_ && !critical) || text_utf8.empty()) return;
    transient_text_.assign(text_utf8);
    transient_progress_ = progress_01;
    transient_expire_ms_ = now_ms + std::max<uint64_t>(duration_ms, 100u);
    transient_active_ = true;
    transient_critical_ = critical;
    opacity_ = 1.0f;
}

void HudOsd::SetPersistentTask(std::string_view text_utf8, float progress_01) {
    if (!enabled_ || text_utf8.empty()) return;
    persistent_text_.assign(text_utf8);
    persistent_progress_ = progress_01;
    persistent_active_ = true;
    if (!transient_active_) {
        opacity_ = 1.0f;
    }
}

void HudOsd::ClearPersistentTask() noexcept {
    persistent_active_ = false;
    persistent_text_.clear();
    persistent_progress_ = -1.0f;
    if (!transient_active_) opacity_ = 0.0f;
}

void HudOsd::ClearAll() noexcept {
    transient_active_ = false;
    transient_critical_ = false;
    transient_text_.clear();
    transient_progress_ = -1.0f;
    persistent_active_ = false;
    persistent_text_.clear();
    persistent_progress_ = -1.0f;
    opacity_ = 0.0f;
}

bool HudOsd::Update(uint64_t now_ms) noexcept {
    if (!enabled_ && !transient_critical_) {
        opacity_ = 0.0f;
        return false;
    }
    if (transient_active_) {
        if (now_ms >= transient_expire_ms_) {
            transient_active_ = false;
            transient_critical_ = false;
            transient_text_.clear();
            transient_progress_ = -1.0f;
            opacity_ = (enabled_ && persistent_active_) ? 1.0f : 0.0f;
        } else {
            const uint64_t rem = transient_expire_ms_ - now_ms;
            if ((!enabled_ || !persistent_active_) && rem < 180u) {
                opacity_ = static_cast<float>(rem) / 180.0f;
            } else {
                opacity_ = 1.0f;
            }
            return true;
        }
    }
    if (enabled_ && persistent_active_) {
        opacity_ = 1.0f;
        return true;
    }
    opacity_ = 0.0f;
    return false;
}

bool HudOsd::HasActiveContent() const noexcept {
    return transient_active_ || persistent_active_;
}

std::string_view HudOsd::ActiveText() const noexcept {
    if (transient_active_) return transient_text_;
    if (persistent_active_) return persistent_text_;
    return {};
}

float HudOsd::ActiveProgress() const noexcept {
    if (transient_active_) return transient_progress_;
    if (persistent_active_) return persistent_progress_;
    return -1.0f;
}

void HudOsd::Emit(qv::rhi::ISdfUiBatcher& batcher,
                  const UiTokens& tokens,
                  float viewport_w_px,
                  float viewport_h_px,
                  bool toolbar_visible) noexcept {
    last_pill_rect_ = Rect{};
    if (!IsVisible() || viewport_w_px <= 1.0f || viewport_h_px <= 1.0f) return;

    const std::string_view text = ActiveText();
    if (text.empty()) return;

    const float s = tokens.dpi_scale;
    const float font_dip = tokens.font_subtitle_dip;
    const float font_px = font_dip * s;
    const float pad_y = DpToPx(10.0f, s); // v6 blueprint: 10dp vertical padding
    const float progress = ActiveProgress();
    const bool has_progress = (progress >= 0.0f);
    const float clamped_p = has_progress ? std::clamp(progress, 0.0f, 1.0f) : 0.0f;

    const float pill_h = DpToPx(font_dip * 1.35f, s) + pad_y * 2.0f;
    const float pad_x = std::max(DpToPx(24.0f, s), pill_h * 0.55f); // v6 blueprint
    const float text_w = batcher.MeasureTextWidthPx(text, font_px, tokens.locale_bcp47, true);
    const float max_w = std::max(DpToPx(120.0f, s), viewport_w_px - DpToPx(48.0f, s));
    const float pill_w = std::clamp(std::ceil(text_w) + pad_x * 2.0f, DpToPx(84.0f, s), max_w);

    float x = std::floor((viewport_w_px - pill_w) * 0.5f + 0.5f);
    float y = 0.0f;
    switch (anchor_) {
        case OsdAnchor::Top:
            y = DpToPx(24.0f, s);
            break;
        case OsdAnchor::TopRight:
            x = std::max(DpToPx(12.0f, s), viewport_w_px - pill_w - DpToPx(20.0f, s));
            y = DpToPx(44.0f, s);
            break;
        case OsdAnchor::Bottom:
        default: {
            // Avoid overlapping bottom floating toolbar when visible.
            const float bottom_pad = toolbar_visible ? DpToPx(96.0f, s) : DpToPx(32.0f, s);
            y = std::max(DpToPx(16.0f, s), viewport_h_px - bottom_pad - pill_h);
            break;
        }
    }

    const Rect pill{x, y, pill_w, pill_h};
    last_pill_rect_ = pill;
    widgets::DrawSurface(batcher, tokens, SurfaceVariant::ClearCapsule, pill, pill.h * 0.5f, opacity_);

    // Pure liquid-glass "glass vial" fill inset 2px inside the outer crystal bevel (smooth feathered front).
    if (has_progress && clamped_p > 0.005f) {
        const Rect inner{pill.x + 2.0f, pill.y + 2.0f,
                         std::max(0.0f, pill.w - 4.0f), std::max(0.0f, pill.h - 4.0f)};
        if (!inner.Empty()) {
            const float r = inner.h * 0.5f;
            qv::rhi::SdfPrimitive fill_p{};
            inner.ToArray(fill_p.rect);
            fill_p.corner_radius = r;
            fill_p.squircle_n = 4.0f;
            fill_p.fill_rgba8 = ScaleColorAlpha(tokens.accent_fill_strong, opacity_ * tokens.surface_opacity_scale);
            fill_p.glass_strength = 0.0f;
            fill_p.border_width = 0.0f;
            fill_p.shadow_alpha = 0.0f;
            if (clamped_p < 0.995f) {
                const float fill_w = inner.w * clamped_p;
                const Rect clip{inner.x, inner.y, fill_w, inner.h};
                clip.ToBoundsArray(fill_p.clip_rect);
                fill_p.ripple_radius_px = std::min(DpToPx(10.0f, s), fill_w * 0.35f);
            }
            batcher.PushPrimitive(fill_p);
        }
    }

    // Light theme inverts white text to dark charcoal via tokens.fg_normal; "★" tints with WinUI 3 accent_text_primary.
    uint32_t text_color = tokens.fg_normal;
    if (ContainsStarAccent(text)) {
        text_color = tokens.accent_text_primary;
    } else if (text.find("RAM Guard") != std::string_view::npos) {
        text_color = tokens.warning;
    }

    const float text_x = std::max(pill.x + pad_x, pill.CenterX() - text_w * 0.5f);
    const float text_y = pill.y + std::floor((pill.h - font_px * 1.25f) * 0.5f + 0.5f);
    float pill_arr[4]{};
    pill.ToArray(pill_arr);
    batcher.SetAdaptiveGlyphLuma(tokens.glass_enabled, pill_arr);
    batcher.PushTextRun(text, text_x, text_y, std::max(8.0f, pill.w - pad_x * 2.0f),
                        font_px, ScaleColorAlpha(text_color, opacity_), tokens.locale_bcp47, true);
    batcher.SetAdaptiveGlyphLuma(false);
}

} // namespace qv::ui
