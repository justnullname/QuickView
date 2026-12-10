// QuickView v7.0 - Pass 1: Screen-Space Dual Kawase Blur Pyramid + 1/32 LumaGrid
// Operates strictly on tone-mapped screen-space SceneTex so 16x16 icons and 377MP
// giant images share an identical creamy blur radius at the same DPI, and 1000-nit
// HDR highlights are softly clamped before bleeding through liquid glass.

cbuffer KawaseUniforms : register(b0) {
    float2 inv_src_size;
    float  offset_px;
    float  is_first_pass; // 1.0 on Full -> 1/2 pass to soft-clamp HDR highlights
};

Texture2D<float4> t_src : register(t0);
SamplerState      s_lin : register(s0);

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint vid : SV_VertexID) {
    VSOut o;
    float2 p = float2((vid == 1) ? 3.0f : -1.0f, (vid == 2) ? -3.0f : 1.0f);
    o.pos = float4(p, 0.0f, 1.0f);
    o.uv = float2(p.x * 0.5f + 0.5f, 0.5f - p.y * 0.5f);
    return o;
}

float4 SanitizeAndSoftClampHdr(float4 c) {
    // Soft knee above 1.0 so scRGB HDR highlights do not pierce liquid glass harshly.
    float3 rgb = clamp(c.rgb, 0.0f, 65504.0f);
    float peak = max(rgb.r, max(rgb.g, rgb.b));
    if (peak > 1.0f) {
        float compressed = 1.0f + (peak - 1.0f) / (1.0f + (peak - 1.0f) * 2.0f);
        rgb *= (compressed / max(peak, 1e-5f));
    }
    return float4(min(rgb, 1.25f), saturate(c.a));
}

float4 PSDownsample(VSOut inp) : SV_Target {
    float2 hp = inv_src_size * max(offset_px, 0.5f);
    float4 c0 = t_src.Sample(s_lin, inp.uv);
    float4 c1 = t_src.Sample(s_lin, inp.uv + float2(-hp.x, -hp.y));
    float4 c2 = t_src.Sample(s_lin, inp.uv + float2( hp.x, -hp.y));
    float4 c3 = t_src.Sample(s_lin, inp.uv + float2(-hp.x,  hp.y));
    float4 c4 = t_src.Sample(s_lin, inp.uv + float2( hp.x,  hp.y));

    if (is_first_pass > 0.5f) {
        c0 = SanitizeAndSoftClampHdr(c0);
        c1 = SanitizeAndSoftClampHdr(c1);
        c2 = SanitizeAndSoftClampHdr(c2);
        c3 = SanitizeAndSoftClampHdr(c3);
        c4 = SanitizeAndSoftClampHdr(c4);
    }

    return (c0 * 4.0f + c1 + c2 + c3 + c4) * 0.125f;
}

float4 PSUpsample(VSOut inp) : SV_Target {
    float2 hp = inv_src_size * max(offset_px, 0.5f);
    float4 sum = 0.0f;
    sum += t_src.Sample(s_lin, inp.uv + float2(-hp.x * 2.0f, 0.0f));
    sum += t_src.Sample(s_lin, inp.uv + float2( hp.x * 2.0f, 0.0f));
    sum += t_src.Sample(s_lin, inp.uv + float2(0.0f, -hp.y * 2.0f));
    sum += t_src.Sample(s_lin, inp.uv + float2(0.0f,  hp.y * 2.0f));
    sum += t_src.Sample(s_lin, inp.uv + float2(-hp.x, -hp.y)) * 2.0f;
    sum += t_src.Sample(s_lin, inp.uv + float2( hp.x, -hp.y)) * 2.0f;
    sum += t_src.Sample(s_lin, inp.uv + float2(-hp.x,  hp.y)) * 2.0f;
    sum += t_src.Sample(s_lin, inp.uv + float2( hp.x,  hp.y)) * 2.0f;
    return sum * (1.0f / 12.0f);
}

float2 PSLumaDownsample(VSOut inp) : SV_Target {
    float2 hp = inv_src_size * 0.5f;
    float4 c = 0.25f * (
        t_src.Sample(s_lin, inp.uv + float2(-hp.x, -hp.y)) +
        t_src.Sample(s_lin, inp.uv + float2( hp.x, -hp.y)) +
        t_src.Sample(s_lin, inp.uv + float2(-hp.x,  hp.y)) +
        t_src.Sample(s_lin, inp.uv + float2( hp.x,  hp.y))
    );
    float a = saturate(c.a);
    float3 rgb = (a > 0.01f) ? saturate(max(c.rgb, 0.0f) / max(a, 0.01f)) : float3(0.0f, 0.0f, 0.0f);
    float luma = saturate(dot(rgb, float3(0.2126f, 0.7152f, 0.0722f)));
    return float2(luma, a);
}
