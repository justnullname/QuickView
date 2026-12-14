#pragma once
#include "qv_rhi/sdf_ui.h"
#include <cstdint>
#include <string_view>

namespace qv::ui {

struct DebugHudSnapshot {
    // Line 1: FPS | GPU: Canvas / Blur / UI | Adapter
    float            fps = 0.0f;
    float            gpu_canvas_ms = 0.0f;
    float            gpu_blur_ms = 0.0f;
    float            gpu_ui_ms = 0.0f;
    std::string_view adapter_name = "GPU";

    // Line 2: Codec / Tier | LOD & Tiles: ready/vis | WebView2
    std::string_view codec_name = "N/A";
    uint8_t          titan_tier = 0;
    uint8_t          titan_lod = 0;
    uint32_t         tiles_ready = 0;
    uint32_t         tiles_visible = 0;
    std::string_view titan_state{};
    bool             webview2_active = false;

    // Line 3: SwapChain (FP16/BGRA8) | Peak nits & ToneMap | 3D LUT
    bool             swapchain_fp16 = false;
    float            peak_nits = 80.0f;
    std::string_view tonemap_mode = "None";
    bool             lut3d_active = false;

    // Line 4: Fast Q / Heavy Busy / Drop / Cncl | RAM: Frame/Tile/Scratch | VRAM
    uint32_t         fast_q = 0;
    uint32_t         heavy_busy = 0;
    uint64_t         dropped_jobs = 0;
    uint64_t         cancelled_jobs = 0;
    float            ram_frame_mb = 0.0f;
    float            ram_tile_mb = 0.0f;
    float            ram_scratch_mb = 0.0f;
    float            vram_mb = 0.0f;
};

// Minimal 4-line pure translucent black F12 diagnostic HUD (zero blur/refraction).
// Includes a clickable top-right [Grid: OFF/ON] button to toggle Titan tile borders.
class DebugHud {
public:
    void SetVisible(bool visible) noexcept { visible_ = visible; }
    bool IsVisible() const noexcept { return visible_; }
    void ToggleVisible() noexcept { visible_ = !visible_; }

    void SetTileGridEnabled(bool enabled) noexcept { tile_grid_enabled_ = enabled; }
    bool IsTileGridEnabled() const noexcept { return tile_grid_enabled_; }
    void ToggleTileGrid() noexcept { tile_grid_enabled_ = !tile_grid_enabled_; }

    void SetGridButtonHovered(bool hovered) noexcept { grid_btn_hovered_ = hovered; }
    bool HitTestGridButton(float x_px, float y_px) const noexcept;
    bool HitTestCard(float x_px, float y_px) const noexcept;

    // Emits SDF card + button + 4 monospace lines into batcher.
    // Strictly 0 primitives / 0.00 ms when hidden.
    void Emit(qv::rhi::ISdfUiBatcher& batcher,
              float viewport_w_px,
              float viewport_h_px,
              float dpi_scale,
              const DebugHudSnapshot& snap) noexcept;

private:
    bool  visible_ = false;
    bool  tile_grid_enabled_ = false;
    bool  grid_btn_hovered_ = false;
    float card_rect_[4] = {};
    float grid_btn_rect_[4] = {};
};

} // namespace qv::ui
