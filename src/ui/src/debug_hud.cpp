#include "qv_ui/debug_hud.h"
#include "qv_ui/ui_layout.h"
#include "qv_ui/ui_tokens.h"
#include "qv_ui/widgets.h"
#include <algorithm>
#include <cstdio>

namespace qv::ui {

namespace {

bool PointInRect(float x, float y, const float r[4]) noexcept {
    return (r[2] > 0.0f && r[3] > 0.0f &&
            x >= r[0] && x <= (r[0] + r[2]) &&
            y >= r[1] && y <= (r[1] + r[3]));
}

const char* TierLabel(uint8_t tier) noexcept {
    switch (tier) {
        case 1: return "T1-Rand";
        case 2: return "T2-Freq";
        case 3: return "T3-Mstr";
        default: return "Direct";
    }
}

} // namespace

bool DebugHud::HitTestGridButton(float x_px, float y_px) const noexcept {
    return visible_ && PointInRect(x_px, y_px, grid_btn_rect_);
}

bool DebugHud::HitTestCard(float x_px, float y_px) const noexcept {
    return visible_ && PointInRect(x_px, y_px, card_rect_);
}

void DebugHud::Emit(qv::rhi::ISdfUiBatcher& batcher,
                    float viewport_w_px,
                    float viewport_h_px,
                    float dpi_scale,
                    const DebugHudSnapshot& snap) noexcept {
    if (!visible_ || viewport_w_px <= 1.0f || viewport_h_px <= 1.0f) {
        return;
    }

    const qv::core::ThemePalette dark_pal{};
    const UiTokens tokens = ResolveUiTokens(dark_pal, dpi_scale, "en-us", false);
    const float s = tokens.dpi_scale;
    const float margin = tokens.space_md;
    const float pad_x = tokens.space_md;
    const float pad_y = DpToPx(9.0f, s);
    const float font_px = 12.0f * s;
    const float line_h = 17.0f * s;

    const float card_w = std::min(viewport_w_px - margin * 2.0f, 640.0f * s);
    const float card_h = pad_y * 2.0f + line_h * 4.0f + 4.0f * s;
    if (card_w < 120.0f || card_h < 40.0f) return;

    const Rect card_r{margin, margin, card_w, card_h};
    card_r.ToArray(card_rect_);

    // Migrated to UiTokens::InvertedUtility (strictly glass_strength = 0.0f, always-dark diagnostic card).
    widgets::DrawSurface(batcher, tokens, SurfaceVariant::InvertedUtility, card_r, DpToPx(8.0f, s), 1.0f);

    // Top-right clickable [Grid: OFF/ON] button via unified widgets::DrawButton.
    const float btn_w = 88.0f * s;
    const float btn_h = 20.0f * s;
    const Rect btn_r{card_r.Right() - pad_x - btn_w, card_r.y + pad_y - 2.0f * s, btn_w, btn_h};
    btn_r.ToArray(grid_btn_rect_);

    widgets::ButtonOpts bopts{};
    bopts.variant = widgets::ButtonVariant::Secondary;
    bopts.label = tile_grid_enabled_ ? "Grid: ON" : "Grid: OFF";
    bopts.hovered = grid_btn_hovered_;
    bopts.active = tile_grid_enabled_;
    bopts.bold_label = true;
    bopts.mono_label = true;
    bopts.font_size_dip_override = 11.0f;
    widgets::DrawButton(batcher, tokens, btn_r, bopts);

    char line1[256]{};
    char line2[256]{};
    char line3[256]{};
    char line4[256]{};

    std::snprintf(
        line1, sizeof(line1),
        "FPS:%5.1f | GPU: C %.2fms / B %.2fms / U %.2fms | %.*s",
        static_cast<double>(snap.fps),
        static_cast<double>(snap.gpu_canvas_ms),
        static_cast<double>(snap.gpu_blur_ms),
        static_cast<double>(snap.gpu_ui_ms),
        static_cast<int>(std::min<size_t>(snap.adapter_name.size(), 28u)),
        snap.adapter_name.data());

    if (!snap.titan_state.empty()) {
        std::snprintf(
            line2, sizeof(line2),
            "Codec: %.*s / %s | LOD:%u Tiles:%u/%u (%.*s) | WV2:%s",
            static_cast<int>(std::min<size_t>(snap.codec_name.size(), 20u)),
            snap.codec_name.data(),
            TierLabel(snap.titan_tier),
            static_cast<unsigned>(snap.titan_lod),
            static_cast<unsigned>(snap.tiles_ready),
            static_cast<unsigned>(snap.tiles_visible),
            static_cast<int>(std::min<size_t>(snap.titan_state.size(), 16u)),
            snap.titan_state.data(),
            snap.webview2_active ? "ON" : "OFF");
    } else {
        std::snprintf(
            line2, sizeof(line2),
            "Codec: %.*s / %s | LOD:%u Tiles:%u/%u | WV2:%s",
            static_cast<int>(std::min<size_t>(snap.codec_name.size(), 20u)),
            snap.codec_name.data(),
            TierLabel(snap.titan_tier),
            static_cast<unsigned>(snap.titan_lod),
            static_cast<unsigned>(snap.tiles_ready),
            static_cast<unsigned>(snap.tiles_visible),
            snap.webview2_active ? "ON" : "OFF");
    }

    std::snprintf(
        line3, sizeof(line3),
        "Swap: %s | Peak:%.0fnits %.*s | 3D LUT:%s",
        snap.swapchain_fp16 ? "FP16 scRGB" : "BGRA8 SDR",
        static_cast<double>(snap.peak_nits),
        static_cast<int>(std::min<size_t>(snap.tonemap_mode.size(), 16u)),
        snap.tonemap_mode.data(),
        snap.lut3d_active ? "ON" : "Bypass");

    std::snprintf(
        line4, sizeof(line4),
        "Q:%u Busy:%u Drop:%llu Cncl:%llu | RAM F:%.0f T:%.0f S:%.0fM | VRAM:%.0fM",
        static_cast<unsigned>(snap.fast_q),
        static_cast<unsigned>(snap.heavy_busy),
        static_cast<unsigned long long>(snap.dropped_jobs),
        static_cast<unsigned long long>(snap.cancelled_jobs),
        static_cast<double>(snap.ram_frame_mb),
        static_cast<double>(snap.ram_tile_mb),
        static_cast<double>(snap.ram_scratch_mb),
        static_cast<double>(snap.vram_mb));

    const float text_x = card_r.x + pad_x;
    const float text_y0 = card_r.y + pad_y;
    const float max_w_line1 = std::max(64.0f, (btn_r.x - text_x) - 8.0f * s);
    const float max_w_full = std::max(64.0f, card_w - pad_x * 2.0f);

    batcher.PushTextRun(line1, text_x, text_y0 + line_h * 0.0f, max_w_line1, font_px, tokens.text_on_inverted_primary, "mono", false);
    batcher.PushTextRun(line2, text_x, text_y0 + line_h * 1.0f, max_w_full,  font_px, tokens.text_on_inverted_secondary, "mono", false);
    batcher.PushTextRun(line3, text_x, text_y0 + line_h * 2.0f, max_w_full,  font_px, tokens.text_on_inverted_secondary, "mono", false);
    batcher.PushTextRun(line4, text_x, text_y0 + line_h * 3.0f, max_w_full,  font_px, tokens.text_on_inverted_tertiary, "mono", false);
}

} // namespace qv::ui
