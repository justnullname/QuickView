#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace qv::rhi {

struct SdfPrimitive {
    float    rect[4] = {};
    float    corner_radius = 0.0f;
    float    squircle_n = 4.0f;
    uint32_t fill_rgba8 = 0;      // 0xAARRGGBB
    uint32_t border_rgba8 = 0;    // 0xAARRGGBB
    float    border_width = 0.0f;
    float    shadow_sigma = 0.0f;
    float    shadow_alpha = 0.0f;
    float    glass_strength = 0.0f;
    float    refraction_px = 0.0f;
    float    dispersion_px = 0.0f;
    float    specular_alpha = 0.0f;
    float    noise_alpha = 0.0f;
    float    blur_mix = 0.26f;        // 0 = sharp crystal refraction, 1 = full frosted blur
    float    edge_width_px = 0.0f;    // 0 = auto (clamped to capsule half-height)
    float    ripple_center[2] = {};   // Optional press ripple center in physical pixels
    float    ripple_radius_px = 0.0f; // Glass: press ripple radius; non-glass + clip_rect.z > clip_rect.x: right-edge liquid feather width
    float    ripple_strength = 0.0f;  // 0 = disabled
    float    clip_rect[4] = {};
    // Optional C3 smooth-min (smin) union with an adjacent partner capsule or droplet.
    // Zero overhead when smin_k <= 0.01f.
    float    partner_rect[4] = {};
    float    partner_corner_radius = 0.0f;
    float    smin_k = 0.0f;
    bool     ambient_dimmer = true;
};

struct GlyphKey {
    uint64_t font_face_hash = 0;
    uint32_t glyph_id = 0;
    uint16_t font_size_px_x4 = 0;
    uint8_t  subpixel_bin = 0;
    bool     is_cleartype = false;
    bool operator==(const GlyphKey& o) const noexcept = default;
};

struct GlyphQuad {
    float    dst_rect[4] = {};
    float    uv_rect[4] = {};
    uint32_t color_rgba8 = 0xFFFFFFFFu; // 0xAARRGGBB
    uint8_t  is_lcd_cleartype = 0;
    uint8_t  _pad[3] = {};
};

struct UiTexturedQuad {
    uint64_t texture_handle = 0;                // qv::rhi::RhiTextureHandle
    float    dst_rect[4] = {};                  // x, y, w, h in physical pixels
    float    uv_rect[4] = {0.0f, 0.0f, 1.0f, 1.0f}; // u0, v0, u1, v1
    float    clip_rect[4] = {};                 // optional scissor clip (w>0 && h>0)
    float    corner_radius_px = 0.0f;           // analytic rounded-rect AA clip
    float    opacity = 1.0f;
    uint32_t ortho_rot_flip = 0u;               // D4 rotation/flip (PackOrthoRotFlipD4)
    // Optional normalized [u0, v0, u1, v1] highlight window in dst_rect space (e.g. Minimap viewport):
    // pixels outside this rect are dimmed by outside_dim_alpha inside the SAME rounded-rect AA clip.
    float    highlight_uv_rect[4] = {};
    float    outside_dim_alpha = 0.0f;
};

struct IconPathDesc {
    std::string_view icon_id{};
    std::string_view svg_path_d{};
    float            viewbox_size = 24.0f;
};

struct GlyphBitmapOut {
    uint32_t       width = 0;
    uint32_t       height = 0;
    uint32_t       stride = 0;
    float          bearing_x = 0.0f;
    float          bearing_y = 0.0f;
    bool           is_cleartype_rgb = false;
    const uint8_t* pixels = nullptr; // Valid until next Rasterize call on same thread
};

struct GlyphAtlasStats {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t entry_count = 0;
    uint32_t shelf_count = 0;
    uint64_t eviction_count = 0;
    uint64_t hit_count = 0;
    uint64_t miss_count = 0;
};

struct GpuFrameTimings {
    float canvas_ms = 0.0f;
    float blur_ms = 0.0f;
    float ui_ms = 0.0f;
    bool  valid = false;
    bool  blur_reused_snapshot = false;
    char  adapter_name[128] = {};
};

// Pure interface owned by qv_rhi and implemented by qv_pal_win32 (dependency-injected)
// so qv_rhi never depends on qv_pal_win32 (strict DAG).
class IGlyphRasterizer {
public:
    using TryHitCachedGlyphFn = bool (*)(void* ctx, uint64_t font_hash, uint32_t glyph_id,
                                         float x_px, float y_px);
    virtual ~IGlyphRasterizer() = default;
    virtual bool RasterizeTextLayout(
        std::string_view utf8_text, float max_w_dip, float max_h_dip,
        float font_size_dip, std::string_view locale_bcp47, bool bold,
        void (*on_glyph)(void* ctx, uint64_t font_hash, uint32_t glyph_id,
                         float x_px, float y_px, const GlyphBitmapOut& bmp),
        void* ctx) = 0;
    virtual bool RasterizeTextLayoutCached(
        std::string_view utf8_text, float max_w_dip, float max_h_dip,
        float font_size_dip, std::string_view locale_bcp47, bool bold,
        TryHitCachedGlyphFn try_hit_cached,
        void (*on_glyph)(void* ctx, uint64_t font_hash, uint32_t glyph_id,
                         float x_px, float y_px, const GlyphBitmapOut& bmp),
        void* ctx) {
        (void)try_hit_cached;
        return RasterizeTextLayout(utf8_text, max_w_dip, max_h_dip, font_size_dip,
                                   locale_bcp47, bold, on_glyph, ctx);
    }
    virtual float MeasureTextWidthDip(
        std::string_view utf8_text, float font_size_dip,
        std::string_view locale_bcp47, bool bold) {
        (void)utf8_text;
        (void)font_size_dip;
        (void)locale_bcp47;
        (void)bold;
        return 0.0f;
    }
};

class IGlyphAtlas {
public:
    virtual ~IGlyphAtlas() = default;
    virtual void BeginFrame() noexcept = 0;
    virtual bool RegisterVectorIcon(const IconPathDesc& desc) = 0;
    virtual bool AcquireIconQuad(std::string_view icon_id, float x, float y, float size_px,
                                 uint32_t color_rgba8, GlyphQuad& out_quad) = 0;
    virtual bool AcquireGlyphQuad(const GlyphKey& key, const uint8_t* alpha_pixels,
                                  uint32_t w, uint32_t h, uint32_t stride,
                                  float bearing_x, float bearing_y,
                                  uint32_t color_rgba8, GlyphQuad& out_quad) = 0;
    virtual GlyphAtlasStats GetStats() const noexcept = 0;
};

class ISdfUiBatcher {
public:
    virtual ~ISdfUiBatcher() = default;
    virtual void SetGlassBlurEnabled(bool enabled, float blur_radius_px) noexcept = 0;
    virtual void SetDpiScale(float dpi_scale) noexcept = 0;
    virtual void SetAdaptiveGlyphLuma(bool enabled, const float* container_rect_px = nullptr) noexcept {
        (void)enabled;
        (void)container_rect_px;
    }
    virtual void PushPrimitive(const SdfPrimitive& prim) = 0;
    virtual void PushTexturedQuad(const UiTexturedQuad& quad) { (void)quad; }
    virtual void PushGlyphQuad(const GlyphQuad& quad) = 0;
    virtual void PushTextRun(std::string_view utf8_text, float x, float y, float max_w,
                             float font_size_dip, uint32_t color_rgba8,
                             std::string_view locale_bcp47, bool bold = false) = 0;
    virtual float MeasureTextWidthPx(std::string_view utf8_text, float font_size_dip,
                                     std::string_view locale_bcp47 = "en-US",
                                     bool bold = false) const noexcept {
        (void)locale_bcp47;
        (void)bold;
        float units = 0.0f;
        for (size_t i = 0; i < utf8_text.size();) {
            const uint8_t b = static_cast<uint8_t>(utf8_text[i]);
            if (b < 0x80u) {
                units += (b == ' ' || b == '.' || b == ':' || b == '/' || b == 'i' || b == 'l') ? 0.34f : 0.56f;
                i += 1u;
            } else if ((b & 0xE0u) == 0xC0u) {
                units += 0.62f;
                i += 2u;
            } else if ((b & 0xF0u) == 0xE0u) {
                units += 1.0f;
                i += 3u;
            } else {
                units += 1.0f;
                i += 4u;
            }
        }
        return units * font_size_dip;
    }
    virtual bool RegisterVectorIcon(const IconPathDesc& desc) = 0;
    virtual bool PushVectorIcon(std::string_view icon_id, float x, float y, float size_px,
                                uint32_t color_rgba8) = 0;
    virtual uint32_t ActiveGlassCount() const noexcept = 0;
    virtual uint32_t ActivePrimitiveCount() const noexcept = 0;
    virtual uint32_t ActiveGlyphCount() const noexcept = 0;
    virtual bool LastBlurRan() const noexcept { return false; }
    virtual bool LastBlurReused() const noexcept { return false; }
    virtual uint32_t BlurPyramidAllocCount() const noexcept { return 0u; }
    virtual void FlushUiPasses(void* native_hwnd) = 0;
};

// Supersampled (2x/4x) analytic scanline rasterizer for 24x24 SVG Path `d` strings -> R8 alpha.
bool RasterizeSvgPathAlpha(std::string_view svg_path_d,
                           float viewbox_size,
                           uint32_t out_w,
                           uint32_t out_h,
                           uint32_t supersample,
                           std::vector<uint8_t>& out_alpha);

// Creates a CPU-backed IGlyphAtlas for deterministic unit testing (no D3D11 device required).
std::unique_ptr<IGlyphAtlas> CreateCpuGlyphAtlasForTesting(uint32_t width = 1024u,
                                                           uint32_t height = 1024u);

// Offscreen D3D11 WARP renderer for deterministic SDF liquid glass pixel verification.
bool RenderSdfUiOffscreenWarpForTesting(uint32_t width,
                                        uint32_t height,
                                        const uint8_t* bg_rgba8,
                                        std::span<const SdfPrimitive> prims,
                                        float dpi_scale,
                                        bool blur_enabled,
                                        std::vector<uint8_t>& out_rgba8,
                                        bool* out_blur_ran = nullptr);

// Extended WARP renderer that also draws a centered vector icon with adaptive luma over prims[0].
bool RenderSdfUiWithIconOffscreenWarpForTesting(uint32_t width,
                                                uint32_t height,
                                                const uint8_t* bg_rgba8,
                                                std::span<const SdfPrimitive> prims,
                                                const IconPathDesc& icon,
                                                const float icon_rect_px[4],
                                                uint32_t icon_color_rgba8,
                                                bool adaptive_luma,
                                                const float* container_rect_px,
                                                float dpi_scale,
                                                bool blur_enabled,
                                                std::vector<uint8_t>& out_rgba8);

// Extended WARP renderer interleaving SDF0 -> TexturedQuad(with clip_rect) -> Icon0 -> SDF1 -> Icon1
// to verify base_instance offsets, texture SRV/clip, and pipeline state isolation in one frame.
bool RenderInterleavedSdfTexGlyphOffscreenWarpForTesting(uint32_t width,
                                                         uint32_t height,
                                                         const uint8_t* bg_rgba8,
                                                         const SdfPrimitive& first_sdf,
                                                         const uint8_t* tex_rgba8,
                                                         uint32_t tex_w,
                                                         uint32_t tex_h,
                                                         const float tex_dst_rect[4],
                                                         const float tex_clip_rect[4],
                                                         const IconPathDesc& icon,
                                                         const float icon0_rect_px[4],
                                                         const SdfPrimitive& second_sdf,
                                                         const float icon1_rect_px[4],
                                                         std::vector<uint8_t>& out_rgba8);

struct WarpSdfUiFrameSpec {
    const uint8_t*                bg_rgba8 = nullptr;
    std::span<const SdfPrimitive> prims{};
    uint64_t                      canvas_epoch = 1u;
    float                         dpi_scale = 1.0f;
    bool                          blur_enabled = true;
    float                         blur_radius_px = 12.0f;
};

struct WarpSdfUiFrameResult {
    std::vector<uint8_t> rgba8;
    bool                 blur_ran = false;
    bool                 blur_reused = false;
};

// Multi-frame offscreen D3D11 WARP renderer on a single persistent SdfUiBatcher
// for verifying ROI coverage, snapshot reuse/promotion, and high-radius border safety.
bool RenderSdfUiSequenceOffscreenWarpForTesting(uint32_t width,
                                                uint32_t height,
                                                std::span<const WarpSdfUiFrameSpec> frames,
                                                std::vector<WarpSdfUiFrameResult>& out_results);

// Offscreen D3D11 WARP helper triggering mid-frame GlyphIconAtlas compaction after pushing
// a text glyph and vector icon, verifying current-frame UV re-resolution before quad upload.
bool RenderMidFrameAtlasCompactionOffscreenWarpForTesting(uint32_t width,
                                                          uint32_t height,
                                                          const uint8_t* bg_rgba8,
                                                          std::vector<uint8_t>& out_rgba8);

// Offscreen D3D11 WARP helper interleaving SDF0 -> Icon0 -> SDF1 -> Icon1 with zero textured quads
// to verify strict painter's order without UiTexturedQuad / tex_pool.
bool RenderOverlappingSdfGlyphNoTexOffscreenWarpForTesting(uint32_t width,
                                                           uint32_t height,
                                                           const uint8_t* bg_rgba8,
                                                           const SdfPrimitive& lower_sdf,
                                                           const IconPathDesc& icon,
                                                           const float lower_icon_rect_px[4],
                                                           uint32_t lower_icon_color_rgba8,
                                                           const SdfPrimitive& upper_sdf,
                                                           const float upper_icon_rect_px[4],
                                                           uint32_t upper_icon_color_rgba8,
                                                           std::vector<uint8_t>& out_rgba8);

} // namespace qv::rhi
