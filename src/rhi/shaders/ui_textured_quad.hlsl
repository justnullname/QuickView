// QuickView v7.0 - UI Textured Quad Pass (Minimap & Gallery/Filmstrip Thumbnails)
// Supports BGRA8/RGBA8/RGBA16F and YUV (NV12/P010/YUV420P/YUV444P) sampling,
// D4 orthogonal rotation/flip, analytic rounded-rect AA clipping, and clip_rect.

cbuffer UiTexQuadUniforms : register(b0) {
    float2 viewport_size;
    float2 inv_viewport_size;
    float4 dst_rect;         // x, y, w, h in physical pixels
    float4 uv_rect;          // u0, v0, u1, v1
    float4 clip_rect;        // x, y, w, h (w<=0 disables clip)
    float  corner_radius_px;
    float  opacity;
    uint   ortho_rot_flip;   // bits 0..1: CW rot steps, bit 2: flip_h
    uint   input_pix_fmt;
    uint   yuv_matrix;
    float  is_premultiplied;
    float  is_hdr_scrgb;
    float  paper_white_scrgb;
    float4 highlight_uv_rect; // u0, v0, u1, v1 in screen-aligned dst_rect space
    float  outside_dim_alpha; // 0 = disabled; >0 dims pixels outside highlight_uv_rect
    float3 _pad;
};

Texture2D    t_plane0 : register(t0);
Texture2D    t_plane1 : register(t1);
Texture2D    t_plane2 : register(t2);
SamplerState s_lin    : register(s0);

struct VSOut {
    float4 pos       : SV_Position;
    float2 local_px  : TEXCOORD0;
    float2 screen_px : TEXCOORD1;
    float2 uv        : TEXCOORD2;
};

static const float2 kQuadCorners[6] = {
    float2(0.0f, 0.0f), float2(1.0f, 0.0f), float2(0.0f, 1.0f),
    float2(1.0f, 0.0f), float2(1.0f, 1.0f), float2(0.0f, 1.0f)
};

float2 ApplyInvOrthoRotFlip(float2 uv, uint rot_flip) {
    float2 p = uv - 0.5f;
    if ((rot_flip & 4u) != 0u) {
        p.x = -p.x;
    }
    uint r = rot_flip & 3u;
    if (r == 1u) {
        p = float2(p.y, -p.x);
    } else if (r == 2u) {
        p = float2(-p.x, -p.y);
    } else if (r == 3u) {
        p = float2(-p.y, p.x);
    }
    return p + 0.5f;
}

float3 YuvToRgb(float y, float u, float v, uint mat_packed) {
    bool full = (mat_packed & 0x100u) != 0u;
    uint mat = mat_packed & 0xFFu;
    float yn = full ? y : (y - 16.0f / 255.0f) * (255.0f / 219.0f);
    float un = full ? (u - 0.5f) : (u - 128.0f / 255.0f) * (255.0f / 224.0f);
    float vn = full ? (v - 0.5f) : (v - 128.0f / 255.0f) * (255.0f / 224.0f);
    float3 rgb;
    if (mat == 2u) { // BT.709
        rgb = float3(yn + 1.5748f * vn, yn - 0.1873f * un - 0.4681f * vn, yn + 1.8556f * un);
    } else if (mat == 3u) { // BT.2020
        rgb = float3(yn + 1.4746f * vn, yn - 0.1646f * un - 0.5714f * vn, yn + 1.8814f * un);
    } else { // BT.601
        rgb = float3(yn + 1.4020f * vn, yn - 0.3441f * un - 0.7141f * vn, yn + 1.7720f * un);
    }
    return saturate(rgb);
}

float RoundedBoxSdf(float2 p, float2 half_sz, float r) {
    float2 q = abs(p) - half_sz + r;
    return min(max(q.x, q.y), 0.0f) + length(max(q, 0.0f)) - r;
}

float3 SrgbToScRgbIfNeeded(float3 srgb) {
    if (is_hdr_scrgb < 0.5f) return srgb;
    float3 lo = srgb / 12.92f;
    float3 hi = pow(max((srgb + 0.055f) / 1.055f, 0.0f), 2.4f);
    float3 lin = (srgb <= 0.04045f) ? lo : hi;
    return lin * paper_white_scrgb;
}

VSOut VSMain(uint vid : SV_VertexID) {
    float2 c = kQuadCorners[vid];
    float2 px = dst_rect.xy + c * dst_rect.zw;
    VSOut o;
    float2 ndc = float2(
        (px.x * inv_viewport_size.x) * 2.0f - 1.0f,
        1.0f - (px.y * inv_viewport_size.y) * 2.0f);
    o.pos = float4(ndc, 0.0f, 1.0f);
    o.local_px = c * dst_rect.zw;
    o.screen_px = px;
    o.uv = lerp(uv_rect.xy, uv_rect.zw, c);
    return o;
}

float4 PSMain(VSOut inp) : SV_Target {
    if (clip_rect.z > 0.0f && clip_rect.w > 0.0f) {
        if (inp.screen_px.x < clip_rect.x || inp.screen_px.y < clip_rect.y ||
            inp.screen_px.x > clip_rect.x + clip_rect.z || inp.screen_px.y > clip_rect.y + clip_rect.w) {
            discard;
        }
    }

    float mask = 1.0f;
    if (corner_radius_px > 0.5f) {
        float2 half_sz = dst_rect.zw * 0.5f;
        float r = min(corner_radius_px, min(half_sz.x, half_sz.y));
        float d = RoundedBoxSdf(inp.local_px - half_sz, half_sz, r);
        mask = saturate(0.5f - d);
        if (mask <= 0.001f) discard;
    }

    float2 suv = saturate(ApplyInvOrthoRotFlip(inp.uv, ortho_rot_flip));
    float4 c;
    if (input_pix_fmt == 8u || input_pix_fmt == 9u) { // NV12 / P010
        float y = t_plane0.SampleLevel(s_lin, suv, 0.0f).r;
        float2 uv2 = t_plane1.SampleLevel(s_lin, suv, 0.0f).rg;
        c = float4(YuvToRgb(y, uv2.x, uv2.y, yuv_matrix), 1.0f);
    } else if (input_pix_fmt == 10u || input_pix_fmt == 11u || input_pix_fmt == 12u) { // Planar YUV
        float y = t_plane0.SampleLevel(s_lin, suv, 0.0f).r;
        float u = t_plane1.SampleLevel(s_lin, suv, 0.0f).r;
        float v = t_plane2.SampleLevel(s_lin, suv, 0.0f).r;
        c = float4(YuvToRgb(y, u, v, yuv_matrix), 1.0f);
    } else if (input_pix_fmt == 7u) { // GRAY8
        float g = t_plane0.SampleLevel(s_lin, suv, 0.0f).r;
        c = float4(g, g, g, 1.0f);
    } else {
        c = t_plane0.SampleLevel(s_lin, suv, 0.0f);
        if (input_pix_fmt == 2u) { // BGRX8
            c.a = 1.0f;
        }
        if (is_premultiplied > 0.5f && c.a > 0.0001f) {
            c.rgb /= c.a;
        }
    }

    // Optional single-pass outside-viewport dimming inside the same rounded-rect AA clip.
    if (outside_dim_alpha > 0.001f &&
        highlight_uv_rect.z > highlight_uv_rect.x &&
        highlight_uv_rect.w > highlight_uv_rect.y) {
        bool inside_hl = (inp.uv.x >= highlight_uv_rect.x && inp.uv.x <= highlight_uv_rect.z &&
                          inp.uv.y >= highlight_uv_rect.y && inp.uv.y <= highlight_uv_rect.w);
        if (!inside_hl) {
            c.rgb *= (1.0f - saturate(outside_dim_alpha));
        }
    }

    float3 rgb = SrgbToScRgbIfNeeded(saturate(c.rgb));
    float out_a = saturate(c.a * opacity * mask);
    return float4(rgb * out_a, out_a);
}
