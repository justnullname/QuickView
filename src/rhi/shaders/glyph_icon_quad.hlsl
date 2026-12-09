// QuickView v7.0 - Pass 3: Instanced Glyph & Supersampled Vector Icon Quad Shader
// Samples unified R8 Shelf-Pack atlas and outputs premultiplied alpha for DComp swapchains.

cbuffer GlyphPassUniforms : register(b0) {
    float2 viewport_size;
    float2 inv_viewport_size;
    float  is_hdr_scrgb;
    float  paper_white_scrgb;
    float2 _pad0;
};

struct GlyphQuadGpu {
    float4 dst_rect;   // x, y, w, h in physical pixels
    float4 uv_rect;    // u0, v0, u1, v1
    uint   color_argb8;
    uint   flags;      // bit 0: is_lcd_cleartype (reserved)
    uint2  _pad;
};

StructuredBuffer<GlyphQuadGpu> b_quads : register(t0);
Texture2D<float>               t_atlas : register(t1);
SamplerState                   s_lin   : register(s0);

struct VSOut {
    float4 pos   : SV_Position;
    float2 uv    : TEXCOORD0;
    nointerpolation float4 color : TEXCOORD1;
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
    GlyphQuadGpu q = b_quads[iid];
    float2 c = kQuadCorners[vid];
    float2 px = q.dst_rect.xy + c * q.dst_rect.zw;

    VSOut o;
    float2 ndc = float2(
        (px.x * inv_viewport_size.x) * 2.0f - 1.0f,
        1.0f - (px.y * inv_viewport_size.y) * 2.0f);
    o.pos = float4(ndc, 0.0f, 1.0f);
    o.uv = lerp(q.uv_rect.xy, q.uv_rect.zw, c);
    o.color = UnpackArgb8(q.color_argb8);
    return o;
}

float3 SrgbToScRgbIfNeeded(float3 srgb) {
    if (is_hdr_scrgb < 0.5f) return srgb;
    float3 lo = srgb / 12.92f;
    float3 hi = pow(max((srgb + 0.055f) / 1.055f, 0.0f), 2.4f);
    float3 lin = (srgb <= 0.04045f) ? lo : hi;
    return lin * paper_white_scrgb;
}

float4 PSMain(VSOut inp) : SV_Target {
    float cov = t_atlas.Sample(s_lin, inp.uv);
    float a = inp.color.a * cov;
    if (a <= 0.001f) discard;
    float3 rgb = SrgbToScRgbIfNeeded(inp.color.rgb);
    return float4(rgb * a, a);
}
