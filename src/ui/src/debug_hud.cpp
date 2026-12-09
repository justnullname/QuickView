#include "qv_ui/debug_hud.h"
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

    const float s = std::clamp(dpi_scale, 0.75f, 3.0f);
    const float margin = 12.0f * s;
    const float pad_x = 12.0f * s;
    const float pad_y = 9.0f * s;
    const float font_px = 12.0f * s;
    const float line_h = 17.0f * s;

    const float card_w = std::min(viewport_w_px - margin * 2.0f, 640.0f * s);
    const float card_h = pad_y * 2.0f + line_h * 4.0f + 4.0f * s;
    if (card_w < 120.0f || card_h < 40.0f) return;

    card_rect_[0] = margin;
    card_rect_[1] = margin;
    card_rect_[2] = card_w;
    card_rect_[3] = card_h;

    // Pure translucent dark card: strictly glass_strength = 0.0f (zero blur/refraction).
    qv::rhi::SdfPrimitive card{};
    card.rect[0] = card_rect_[0];
    card.rect[1] = card_rect_[1];
    card.rect[2] = card_rect_[2];
    card.rect[3] = card_rect_[3];
    card.corner_radius = 8.0f * s;
    card.squircle_n = 4.0f;
    card.fill_rgba8 = 0xCC101216u;
    card.border_rgba8 = 0x38FFFFFFu;
    card.border_width = std::max(1.0f, 1.0f * s);
    card.glass_strength = 0.0f;
    batcher.PushPrimitive(card);

    // Top-right clickable [Grid: OFF/ON] button (no keyboard shortcut)
    const float btn_w = 88.0f * s;
    const float btn_h = 20.0f * s;
    grid_btn_rect_[0] = card_rect_[0] + card_rect_[2] - pad_x - btn_w;
    grid_btn_rect_[1] = card_rect_[1] + pad_y - 2.0f * s;
    grid_btn_rect_[2] = btn_w;
    grid_btn_rect_[3] = btn_h;

    qv::rhi::SdfPrimitive btn{};
    btn.rect[0] = grid_btn_rect_[0];
    btn.rect[1] = grid_btn_rect_[1];
    btn.rect[2] = grid_btn_rect_[2];
    btn.rect[3] = grid_btn_rect_[3];
    btn.corner_radius = 4.0f * s;
    btn.squircle_n = 4.0f;
    if (tile_grid_enabled_) {
        btn.fill_rgba8 = grid_btn_hovered_ ? 0xE62E7D32u : 0xCC256428u;
        btn.border_rgba8 = 0x9966BB6Au;
    } else {
        btn.fill_rgba8 = grid_btn_hovered_ ? 0xCC303540u : 0xB022262Eu;
        btn.border_rgba8 = 0x44FFFFFFu;
    }
    btn.border_width = 1.0f;
    btn.glass_strength = 0.0f;
    batcher.PushPrimitive(btn);

    const char* btn_label = tile_grid_enabled_ ? "Grid: ON" : "Grid: OFF";
    batcher.PushTextRun(btn_label,
                        grid_btn_rect_[0] + 10.0f * s,
                        grid_btn_rect_[1] + 2.0f * s,
                        btn_w - 8.0f * s,
                        11.0f * s,
                        tile_grid_enabled_ ? 0xFFE8F5E9u : 0xFFD8DEE9u,
                        "mono", true);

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

    const float text_x = card_rect_[0] + pad_x;
    const float text_y0 = card_rect_[1] + pad_y;
    const float max_w_line1 = std::max(64.0f, (grid_btn_rect_[0] - text_x) - 8.0f * s);
    const float max_w_full = std::max(64.0f, card_w - pad_x * 2.0f);

    batcher.PushTextRun(line1, text_x, text_y0 + line_h * 0.0f, max_w_line1, font_px, 0xFFF2F5F9u, "mono", false);
    batcher.PushTextRun(line2, text_x, text_y0 + line_h * 1.0f, max_w_full,  font_px, 0xFFD0D7E2u, "mono", false);
    batcher.PushTextRun(line3, text_x, text_y0 + line_h * 2.0f, max_w_full,  font_px, 0xFFD0D7E2u, "mono", false);
    batcher.PushTextRun(line4, text_x, text_y0 + line_h * 3.0f, max_w_full,  font_px, 0xFFB5C0D0u, "mono", false);
}

} // namespace qv::ui
