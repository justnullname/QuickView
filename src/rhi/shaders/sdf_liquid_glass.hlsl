// QuickView v7.0 - Pass 2: Instanced Analytic SDF Liquid Glass
//
// Optical model attribution:
//   - G3 continuous corners, C3 smooth-min fusion, spherical lens bevel refraction,
//     vibrancy boost, press ripple, directional specular + counter-lobe + sheen,
//     and downward-offset hollow outer shadow adapted from:
//       wynter-yaxley/atrium-desktop (MIT License)
//   - Rim-soft 3-tap normal anti-aliasing, medial-axis seam suppression (axisFade),
//     and subtle outer contour separation adapted from:
//       shayann07/liquidglass (Apache-2.0 License)

cbuffer SdfPassUniforms : register(b0) {
    float2 viewport_size;
    float2 inv_viewport_size;
    float  dpi_scale;
    float  is_hdr_scrgb;
    float  paper_white_scrgb;
    uint   base_instance;
};

struct SdfPrimitiveGpu {
    float4 rect;            // x, y, w, h in physical pixels
    float4 params0;         // corner_radius, squircle_n, border_width, shadow_sigma
    float4 params1;         // shadow_alpha, glass_strength, refraction_px, dispersion_px
    float4 params2;         // specular_alpha, noise_alpha, smin_k, partner_corner_radius
    float4 params3;         // blur_mix, edge_width_px, ripple_radius_px, ripple_strength
    uint4  colors;          // fill_argb8, border_argb8, asuint(ripple_cx), asuint(ripple_cy)
    float4 clip_rect;       // x0, y0, x1, y1 (disabled when x1 <= x0 || y1 <= y0)
    float4 partner_rect;    // x, y, w, h of optional C3 smooth-min partner capsule/droplet
};

StructuredBuffer<SdfPrimitiveGpu> b_prims     : register(t0);
Texture2D<float4>                 t_bg_wide   : register(t1); // 1/4-res Dual Kawase blur (BgBlurTex)
Texture2D<float2>                 t_luma_grid : register(t2); // 1/16 low-frequency backdrop (luma, alpha)
Texture2D<float4>                 t_scene     : register(t3); // Sharp backdrop copy (SceneTex)
Texture2D<float4>                 t_bg_cloud  : register(t4); // 1/16-res silky Dual Kawase color cloud (BgCloudTex)
SamplerState                      s_linear    : register(s0);

struct VSOut {
    float4 pos                          : SV_Position;
    float2 px_pos                       : TEXCOORD0;
    nointerpolation uint   inst_id      : TEXCOORD1;
    nointerpolation float4 corner_profs : TEXCOORD2; // xy = primary (reach, a), zw = partner (reach, a)
    nointerpolation float2 la_container : TEXCOORD3; // hoisted 3-tap container luma average (luma, alpha)
};

static const float2 kQuadCorners[6] = {
    float2(0.0f, 0.0f), float2(1.0f, 0.0f), float2(0.0f, 1.0f),
    float2(1.0f, 0.0f), float2(1.0f, 1.0f), float2(0.0f, 1.0f)
};

// Atrium G3 continuous-curvature corner profile (k = dk/ds = 0 at straight joins).
float2 CornerProfileG3(float2 b, float r) {
    r = clamp(r, 0.0f, min(b.x, b.y));
    float reach = min(r * 1.6f, min(b.x, b.y));
    float v = 1.0f - 0.2928932188f * r / max(reach, 1e-6f);
    float v2 = v * v;
    float a = (abs(b.x - b.y) < 0.25f && abs(r - b.x) < 0.25f)
                  ? 0.0f
                  : max(0.02f, (2.0f * v2 * v2 - v2) / max(1.0f - v2, 1e-6f));
    return float2(reach, a);
}

VSOut VSMain(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
    uint idx = base_instance + iid;
    SdfPrimitiveGpu p = b_prims[idx];
    float sh_sig = max(p.params0.w, 0.0f);
    bool  has_shadow = (sh_sig > 0.25f && saturate(p.params1.x) > 0.001f);
    float sh_off = has_shadow ? max(sh_sig * 0.55f, 3.5f * dpi_scale) : 0.0f;
    float base_pad = ceil(max(p.params0.z, 0.0f) + 4.0f * dpi_scale);
    float2 min_xy = p.rect.xy;
    float2 max_xy = p.rect.xy + p.rect.zw;
    bool has_partner = (p.params2.z > 0.01f && p.partner_rect.z > 0.5f && p.partner_rect.w > 0.5f);
    if (has_partner) {
        min_xy = min(min_xy, p.partner_rect.xy);
        max_xy = max(max_xy, p.partner_rect.xy + p.partner_rect.zw);
        base_pad += ceil(p.params2.z * 0.5f);
    }
    // Directional shadow padding: shadow only renders downward, so omit shadow expansion on the top
    // edge and omit vertical sh_off on side edges while keeping smin_k partner padding on all sides.
    float pad_top = base_pad;
    float pad_side = base_pad + (has_shadow ? ceil(sh_sig * 3.0f) : 0.0f);
    float pad_bottom = base_pad + (has_shadow ? ceil(sh_sig * 3.0f + sh_off) : 0.0f);
    float2 quad_min = min_xy - float2(pad_side, pad_top);
    float2 quad_max = max_xy + float2(pad_side, pad_bottom);
    float2 c = kQuadCorners[vid];
    float2 px = quad_min + c * (quad_max - quad_min);

    float n_exp = abs(p.params0.y);
    float2 prof1 = (n_exp > 2.05f) ? CornerProfileG3(p.rect.zw * 0.5f, p.params0.x) : float2(0.0f, 0.0f);
    float2 prof2 = (n_exp > 2.05f && has_partner)
                       ? CornerProfileG3(p.partner_rect.zw * 0.5f, p.params2.w)
                       : float2(0.0f, 0.0f);

    float2 la_container = float2(0.0f, 0.0f);
    if (saturate(p.params1.y) > 0.001f && p.params0.y >= 0.0f) {
        float cy_uv = saturate((p.rect.y + p.rect.w * 0.5f) * inv_viewport_size.y);
        float u0 = saturate((p.rect.x + p.rect.z * 0.20f) * inv_viewport_size.x);
        float u1 = saturate((p.rect.x + p.rect.z * 0.50f) * inv_viewport_size.x);
        float u2 = saturate((p.rect.x + p.rect.z * 0.80f) * inv_viewport_size.x);
        la_container = (t_luma_grid.SampleLevel(s_linear, float2(u0, cy_uv), 0.0f) +
                        t_luma_grid.SampleLevel(s_linear, float2(u1, cy_uv), 0.0f) +
                        t_luma_grid.SampleLevel(s_linear, float2(u2, cy_uv), 0.0f)) * (1.0f / 3.0f);
    }

    VSOut o;
    o.px_pos = px;
    o.inst_id = idx;
    o.corner_profs = float4(prof1, prof2);
    o.la_container = la_container;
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

float SdCornerG3(float2 q, float r, float a) {
    if (min(q.x, q.y) <= 0.0f) return max(q.x, q.y) - r;
    if (r <= 0.5f) return length(q);
    float n = length(q);
    float2 v = float2(1.0f, 0.0f);
    float2 deriv = float2(1.0f, 0.0f);
    [unroll] for (int i = 0; i < 2; ++i) {
        v = q / max(n, 1e-5f);
        float2 v2 = v * v;
        float2 den = a + (1.0f - a) * v2;
        float2 f = (v2 * v2) / max(den, 1e-6f);
        deriv = 2.0f * v * v2 * (2.0f * a + (1.0f - a) * v2) / max(den * den, 1e-6f);
        n *= 1.0f + (f.x + f.y - 1.0f) / max(dot(v, deriv), 1e-5f);
    }
    return (n - r) * dot(v, deriv) / max(length(deriv), 1e-5f);
}

float SdfRoundedBox(float2 p, float2 half_size, float radius, float n_exp, float2 prof_g3) {
    float r = clamp(radius, 0.0f, min(half_size.x, half_size.y));
    float2 ap = abs(p);
    if (r <= 0.5f) {
        float2 d_box = ap - half_size;
        return length(max(d_box, 0.0f)) + min(max(d_box.x, d_box.y), 0.0f);
    }
    if (n_exp > 2.05f) {
        float2 q = ap - half_size + prof_g3.x;
        return SdCornerG3(q, prof_g3.x, prof_g3.y);
    }
    float2 inner = max(half_size - r, 0.0f);
    float2 q = ap - inner;
    if (q.x > 0.0f && q.y > 0.0f) {
        return length(q) - r;
    }
    return max(q.x, q.y) - r;
}

// Atrium C3 smooth minimum: zero curvature discontinuity at blend boundaries.
float SminC3(float a, float b, float k) {
    if (a - b <= -k) return a;
    if (a - b >=  k) return b;
    float x = (a - b) / k;
    float x2 = x * x;
    float poly = (8.0f + x2 * (3.0f + x2 * (13.0f + x2 * (-11.0f + 3.0f * x2)))) * (1.0f / 32.0f);
    return (a + b) * 0.5f - k * poly;
}

float SdfScene(float2 px, SdfPrimitiveGpu p, float4 corner_profs) {
    float2 half_size = p.rect.zw * 0.5f;
    float2 center = p.rect.xy + half_size;
    float n_exp = abs(p.params0.y);
    float d = SdfRoundedBox(px - center, half_size, p.params0.x, n_exp, corner_profs.xy);
    float smin_k = p.params2.z;
    if (smin_k > 0.01f && p.partner_rect.z > 0.5f && p.partner_rect.w > 0.5f) {
        float2 p2_half = p.partner_rect.zw * 0.5f;
        float2 p2_center = p.partner_rect.xy + p2_half;
        float d2 = SdfRoundedBox(px - p2_center, p2_half, p.params2.w, n_exp, corner_profs.zw);
        d = SminC3(d, d2, smin_k);
    }
    return d;
}

float4 SampleSharpRimSoft(float2 px_coord, float2 nrm, float soften_px) {
    float2 uv0 = saturate(px_coord * inv_viewport_size);
    float4 c0 = t_scene.SampleLevel(s_linear, uv0, 0.0f);
    if (soften_px <= 0.15f) {
        return c0;
    }
    float2 sm = nrm * soften_px * inv_viewport_size;
    return (c0 +
            t_scene.SampleLevel(s_linear, saturate(uv0 - sm), 0.0f) +
            t_scene.SampleLevel(s_linear, saturate(uv0 + sm), 0.0f)) * (1.0f / 3.0f);
}

float InterleavedGradientNoise(float2 px) {
    float3 magic = float3(0.06711056f, 0.00583715f, 52.9829189f);
    return frac(magic.z * frac(dot(px, magic.xy))) - 0.5f;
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

    if (p.clip_rect.z > p.clip_rect.x && p.clip_rect.w > p.clip_rect.y) {
        if (inp.px_pos.x < p.clip_rect.x || inp.px_pos.x > p.clip_rect.z ||
            inp.px_pos.y < p.clip_rect.y || inp.px_pos.y > p.clip_rect.w) {
            discard;
        }
    }

    // Analytic non-box SDF primitives multiplexed via negative smin_k (zero struct/batcher changes).
    if (p.params2.z < -0.5f) {
        float4 a_fill = UnpackArgb8(p.colors.x);
        if (p.params2.z > -1.5f) {
            // Mode smin_k == -1.0f: analytic radial ring-sector wedge + glowing outer rim accent arc.
            float4 a_rim = UnpackArgb8(p.colors.y);
            float2 w_center = p.rect.xy + p.rect.zw * 0.5f;
            float outer_r = p.params0.x;
            float inner_r = p.params2.w;
            float ca = p.partner_rect.x;
            float ha = p.partner_rect.y;
            float rim_w = p.partner_rect.z;
            float arc_inset = p.partner_rect.w;
            float2 v = inp.px_pos - w_center;
            float r = length(v);
            float ang = (r > 1e-4f) ? atan2(v.y, v.x) : ca;
            float da = abs(atan2(sin(ang - ca), cos(ang - ca)));
            float d_ang = (da - ha) * max(r, 1.0f);
            float d_ring = max(inner_r - r, r - outer_r);
            float wedge_cov = saturate(0.5f - max(d_ring, d_ang));
            float rad_t = saturate((r - inner_r) / max(outer_r - inner_r, 1.0f));
            float fill_a = saturate(a_fill.a * lerp(0.76f, 1.18f, rad_t)) * wedge_cov;
            float d_arc_ang = (da - max(ha - arc_inset, 0.0f)) * max(r, 1.0f);
            float d_arc_r = max((outer_r - rim_w) - r, r - outer_r);
            float arc_cov = (rim_w > 0.1f) ? saturate(0.5f - max(d_arc_r, d_arc_ang)) : 0.0f;
            float rim_a = a_rim.a * arc_cov;
            float out_a = rim_a + fill_a * (1.0f - rim_a);
            if (out_a <= 0.0005f) discard;
            float3 out_rgb = (a_rim.rgb * rim_a + a_fill.rgb * fill_a * (1.0f - rim_a)) / out_a;
            return float4(SrgbToScRgbIfNeeded(out_rgb) * out_a, saturate(out_a));
        }
        if (p.params2.z > -2.5f) {
            // Mode smin_k == -2.0f: analytic anti-aliased line segment.
            float2 seg_a = p.partner_rect.xy;
            float2 seg_b = p.partner_rect.zw;
            float hw = max(p.params0.z * 0.5f, 0.5f);
            float2 pa = inp.px_pos - seg_a;
            float2 ba = seg_b - seg_a;
            float h = saturate(dot(pa, ba) / max(dot(ba, ba), 1e-6f));
            float cov = saturate(0.5f - (length(pa - ba * h) - hw));
            float out_a = a_fill.a * cov;
            if (out_a <= 0.0005f) discard;
            return float4(SrgbToScRgbIfNeeded(a_fill.rgb) * out_a, saturate(out_a));
        }
        // Mode smin_k <= -2.5f (-3.0f): lightweight polynomial neon tube glow
        // (zero sqrt/exp/pow/smoothstep/texture taps; C1 smooth falloff + subtle white-hot core).
        float2 g_half = max(p.rect.zw * 0.5f, 1.0f);
        float2 g_rel = (inp.px_pos - (p.rect.xy + g_half)) / g_half;
        float t = saturate(1.0f - dot(g_rel, g_rel));
        float glow = t * t;
        float out_a = a_fill.a * glow;
        if (out_a <= 0.0005f) discard;
        float3 neon_rgb = lerp(a_fill.rgb, float3(1.0f, 1.0f, 1.0f), glow * glow * 0.14f);
        return float4(SrgbToScRgbIfNeeded(neon_rgb) * out_a, out_a);
    }

    // Fast early-out for axis-aligned unrounded solid rects (dimmers, 1px dividers, hairlines).
    if (p.params0.x <= 0.5f && p.params0.z <= 0.05f && p.params0.w <= 0.25f &&
        p.params1.y <= 0.001f && p.params2.z <= 0.01f) {
        float2 hs_f = p.rect.zw * 0.5f;
        float2 db_f = abs(inp.px_pos - (p.rect.xy + hs_f)) - hs_f;
        float cov_f = saturate(0.5f - max(db_f.x, db_f.y));
        float4 fc_f = UnpackArgb8(p.colors.x);
        float oa_f = fc_f.a * cov_f;
        if (oa_f <= 0.0005f) discard;
        return float4(SrgbToScRgbIfNeeded(fc_f.rgb) * oa_f, saturate(oa_f));
    }

    float d = SdfScene(inp.px_pos, p, inp.corner_profs);
    float fill_cov = saturate(0.5f - d);
    float border_w = max(p.params0.z, 0.0f);
    float shadow_sigma = max(p.params0.w, 0.0f);
    float shadow_alpha = saturate(p.params1.x);
    float glass_strength = saturate(p.params1.y);

    float4 fill_col = UnpackArgb8(p.colors.x);
    float4 border_col = UnpackArgb8(p.colors.y);

    float2 half_size = p.rect.zw * 0.5f;
    float2 center = p.rect.xy + half_size;

    // Downward-offset hollow outer shadow strictly below/outside shape (zero top dark fog).
    // On ultra-bright backdrops (luma > 0.72), smoothly attenuate shadow by ~35% to eliminate muddy dark halos on white images.
    float outer_shadow_a = 0.0f;
    if (d > 0.0f && shadow_sigma > 0.25f && shadow_alpha > 0.001f) {
        float bottom_mask = smoothstep(-0.35f, 0.25f, (inp.px_pos.y - center.y) / max(half_size.y, 1.0f));
        if (bottom_mask > 0.001f) {
            float sh_off_y = max(shadow_sigma * 0.55f, 3.5f * dpi_scale);
            float d_sh = SdfScene(inp.px_pos - float2(0.0f, sh_off_y), p, inp.corner_profs);
            float dist = max(d_sh, 0.0f) / shadow_sigma;
            float sh_atten = 1.0f;
            if (glass_strength > 0.001f) {
                float2 sh_luma = t_luma_grid.SampleLevel(s_linear, saturate(inp.px_pos * inv_viewport_size), 0.0f);
                float bright_sh_t = smoothstep(0.72f, 0.96f, sh_luma.x) * smoothstep(0.35f, 0.80f, sh_luma.y);
                sh_atten = lerp(1.0f, 0.65f, bright_sh_t);
            }
            outer_shadow_a = shadow_alpha * sh_atten * exp(-dist * (0.95f + 0.35f * dist)) * bottom_mask * (1.0f - fill_cov);
        }
    }

    // Subtle 1px outer contour for crisp glass silhouette on pure white backdrops.
    float outer_contour_a = 0.0f;
    if (glass_strength > 0.001f && d > -0.25f && d < 1.15f) {
        float fill_luma_c = dot(fill_col.rgb, float3(0.2126f, 0.7152f, 0.0722f));
        float contour_w = (fill_luma_c >= 0.50f) ? 0.16f : 0.11f;
        float band = saturate(1.0f - abs(d - 0.30f) / 0.85f);
        outer_contour_a = band * contour_w * glass_strength * (1.0f - fill_cov);
    }

    float3 body_rgb = fill_col.rgb;
    float  body_a   = fill_col.a;

    if (glass_strength > 0.001f && fill_cov > 0.001f) {
        float min_half = max(min(half_size.x, half_size.y), 1.0f);
        // Geometry-adaptive proportion clamp: edge_width <= min_half * 0.45 and refraction <= min_half * 0.65
        // so arbitrary-size popups/menus/buttons never encroach on their center text/icon zone.
        float max_edge = max(min_half * 0.45f, 1.0f);
        float default_edge = clamp(min_half * 0.42f, min(3.0f * dpi_scale, max_edge), min(14.0f * dpi_scale, max_edge));
        float edge_w = (p.params3.y > 0.5f)
                           ? clamp(p.params3.y, min(2.0f * dpi_scale, max_edge), max_edge)
                           : default_edge;

        float depth = max(-d, 0.0f);
        float t = saturate(1.0f - depth / edge_w); // 1 at rim, 0 at inner edge of bevel

        // Wide-step central difference normal + medial-axis seam suppression (axisFade).
        // Skip all 4 SDF normal taps on flat interior pixels beyond the bevel + rim highlight band.
        float2 nrm = float2(0.0f, -1.0f);
        float axis_fade = 0.0f;
        if (depth < max(edge_w * 1.35f, 1.6f * dpi_scale)) {
            float eps = clamp(edge_w * 0.22f, 1.0f, 8.0f);
            float2 g = float2(
                SdfScene(inp.px_pos + float2(eps, 0.0f), p, inp.corner_profs) - SdfScene(inp.px_pos - float2(eps, 0.0f), p, inp.corner_profs),
                SdfScene(inp.px_pos + float2(0.0f, eps), p, inp.corner_profs) - SdfScene(inp.px_pos - float2(0.0f, eps), p, inp.corner_profs));
            float g_len = length(g);
            nrm = g / max(g_len, 1e-5f);
            axis_fade = smoothstep(0.15f, 0.80f, g_len / (2.0f * eps));
        }

        // Atrium spherical lens cross-section + omnidirectional dome bend + subtle convex pull:
        // Strictly zero shift in center flat zone (t == 0) so text/icons stay distortion-free.
        float eff_refr = min(max(p.params1.z, 0.0f), min_half * 0.65f);
        float profile = 1.0f - sqrt(saturate(1.0f - t * t));
        float depth_fade = smoothstep(0.0f, 1.25f, depth) * axis_fade;
        float shift = eff_refr * profile * depth_fade;
        float2 lens_dir = nrm;
        float2 off_px = float2(0.0f, 0.0f);
        if (t > 0.001f && eff_refr > 0.001f) {
            float2 rel = inp.px_pos - center;
            float2 rad_raw = rel / max(half_size, 1.0f);
            float  rad_len = length(rad_raw);
            float2 rad_dir = (rad_len > 1e-4f) ? (rad_raw / rad_len) : nrm;
            float2 mix_dir = lerp(nrm, rad_dir, 0.42f);
            float  mix_len = length(mix_dir);
            lens_dir = (mix_len > 1e-4f) ? (mix_dir / mix_len) : nrm;

            float refr_scale = saturate(eff_refr / max(12.0f * dpi_scale, 1.0f));
            float2 convex_pull = -rel * (0.08f * refr_scale * sin(t * 3.14159265f)) * depth_fade;
            off_px = -lens_dir * shift + convex_pull;
        }

        // Optional press ripple (Atrium model): radial refractive wave + gentle inner dent.
        float ripple_ring = 0.0f;
        float ripple_str = saturate(p.params3.w);
        if (ripple_str > 0.001f) {
            float2 r_center = float2(asfloat(p.colors.z), asfloat(p.colors.w));
            float2 dv = inp.px_pos - r_center;
            float dl = length(dv);
            float r_rad = max(p.params3.z, 1.0f);
            float rw = max(r_rad * 0.30f, 5.0f * dpi_scale);
            float rx = (dl - r_rad) / rw;
            ripple_ring = exp(-rx * rx) * ripple_str;
            float2 rdir = (dl > 1e-3f) ? (dv / dl) : float2(0.0f, 0.0f);
            off_px += rdir * ripple_ring * (4.0f * dpi_scale + max(p.params1.z, 0.0f) * 0.25f);
            off_px -= dv * 0.045f * ripple_str * saturate(1.0f - dl / r_rad);
        }

        // Center zone (t <= 0.001 and no ripple): single sample, zero chromatic dispersion.
        float disp_frac = clamp(p.params1.w, 0.0f, 0.14f);
        float d_shift = disp_frac * shift * t;
        float raw_blur_mix = p.params3.x;
        float blur_mix = saturate(raw_blur_mix);
        float cloud_t = saturate(raw_blur_mix - 1.0f);
        float eff_blur_mix = blur_mix * (1.0f - 0.65f * t * t);
        float eff_cloud_t = cloud_t * (1.0f - 0.35f * t * t);
        float wide_weight = max(eff_blur_mix, eff_cloud_t);
        float rim_soft = (t > 0.01f) ? (0.85f * dpi_scale * profile) : 0.0f;

        float4 sharp_s = float4(0.0f, 0.0f, 0.0f, 0.0f);
        if (wide_weight < 0.995f) {
            if (d_shift > 0.15f) {
                float4 s_g = SampleSharpRimSoft(inp.px_pos + off_px, lens_dir, rim_soft);
                float  s_r = SampleSharpRimSoft(inp.px_pos + off_px * (1.0f + disp_frac), lens_dir, rim_soft).r;
                float  s_b = SampleSharpRimSoft(inp.px_pos + off_px * (1.0f - disp_frac), lens_dir, rim_soft).b;
                sharp_s = float4(s_r, s_g.g, s_b, s_g.a);
            } else {
                sharp_s = SampleSharpRimSoft(inp.px_pos + off_px, lens_dir, rim_soft);
            }
        }

        float4 bg_sample = sharp_s;
        if (wide_weight > 0.005f) {
            float2 bg_uv = saturate((inp.px_pos + off_px) * inv_viewport_size);
            float4 wide_s;
            if (eff_cloud_t >= 0.995f) {
                wide_s = t_bg_cloud.SampleLevel(s_linear, bg_uv, 0.0f);
            } else if (eff_cloud_t <= 0.005f) {
                wide_s = t_bg_wide.SampleLevel(s_linear, bg_uv, 0.0f);
            } else {
                float4 blur_s = t_bg_wide.SampleLevel(s_linear, bg_uv, 0.0f);
                float4 cloud_s = t_bg_cloud.SampleLevel(s_linear, bg_uv, 0.0f);
                wide_s = lerp(blur_s, cloud_s, eff_cloud_t);
            }
            bg_sample = (wide_weight >= 0.995f) ? wide_s : lerp(sharp_s, wide_s, wide_weight);
        }

        // Transparent/Mica canvas protection: never treat RGBA(0,0,0,0) as opaque solid black!
        float bg_a = saturate(bg_sample.a);
        float3 bg_rgb = (bg_a > 0.01f) ? saturate(bg_sample.rgb / max(bg_a, 0.01f)) : float3(0.0f, 0.0f, 0.0f);

        float fill_luma = dot(fill_col.rgb, float3(0.2126f, 0.7152f, 0.0722f));
        bool is_dark_glass = (fill_luma < 0.50f);
        bool is_droplet = (p.params3.x < 0.12f);
        bool ambient_dimmer = (p.params0.y >= 0.0f);

        // Vibrancy boost (Atrium + iOS luminous cloud boost): keeps refracted & melted hues rich.
        float bg_luma = dot(bg_rgb, float3(0.2126f, 0.7152f, 0.0722f));
        float sat_boost = lerp(1.18f, is_dark_glass ? 1.72f : 1.55f, cloud_t);
        bg_rgb = saturate(lerp(bg_luma.xxx, bg_rgb, sat_boost) * lerp(1.04f, 1.06f, cloud_t));

        // iOS luminous tone compression for large ambient cloud surfaces (replaces muddy dark paint).
        if (cloud_t > 0.005f) {
            if (is_dark_glass) {
                float l = max(dot(bg_rgb, float3(0.2126f, 0.7152f, 0.0722f)), 1e-4f);
                float l_comp = (l / (1.0f + 1.15f * l)) * 0.92f;
                float3 cloud_rgb = bg_rgb * (l_comp / l) +
                                   float3(0.032f, 0.036f, 0.048f) * (1.0f - saturate(l * 2.5f));
                bg_rgb = lerp(bg_rgb, saturate(cloud_rgb), cloud_t);
            } else {
                float3 pastel = lerp(float3(0.84f, 0.87f, 0.92f), bg_rgb, 0.48f);
                float lum_post = dot(bg_rgb, float3(0.2126f, 0.7152f, 0.0722f));
                bg_rgb = lerp(bg_rgb, saturate(pastel), cloud_t * (1.0f - 0.35f * smoothstep(0.55f, 0.95f, lum_post)));
            }
        }

        // Symmetric Dark/Light theme optical adaptation via 50% container average + 50% local LumaGrid blend:
        // Balances container-wide unity with strong local contrast readability on busy / split-tone photos.
        float spec_boost = 1.0f;
        if (ambient_dimmer) {
            float2 la = inp.la_container;
            if (eff_cloud_t < 0.995f || depth < max(edge_w * 1.35f, 1.6f * dpi_scale)) {
                float2 la_local = t_luma_grid.SampleLevel(s_linear, saturate(inp.px_pos * inv_viewport_size), 0.0f);
                la = lerp(inp.la_container, la_local, 0.50f);
            }
            if (is_dark_glass) {
                float bright_t = smoothstep(0.52f, 0.98f, la.x) * smoothstep(0.45f, 0.85f, la.y);
                float dim_factor = lerp(1.0f, 0.63f, bright_t);
                bg_rgb *= lerp(dim_factor, 1.0f, cloud_t);
                if (is_droplet) {
                    bg_rgb = saturate(bg_rgb + 0.085f);
                    spec_boost = 1.0f + 0.25f * bright_t;
                } else {
                    spec_boost = 1.0f + 0.35f * bright_t;
                }
            } else {
                float dark_t = (1.0f - smoothstep(0.05f, 0.45f, la.x)) * smoothstep(0.35f, 0.80f, la.y);
                bg_rgb = lerp(bg_rgb, float3(0.84f, 0.86f, 0.90f), 0.78f * dark_t * (1.0f - cloud_t));
                if (is_droplet) {
                    bg_rgb = saturate(bg_rgb + lerp(-0.035f, 0.06f, dark_t));
                }
            }
        }

        // Light, crystal-clear tint (zero 0.76 opaque black smoke).
        float tint_mix = fill_col.a;
        float3 opaque_rgb = lerp(bg_rgb, fill_col.rgb, tint_mix);

        // 3-layer physical optical specular (rimLine + bevelGlow/Fresnel + topSheen).
        float spec_alpha = p.params2.x * glass_strength * spec_boost;
        float3 spec_add = float3(0.0f, 0.0f, 0.0f);
        if (spec_alpha > 0.001f) {
            float2 light_dir = normalize(float2(-0.55f, -0.83f));
            float lit = saturate(dot(nrm, light_dir));
            float back = saturate(dot(nrm, -light_dir));

            float rim_line = (1.0f - smoothstep(0.0f, 1.6f * dpi_scale, depth)) * axis_fade;
            float glow_t = saturate(1.0f - depth / max(edge_w * 1.35f, 1.0f));
            float bevel_glow = glow_t * glow_t * axis_fade;
            float sheen = saturate(1.0f - (inp.px_pos.y - p.rect.y) / max(p.rect.w, 1.0f));

            float hi = rim_line * (0.24f + 0.76f * lit + 0.48f * back)
                     + bevel_glow * (0.10f + 0.22f * lit + 0.10f * back)
                     + sheen * sheen * 0.045f;
            spec_add = (hi * spec_alpha).xxx;
        }
        if (ripple_ring > 0.001f) {
            spec_add += (ripple_ring * 0.10f * (0.4f + spec_alpha)).xxx;
        }

        // Subtle IGN micro-grain to eliminate 8-bit banding.
        float noise_a = p.params2.y * glass_strength;
        float grain = (noise_a > 0.0001f) ? (InterleavedGradientNoise(inp.px_pos) * noise_a) : 0.0f;

        opaque_rgb = saturate(opaque_rgb + spec_add + grain);

        // Blend gracefully when backdrop has partial/zero alpha (Win11 Mica / transparent overlay).
        float3 self_rgb = saturate(fill_col.rgb + spec_add + grain);
        float  self_a = saturate(tint_mix + dot(spec_add, float3(0.333f, 0.333f, 0.333f)) * 0.90f);
        body_rgb = lerp(self_rgb, opaque_rgb, bg_a);
        body_a = lerp(self_a, 1.0f, bg_a) * glass_strength;
    }

    // Disjoint sub-pixel area compositing of inner body and stroke ring (prevents curved-arc triple attenuation).
    float3 body_out = SrgbToScRgbIfNeeded(body_rgb);
    float3 premul_rgb = body_out * (body_a * fill_cov);
    float  interior_a = body_a * fill_cov;
    if (border_w > 0.05f && border_col.a > 0.001f && fill_cov > 0.001f) {
        float inner_cov = saturate(0.5f - (d + border_w));
        float ring_cov = saturate(fill_cov - inner_cov);
        float3 border_out = SrgbToScRgbIfNeeded(border_col.rgb);
        float3 ring_premul = border_out * border_col.a + body_out * (body_a * (1.0f - border_col.a));
        float  ring_a = border_col.a + body_a * (1.0f - border_col.a);
        premul_rgb = body_out * (body_a * inner_cov) + ring_premul * ring_cov;
        interior_a = body_a * inner_cov + ring_a * ring_cov;
    }

    // Composite premultiplied interior over hollow outer shadow + subtle outer contour.
    float  outside_a = saturate(outer_shadow_a + outer_contour_a);
    float  out_a = interior_a + outside_a * (1.0f - interior_a);
    if (out_a <= 0.0005f) discard;
    return float4(premul_rgb, saturate(out_a));
}
