// QuickView v7.0 - Pass 2: Instanced Analytic SDF Liquid Glass (0kzh/glisse optics)
// Supports:
//   - Continuous-curvature Squircle SDF (n ~ 4.0..5.0) + analytic gradient normal
//   - Bevel lens profile: t = clamp(-d / w, 0, 1), s(t) = (1 - t)^p
//   - Rim refraction + optional RGB chromatic dispersion only on bevel (t < 1);
//     center flat zone (t >= 1) does a single BgBlurTex fetch for razor-sharp text
//   - Adaptive photo luminance vibrancy (1.35x) via 1/32 LumaGridTex
//   - Directional Fresnel rim highlight, procedural IGN micro-grain, hollow outer shadow (d > 0)
//   - Zero-blur pure translucent fallback path when glass_strength <= 0.001 (F12 HUD & Mica menus)

cbuffer SdfPassUniforms : register(b0) {
    float2 viewport_size;
    float2 inv_viewport_size;
    float  dpi_scale;
    float  is_hdr_scrgb;
    float  paper_white_scrgb;
    float  _pad0;
};

struct SdfPrimitiveGpu {
    float4 rect;            // x, y, w, h in physical pixels
    float4 params0;         // corner_radius, squircle_n, border_width, shadow_sigma
    float4 params1;         // shadow_alpha, glass_strength, refraction_px, dispersion_px
    float4 params2;         // specular_alpha, noise_alpha, 0, 0
    uint4  colors;          // fill_argb8, border_argb8, 0, 0
    float4 clip_rect;       // x0, y0, x1, y1 (disabled when x1 <= x0 || y1 <= y0)
};

StructuredBuffer<SdfPrimitiveGpu> b_prims     : register(t0);
Texture2D<float4>                 t_bg_blur   : register(t1);
Texture2D<float>                  t_luma_grid : register(t2);
SamplerState                      s_linear    : register(s0);

struct VSOut {
    float4 pos       : SV_Position;
    float2 px_pos    : TEXCOORD0;
    nointerpolation uint inst_id : TEXCOORD1;
};

static const float2 kQuadCorners[6] = {
    float2(0.0f, 0.0f), float2(1.0f, 0.0f), float2(0.0f, 1.0f),
    float2(1.0f, 0.0f), float2(1.0f, 1.0f), float2(0.0f, 1.0f)
};

VSOut VSMain(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    SdfPrimitiveGpu p = b_prims[iid];
    float pad = ceil(max(p.params0.w * 3.0f, 0.0f) + max(p.params0.z, 0.0f) + 2.0f);
    float2 c = kQuadCorners[vid];
    float2 px = p.rect.xy - pad + c * (p.rect.zw + pad * 2.0f);

    VSOut o;
    o.px_pos = px;
    o.inst_id = iid;
    float2 ndc = float2(
        (px.x * inv_viewport_size.x) * 2.0f - 1.0f,
        1.0f - (px.y * inv_viewport_size.y) * 2.0f);
    o.pos = float4(ndc, 0.0f, 1.0f);
    return o;
}

float4 UnpackArgb8(uint argb) {
    float a = float((argb >> 24u) & 0xFFu) * (1.0f / 255.0f);
    float r = float((argb >> 16u) & 0xFFu) * (1.0f / 255.0f);
    float g = float((argb >> 8u)  & 0xFFu) * (1.0f / 255.0f);
    float b = float(argb & 0xFFu)          * (1.0f / 255.0f);
    return float4(r, g, b, a);
}

// Continuous-curvature Squircle SDF + analytic gradient normal.
// Returns float3(distance, normal.x, normal.y).
float3 SdfSquircleAndNormal(float2 p, float2 half_size, float radius, float n_exp) {
    float r = clamp(radius, 0.0f, min(half_size.x, half_size.y));
    float2 sgn = float2(p.x < 0.0f ? -1.0f : 1.0f, p.y < 0.0f ? -1.0f : 1.0f);
    float2 ap = abs(p);
    float2 inner = max(half_size - r, 0.0f);
    float2 q = ap - inner;

    if (r <= 0.5f) {
        float2 d_box = ap - half_size;
        float outside = length(max(d_box, 0.0f));
        float inside = min(max(d_box.x, d_box.y), 0.0f);
        float d = outside + inside;
        float2 g = (d > 0.0f)
                       ? normalize(max(d_box, 0.0f) + 1e-6f)
                       : ((d_box.x > d_box.y) ? float2(1.0f, 0.0f) : float2(0.0f, 1.0f));
        return float3(d, g * sgn);
    }

    if (q.x > 0.0f && q.y > 0.0f) {
        float n = clamp(n_exp, 2.0f, 6.0f);
        float2 qn = max(q, 1e-5f);
        float xn = pow(qn.x, n);
        float yn = pow(qn.y, n);
        float sum = xn + yn;
        float lp = pow(sum, 1.0f / n);
        float d = lp - r;
        float2 grad = float2(pow(qn.x, n - 1.0f), pow(qn.y, n - 1.0f));
        float2 nrm = normalize(grad + 1e-6f) * sgn;
        return float3(d, nrm);
    }

    float d = max(q.x, q.y) - r;
    float2 g = (q.x >= q.y) ? float2(1.0f, 0.0f) : float2(0.0f, 1.0f);
    return float3(d, g * sgn);
}

float InterleavedGradientNoise(float2 px) {
    float3 magic = float3(0.06711056f, 0.00583715f, 52.9829189f);
    return frac(magic.z * frac(dot(px, magic.xy))) - 0.5f;
}

float3 ApplyVibrancy(float3 rgb, float sat_boost) {
    float luma = dot(rgb, float3(0.2126f, 0.7152f, 0.0722f));
    return saturate(lerp(luma.xxx, rgb, sat_boost));
}

float3 SrgbToScRgbIfNeeded(float3 srgb) {
    if (is_hdr_scrgb < 0.5f) return srgb;
    float3 lo = srgb / 12.92f;
    float3 hi = pow(max((srgb + 0.055f) / 1.055f, 0.0f), 2.4f);
    float3 lin = (srgb <= 0.04045f) ? lo : hi;
    return lin * paper_white_scrgb;
}

float4 PSMain(VSOut inp) : SV_Target {
    SdfPrimitiveGpu p = b_prims[inp.inst_id];

    // Optional scissor clip rect
    if (p.clip_rect.z > p.clip_rect.x && p.clip_rect.w > p.clip_rect.y) {
        if (inp.px_pos.x < p.clip_rect.x || inp.px_pos.x > p.clip_rect.z ||
            inp.px_pos.y < p.clip_rect.y || inp.px_pos.y > p.clip_rect.w) {
            discard;
        }
    }

    float2 half_size = p.rect.zw * 0.5f;
    float2 center = p.rect.xy + half_size;
    float2 local_p = inp.px_pos - center;

    float3 sdf_n = SdfSquircleAndNormal(local_p, half_size, p.params0.x, p.params0.y);
    float d = sdf_n.x;
    float2 nrm = sdf_n.yz;

    float fill_cov = saturate(0.5f - d);
    float border_w = max(p.params0.z, 0.0f);
    float shadow_sigma = max(p.params0.w, 0.0f);
    float shadow_alpha = saturate(p.params1.x);
    float glass_strength = saturate(p.params1.y);

    float4 fill_col = UnpackArgb8(p.colors.x);
    float4 border_col = UnpackArgb8(p.colors.y);

    // Hollow outer shadow strictly outside shape (d > 0) so it never bleeds into translucent interior.
    float outer_shadow_a = 0.0f;
    if (d > 0.0f && shadow_sigma > 0.25f && shadow_alpha > 0.001f) {
        float x = d / shadow_sigma;
        outer_shadow_a = shadow_alpha * exp(-0.5f * x * x) * (1.0f - fill_cov);
    }

    float3 body_rgb = fill_col.rgb;
    float  body_a   = fill_col.a;

    if (glass_strength > 0.001f && fill_cov > 0.001f) {
        float2 uv = inp.px_pos * inv_viewport_size;
        float min_half = max(min(half_size.x, half_size.y), 1.0f);
        float bevel_w = max(0.28f * min_half, 4.0f * dpi_scale);
        float t = saturate(-d / bevel_w);
        float s = pow(1.0f - t, 2.5f);

        float3 bg_rgb;
        if (t < 0.999f) {
            float refr_px = p.params1.z * glass_strength;
            float disp_px = p.params1.w * glass_strength;
            float2 base_off = -nrm * refr_px * inv_viewport_size * s;
            if (disp_px > 0.05f) {
                float2 d_off = -nrm * disp_px * inv_viewport_size * s;
                float r = t_bg_blur.Sample(s_linear, saturate(uv + base_off + d_off)).r;
                float g = t_bg_blur.Sample(s_linear, saturate(uv + base_off)).g;
                float b = t_bg_blur.Sample(s_linear, saturate(uv + base_off - d_off)).b;
                bg_rgb = float3(r, g, b);
            } else {
                bg_rgb = t_bg_blur.Sample(s_linear, saturate(uv + base_off)).rgb;
            }
        } else {
            // Flat interior: single sample for zero text ghosting and minimum bandwidth.
            bg_rgb = t_bg_blur.Sample(s_linear, saturate(uv)).rgb;
        }

        // Photo luminance-adaptive vibrancy (1.35x) + subtle dark/bright balance via 1/32 LumaGridTex.
        float local_luma = t_luma_grid.Sample(s_linear, saturate(uv));
        bg_rgb = ApplyVibrancy(bg_rgb, 1.35f);
        float adapt_lift = lerp(0.06f, -0.05f, local_luma);
        bg_rgb = saturate(bg_rgb + adapt_lift);

        // Blend tint over refracted backdrop.
        float tint_a = fill_col.a;
        body_rgb = lerp(bg_rgb, fill_col.rgb, tint_a);

        // Directional Fresnel rim specular highlight (top-left light source).
        float spec_alpha = p.params2.x * glass_strength;
        if (spec_alpha > 0.001f && t < 0.999f) {
            float2 light_dir = normalize(float2(-0.6f, -0.8f));
            float dir_factor = 0.55f + 0.45f * saturate(dot(nrm, light_dir));
            float fresnel = pow(1.0f - t, 3.0f) * dir_factor;
            body_rgb = saturate(body_rgb + fresnel * spec_alpha);
        }

        // Subtle procedural micro-grain to eliminate 8-bit banding.
        float noise_a = p.params2.y * glass_strength;
        if (noise_a > 0.0001f) {
            body_rgb = saturate(body_rgb + InterleavedGradientNoise(inp.px_pos) * noise_a);
        }
        body_a = 1.0f;
    }

    // Crisp analytic inner border
    if (border_w > 0.05f && border_col.a > 0.001f && fill_cov > 0.001f) {
        float inner_cov = saturate(0.5f - (d + border_w));
        float ring = saturate(fill_cov - inner_cov);
        float ba = border_col.a * ring;
        body_rgb = lerp(body_rgb, border_col.rgb, ba);
        body_a = max(body_a, ba);
    }

    // Composite premultiplied interior over hollow outer shadow.
    float3 out_premul_rgb = SrgbToScRgbIfNeeded(body_rgb) * (body_a * fill_cov);
    float  out_a = body_a * fill_cov;
    out_a = out_a + outer_shadow_a * (1.0f - out_a);
    return float4(out_premul_rgb, saturate(out_a));
}
