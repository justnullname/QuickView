// QuickView v7.0 - Pass 3: Instanced Glyph & Supersampled Vector Icon Quad Shader
// Samples unified R8 Shelf-Pack atlas and outputs premultiplied alpha for DComp swapchains.
// Supports container-wide LumaGrid binary ink switching (pure white #F8FAFC vs deep charcoal #12151A)
// with a lightweight 1px drop shadow on light-ink glyphs for crisp readability over mid-gray textures.

cbuffer GlyphPassUniforms : register(b0) {
    float2 viewport_size;
    float2 inv_viewport_size;
    float  is_hdr_scrgb;
    float  paper_white_scrgb;
    float  has_luma_grid;
    float  inv_atlas_h;
    uint   base_instance;
    uint3  _pad0;
};

struct GlyphQuadGpu {
    float4 dst_rect;   // x, y, w, h in physical pixels
    float4 uv_rect;    // u0, v0, u1, v1
    uint   color_argb8;
    uint   flags;      // bit 0: is_lcd_cleartype, bit 1: adaptive_luma_invert
    uint2  _pad;
};

StructuredBuffer<GlyphQuadGpu> b_quads : register(t0);
Texture2D<float>               t_atlas : register(t1);
SamplerState                   s_lin   : register(s0);

struct VSOut {
    float4 pos                        : SV_Position;
    float2 uv                         : TEXCOORD0;
    nointerpolation float4 ink_color    : TEXCOORD1; // rgb = scRGB/sRGB ink, a = base alpha
    nointerpolation float4 shadow_color : TEXCOORD2; // rgb = scRGB/sRGB shadow, a = shadow alpha scale (0 if disabled)
    nointerpolation float2 uv_v_bounds  : TEXCOORD3; // original v0, v1 before 1px shadow pad
};

static const float2 kQuadCorners[6] = {
    float2(0.0f, 0.0f), float2(1.0f, 0.0f), float2(0.0f, 1.0f),
    float2(1.0f, 0.0f), float2(1.0f, 1.0f), float2(0.0f, 1.0f)
};

float4 UnpackArgb8(uint argb) {
    float a = float((argb >> 24u) & 0xFFu) * (1.0f / 255.0f);
    float r = float((argb >> 16u) & 0xFFu) * (1.0f / 255.0f);
    float g = float((argb >> 8u)  & 0xFFu) * (1.0f / 255.0f);
    float b = float(argb & 0xFFu)          * (1.0f / 255.0f);
    return float4(r, g, b, a);
}

float3 SrgbToScRgbIfNeeded(float3 srgb) {
    if (is_hdr_scrgb < 0.5f) return srgb;
    float3 lo = srgb / 12.92f;
    float3 hi = pow(max((srgb + 0.055f) / 1.055f, 0.0f), 2.4f);
    float3 lin = (srgb <= 0.04045f) ? lo : hi;
    return lin * paper_white_scrgb;
}

VSOut VSMain(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    GlyphQuadGpu q = b_quads[base_instance + iid];
    float2 c = kQuadCorners[vid];

    // Expand adaptive glass glyphs by 1px downward to accommodate the 1px drop shadow without clipping.
    float4 dst_r = q.dst_rect;
    float4 uv_r = q.uv_rect;
    bool adaptive = (q.flags & 2u) != 0u;
    if (adaptive) {
        dst_r.w += 1.0f;
        uv_r.w += inv_atlas_h;
    }
    float2 px = dst_r.xy + c * dst_r.zw;

    float4 base_col = UnpackArgb8(q.color_argb8);
    float3 ink_srgb = base_col.rgb;
    float3 shadow_srgb = float3(0.0f, 0.0f, 0.0f);
    float  shadow_alpha_scale = 0.0f;

    if (adaptive) {
        float ink_luma = dot(ink_srgb, float3(0.2126f, 0.7152f, 0.0722f));
        float ink_chroma = max(ink_srgb.r, max(ink_srgb.g, ink_srgb.b))
                         - min(ink_srgb.r, min(ink_srgb.g, ink_srgb.b));
        if (ink_luma > 0.45f) {
            // Dark-theme iOS Photos model: neutral icons/text stay crisp pure white #F8FAFC
            // with a clear 0.9px downward dark drop shadow (0.46 alpha) for smoked-glass contrast.
            if (ink_chroma < 0.16f) {
                ink_srgb = float3(0.973f, 0.980f, 0.988f);
            }
            shadow_srgb = float3(0.0f, 0.0f, 0.0f);
            shadow_alpha_scale = base_col.a * 0.46f;
        } else {
            // Light-theme model: deep charcoal #14171C / sapphire #005FB8 with no dark shadow;
            // apply an ultra-light white backlight halo to separate strokes from busy textures.
            shadow_srgb = float3(1.0f, 1.0f, 1.0f);
            shadow_alpha_scale = base_col.a * 0.22f;
        }
    }

    VSOut o;
    float2 ndc = float2(
        (px.x * inv_viewport_size.x) * 2.0f - 1.0f,
        1.0f - (px.y * inv_viewport_size.y) * 2.0f);
    o.pos = float4(ndc, 0.0f, 1.0f);
    o.uv = lerp(uv_r.xy, uv_r.zw, c);
    o.uv_v_bounds = float2(q.uv_rect.y, q.uv_rect.w);
    o.ink_color = float4(SrgbToScRgbIfNeeded(ink_srgb), base_col.a);
    o.shadow_color = float4(SrgbToScRgbIfNeeded(shadow_srgb), shadow_alpha_scale);
    return o;
}

float4 PSMain(VSOut inp) : SV_Target {
    float cov = (inp.uv.y <= inp.uv_v_bounds.y) ? t_atlas.SampleLevel(s_lin, inp.uv, 0.0f) : 0.0f;
    float fg_a = inp.ink_color.a * cov;

    float shadow_a = 0.0f;
    if (inp.shadow_color.a > 0.0f) {
        float shadow_v = inp.uv.y - inv_atlas_h * 0.90f;
        float s_cov = (shadow_v >= inp.uv_v_bounds.x && shadow_v <= inp.uv_v_bounds.y)
                          ? t_atlas.SampleLevel(s_lin, float2(inp.uv.x, shadow_v), 0.0f)
                          : 0.0f;
        shadow_a = s_cov * inp.shadow_color.a;
    }

    float out_a = fg_a + shadow_a * (1.0f - fg_a);
    if (out_a <= 0.001f) discard;

    float3 out_rgb = inp.ink_color.rgb * fg_a + inp.shadow_color.rgb * shadow_a * (1.0f - fg_a);
    return float4(out_rgb, out_a);
}
