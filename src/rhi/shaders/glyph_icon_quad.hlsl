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
    uint2  container_uv_packed; // x: unorm16(u0)|unorm16(u1)<<16, y: unorm16(v0)|unorm16(v1)<<16
};

StructuredBuffer<GlyphQuadGpu> b_quads     : register(t0);
Texture2D<float>               t_atlas     : register(t1);
Texture2D<float2>              t_luma_grid : register(t2); // 1/16 backdrop (luma, alpha)
SamplerState                   s_lin       : register(s0);

struct VSOut {
    float4 pos   : SV_Position;
    float2 uv    : TEXCOORD0;
    nointerpolation float4 color          : TEXCOORD1;
    nointerpolation float4 container_uv   : TEXCOORD2; // u0, v0, u1, v1
    nointerpolation float2 uv_v_bounds    : TEXCOORD3; // original v0, v1 before 1px shadow pad
    nointerpolation uint   flags          : TEXCOORD4;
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

VSOut VSMain(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    GlyphQuadGpu q = b_quads[base_instance + iid];
    float2 c = kQuadCorners[vid];

    // Expand adaptive glass glyphs by 1px downward to accommodate the 1px drop shadow without clipping.
    float4 dst_r = q.dst_rect;
    float4 uv_r = q.uv_rect;
    if ((q.flags & 2u) != 0u) {
        dst_r.w += 1.0f;
        uv_r.w += inv_atlas_h;
    }
    float2 px = dst_r.xy + c * dst_r.zw;

    VSOut o;
    float2 ndc = float2(
        (px.x * inv_viewport_size.x) * 2.0f - 1.0f,
        1.0f - (px.y * inv_viewport_size.y) * 2.0f);
    o.pos = float4(ndc, 0.0f, 1.0f);
    o.uv = lerp(uv_r.xy, uv_r.zw, c);
    o.uv_v_bounds = float2(q.uv_rect.y, q.uv_rect.w);

    if (q.container_uv_packed.x != 0u || q.container_uv_packed.y != 0u) {
        float u0 = float(q.container_uv_packed.x & 0xFFFFu) * (1.0f / 65535.0f);
        float u1 = float((q.container_uv_packed.x >> 16u) & 0xFFFFu) * (1.0f / 65535.0f);
        float v0 = float(q.container_uv_packed.y & 0xFFFFu) * (1.0f / 65535.0f);
        float v1 = float((q.container_uv_packed.y >> 16u) & 0xFFFFu) * (1.0f / 65535.0f);
        o.container_uv = float4(u0, v0, u1, v1);
    } else {
        float2 center_uv = saturate((q.dst_rect.xy + q.dst_rect.zw * 0.5f) * inv_viewport_size);
        o.container_uv = float4(center_uv.x, center_uv.y, center_uv.x, center_uv.y);
    }
    o.color = UnpackArgb8(q.color_argb8);
    o.flags = q.flags;
    return o;
}

float3 SrgbToScRgbIfNeeded(float3 srgb) {
    if (is_hdr_scrgb < 0.5f) return srgb;
    float3 lo = srgb / 12.92f;
    float3 hi = pow(max((srgb + 0.055f) / 1.055f, 0.0f), 2.4f);
    float3 lin = (srgb <= 0.04045f) ? lo : hi;
    return lin * paper_white_scrgb;
}

float2 SampleContainerLumaAvg(float4 c_uv) {
    float vm = 0.5f * (c_uv.y + c_uv.w);
    float2 s0 = t_luma_grid.SampleLevel(s_lin, float2(lerp(c_uv.x, c_uv.z, 0.15f), vm), 0.0f);
    float2 s1 = t_luma_grid.SampleLevel(s_lin, float2(lerp(c_uv.x, c_uv.z, 0.32f), vm), 0.0f);
    float2 s2 = t_luma_grid.SampleLevel(s_lin, float2(lerp(c_uv.x, c_uv.z, 0.50f), vm), 0.0f);
    float2 s3 = t_luma_grid.SampleLevel(s_lin, float2(lerp(c_uv.x, c_uv.z, 0.68f), vm), 0.0f);
    float2 s4 = t_luma_grid.SampleLevel(s_lin, float2(lerp(c_uv.x, c_uv.z, 0.85f), vm), 0.0f);
    return (s0 + s1 + s2 + s3 + s4) * 0.2f;
}

float4 PSMain(VSOut inp) : SV_Target {
    float cov = (inp.uv.y <= inp.uv_v_bounds.y) ? t_atlas.SampleLevel(s_lin, inp.uv, 0.0f) : 0.0f;
    float fg_a = inp.color.a * cov;

    float3 ink_srgb = inp.color.rgb;
    float3 shadow_srgb = float3(0.0f, 0.0f, 0.0f);
    float shadow_a = 0.0f;

    if ((inp.flags & 2u) != 0u) {
        float ink_luma = dot(ink_srgb, float3(0.2126f, 0.7152f, 0.0722f));
        float ink_chroma = max(ink_srgb.r, max(ink_srgb.g, ink_srgb.b))
                         - min(ink_srgb.r, min(ink_srgb.g, ink_srgb.b));

        float shadow_v = inp.uv.y - inv_atlas_h * 0.90f;
        float s_cov = (shadow_v >= inp.uv_v_bounds.x && shadow_v <= inp.uv_v_bounds.y)
                          ? t_atlas.SampleLevel(s_lin, float2(inp.uv.x, shadow_v), 0.0f)
                          : 0.0f;

        if (ink_luma > 0.45f) {
            // Dark-theme iOS Photos model: neutral icons/text stay crisp pure white #F8FAFC
            // with a clear 0.9px downward dark drop shadow (0.46 alpha) for smoked-glass contrast.
            if (ink_chroma < 0.16f) {
                ink_srgb = float3(0.973f, 0.980f, 0.988f);
            }
            shadow_srgb = float3(0.0f, 0.0f, 0.0f);
            shadow_a = s_cov * inp.color.a * 0.46f;
        } else {
            // Light-theme model: deep charcoal #14171C / sapphire #005FB8 with no dark shadow;
            // apply an ultra-light white backlight halo to separate strokes from busy textures.
            shadow_srgb = float3(1.0f, 1.0f, 1.0f);
            shadow_a = s_cov * inp.color.a * 0.22f;
        }
    }

    float out_a = fg_a + shadow_a * (1.0f - fg_a);
    if (out_a <= 0.001f) discard;

    float3 rgb = SrgbToScRgbIfNeeded(ink_srgb);
    float3 sh_rgb = SrgbToScRgbIfNeeded(shadow_srgb);
    float3 out_rgb = rgb * fg_a + sh_rgb * shadow_a * (1.0f - fg_a);
    return float4(out_rgb, out_a);
}
