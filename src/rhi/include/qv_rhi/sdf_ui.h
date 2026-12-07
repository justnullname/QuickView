#pragma once
#include <cstdint>
#include <span>
#include <string_view>

namespace qv::rhi {

struct SdfPrimitive {
    float    rect[4] = {};
    float    corner_radius = 0.0f;
    float    squircle_n = 4.0f;
    uint32_t fill_rgba8 = 0;
    uint32_t border_rgba8 = 0;
    float    border_width = 0.0f;
    float    shadow_sigma = 0.0f;
    float    shadow_alpha = 0.0f;
    float    glass_strength = 0.0f;
    float    refraction_px = 0.0f;
    float    dispersion_px = 0.0f;
    float    specular_alpha = 0.0f;
    float    noise_alpha = 0.0f;
    float    clip_rect[4] = {};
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
    uint32_t color_rgba8 = 0xFFFFFFFFu;
    uint8_t  is_lcd_cleartype = 0;
    uint8_t  _pad[3] = {};
};

struct IconPathDesc {
    std::string_view icon_id{};
    std::string_view svg_path_d{};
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

// Pure interface owned by qv_rhi and implemented by qv_pal_win32 (dependency-injected)
// so qv_rhi never depends on qv_pal_win32 (strict DAG).
class IGlyphRasterizer {
public:
    virtual ~IGlyphRasterizer() = default;
    virtual bool RasterizeTextLayout(
        std::string_view utf8_text, float max_w_dip, float max_h_dip,
        float font_size_dip, std::string_view locale_bcp47, bool bold,
        void (*on_glyph)(void* ctx, uint64_t font_hash, uint32_t glyph_id,
                         float x_px, float y_px, const GlyphBitmapOut& bmp),
        void* ctx) = 0;
};

class IGlyphAtlas {
public:
    virtual ~IGlyphAtlas() = default;
    virtual bool RegisterVectorIcon(const IconPathDesc& desc) = 0;
    virtual bool AcquireIconQuad(std::string_view icon_id, float x, float y, float size_px,
                                 uint32_t color_rgba8, GlyphQuad& out_quad) = 0;
    virtual bool AcquireGlyphQuad(const GlyphKey& key, const uint8_t* alpha_pixels,
                                  uint32_t w, uint32_t h, uint32_t stride,
                                  float bearing_x, float bearing_y,
                                  uint32_t color_rgba8, GlyphQuad& out_quad) = 0;
};

class ISdfUiBatcher {
public:
    virtual ~ISdfUiBatcher() = default;
    virtual void SetGlassBlurEnabled(bool enabled, float blur_radius_px) noexcept = 0;
    virtual void PushPrimitive(const SdfPrimitive& prim) = 0;
    virtual void PushGlyphQuad(const GlyphQuad& quad) = 0;
    virtual void PushTextRun(std::string_view utf8_text, float x, float y, float max_w,
                             float font_size_dip, uint32_t color_rgba8,
                             std::string_view locale_bcp47, bool bold = false) = 0;
    virtual void FlushUiPasses(void* native_hwnd) = 0;
};

} // namespace qv::rhi
