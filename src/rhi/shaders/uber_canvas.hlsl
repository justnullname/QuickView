// QuickView v7.0 - Full Single-Pass Uber Canvas Pixel Shader (M2-C1)
// Features:
//   - Point / Bilinear / 16-tap Catmull-Rom Bicubic / Single-Pass FSR 1.0 EASU
//   - Full 8/10/12-bit YUV (NV12, P010 MSB-aligned, YUV420P8, YUV444P8, YUV444P10 MSB-aligned)
//   - Native RGBA16F / RGBA16U / BGRA8 / RGBA8 / GRAY8 + GPU NaN/+-Inf sanitization
//   - 9-level TileIndirectionLUT + 512x512 TileAtlas with parent LOD fallback
//   - ISO 21496-1 GainMap dual-texture real-time log composition (gamma >= 0.001)
//   - EOTF -> GainMap -> ToneMap + OKLab gamut roll-off -> Half-texel 3D LUT (no pre-tonemap HDR clip!)
//   - Soft-proof + out-of-gamut zebra highlight (alpha > 0.5) & dual-image split-wipe

#include "tone_map_common.hlsli"

cbuffer UberCanvasUniforms : register(b0) {
    float2 viewport_size;
    float2 image_size;      // Logical full image size (used for 100% zoom & pyramid coordinates)
    float2 pan_offset;
    float  zoom_scale;
    uint   ortho_rot_flip;
    uint   filter_mode;
    uint   input_pix_fmt;
    uint   yuv_matrix;
    uint   transfer_fn;
    float  exposure_gain;
    float  paper_white_scrgb;
    float  display_peak_scrgb;
    float  split_ratio;
    uint   bg_mode;
    uint   bg_color_rgba8;
    uint   flags;
    float  gain_map_weight;
    float4 tone_map_params[4];
    float4 color_matrix[3];
};

cbuffer GainMapUniforms : register(b1) {
    float3 gm_min;        float gm_cap_min;
    float3 gm_max;        float gm_cap_max;
    float3 gm_gamma;      float gm_base_is_hdr;
    float3 gm_offset_sdr; uint  gm_channels;
    float3 gm_offset_hdr; uint  gm_pad;
};

cbuffer TileAndSplitUniforms : register(b2) {
    uint2  atlas_tiles_xy;
    uint2  indirection_dims;
    uint   base_min_lod;
    uint   max_lod;
    uint   secondary_pix_fmt;
    uint   secondary_yuv_matrix;
    float2 secondary_image_size;
    uint   secondary_flags;
    uint   _tile_pad;
};

Texture2D<float4>       t_plane0      : register(t0);
Texture2D<float4>       t_plane1      : register(t1);
Texture2D<float4>       t_plane2      : register(t2);
Texture2D<float4>       t_gain_map    : register(t3);
Texture3D<float4>       t_lut3d       : register(t4);
Texture2D<float4>       t_sec_plane0  : register(t5);
Texture2D<float4>       t_sec_plane1  : register(t6);
Texture2D<float4>       t_sec_plane2  : register(t7);
Texture2DArray<float4>  t_tile_atlas  : register(t8);
Texture2DArray<uint4>   t_tile_indir  : register(t9);

SamplerState s_point  : register(s0);
SamplerState s_linear : register(s1);

static const uint PIX_FMT_BGRA8     = 1u;
static const uint PIX_FMT_BGRX8     = 2u;
static const uint PIX_FMT_RGBA8     = 3u;
static const uint PIX_FMT_RGBA16U   = 4u;
static const uint PIX_FMT_RGBA16F   = 5u;
static const uint PIX_FMT_RGBA32F   = 6u;
static const uint PIX_FMT_GRAY8     = 7u;
static const uint PIX_FMT_NV12      = 8u;
static const uint PIX_FMT_P010      = 9u;
static const uint PIX_FMT_YUV420P8  = 10u;
static const uint PIX_FMT_YUV444P8  = 11u;
static const uint PIX_FMT_YUV444P10 = 12u;

static const uint BG_DARK_SOLID       = 0u;
static const uint BG_LIGHT_SOLID      = 1u;
static const uint BG_CUSTOM_SOLID     = 2u;
static const uint BG_CHECKERBOARD     = 3u;
static const uint BG_TRANSPARENT_MICA = 4u;

static const uint UBER_FLAG_USE_LUT3D            = 1u << 0;
static const uint UBER_FLAG_ENABLE_GAMUT_WARNING = 1u << 1;
static const uint UBER_FLAG_HAS_GAIN_MAP         = 1u << 2;
static const uint UBER_FLAG_USE_TILE_ATLAS       = 1u << 3;
static const uint UBER_FLAG_INPUT_PREMULTIPLIED  = 1u << 4;
static const uint UBER_FLAG_HDR_OUTPUT           = 1u << 5;
static const uint UBER_FLAG_HDR_CONTENT          = 1u << 6;
static const uint UBER_FLAG_APPLY_TONEMAP        = 1u << 7;
static const uint UBER_FLAG_SOFT_PROOF           = 1u << 8;
static const uint UBER_FLAG_HAS_SECONDARY        = 1u << 9;
static const uint UBER_FLAG_DEBUG_TILE_BORDERS   = 1u << 10;

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint vid : SV_VertexID) {
    VSOut o;
    float2 uv = float2((vid << 1) & 2u, vid & 2u);
    o.uv = uv;
    o.pos = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    return o;
}

float4 UnpackRgba8(uint packed_rgba) {
    float b = float(packed_rgba & 0xFFu) / 255.0f;
    float g = float((packed_rgba >> 8u) & 0xFFu) / 255.0f;
    float r = float((packed_rgba >> 16u) & 0xFFu) / 255.0f;
    float a = float((packed_rgba >> 24u) & 0xFFu) / 255.0f;
    return float4(r, g, b, a);
}

float4 EvalBackgroundPremul(float2 frag_xy) {
    if (bg_mode == BG_TRANSPARENT_MICA) return float4(0.0f, 0.0f, 0.0f, 0.0f);
    if (bg_mode == BG_LIGHT_SOLID) return float4(0.95f, 0.95f, 0.95f, 1.0f);
    if (bg_mode == BG_DARK_SOLID) {
        float4 c = UnpackRgba8(bg_color_rgba8 != 0u ? bg_color_rgba8 : 0xFF141414u);
        return float4(c.rgb, 1.0f);
    }
    if (bg_mode == BG_CUSTOM_SOLID) {
        float4 c = UnpackRgba8(bg_color_rgba8);
        return float4(c.rgb * c.a, c.a);
    }
    uint2 cell = uint2(floor(frag_xy / 16.0f));
    bool alt = ((cell.x ^ cell.y) & 1u) != 0u;
    float4 base_c = UnpackRgba8(bg_color_rgba8 != 0u ? bg_color_rgba8 : 0xFF1E1E1Eu);
    float luma = dot(base_c.rgb, float3(0.2126f, 0.7152f, 0.0722f));
    float3 alt_rgb = (luma < 0.5f) ? saturate(base_c.rgb + 0.06f) : saturate(base_c.rgb - 0.08f);
    return float4(alt ? alt_rgb : base_c.rgb, 1.0f);
}

float2 InverseD4Uv(float2 vis_uv, uint d4) {
    uint rot = d4 & 3u;
    bool flip_h = (d4 & 4u) != 0u;
    float2 p = vis_uv;
    if (rot == 1u) p = float2(vis_uv.y, 1.0f - vis_uv.x);
    else if (rot == 2u) p = float2(1.0f - vis_uv.x, 1.0f - vis_uv.y);
    else if (rot == 3u) p = float2(1.0f - vis_uv.y, vis_uv.x);
    if (flip_h) p.x = 1.0f - p.x;
    return p;
}

float3 ConvertYuvToRgb(float y_raw, float u_raw, float v_raw, uint matrix_packed) {
    uint mat_id = matrix_packed & 0xFFu;
    bool full_range = (matrix_packed & 0x100u) != 0u;
    float y, cb, cr;
    if (full_range) {
        y  = y_raw;
        cb = u_raw - 0.5f;
        cr = v_raw - 0.5f;
    } else {
        y  = (y_raw - (16.0f / 255.0f)) * (255.0f / 219.0f);
        cb = (u_raw - (128.0f / 255.0f)) * (255.0f / 224.0f);
        cr = (v_raw - (128.0f / 255.0f)) * (255.0f / 224.0f);
    }
    float3 rgb;
    if (mat_id == 2u) {
        rgb.r = y + 1.5748f * cr;
        rgb.g = y - 0.187324f * cb - 0.468124f * cr;
        rgb.b = y + 1.8556f * cb;
    } else if (mat_id == 3u) {
        rgb.r = y + 1.4746f * cr;
        rgb.g = y - 0.164553f * cb - 0.571353f * cr;
        rgb.b = y + 1.8814f * cb;
    } else {
        rgb.r = y + 1.402f * cr;
        rgb.g = y - 0.344136f * cb - 0.714136f * cr;
        rgb.b = y + 1.772f * cb;
    }
    return saturate(rgb);
}

// 16-tap Catmull-Rom Bicubic filter
float4 CatmullRomWeights(float t) {
    float t2 = t * t;
    float t3 = t2 * t;
    return float4(
        -0.5f * t + t2 - 0.5f * t3,
         1.0f - 2.5f * t2 + 1.5f * t3,
         0.5f * t + 2.0f * t2 - 1.5f * t3,
        -0.5f * t2 + 0.5f * t3);
}

float4 SampleBicubic(Texture2D<float4> tex, float2 uv, float2 tex_dims) {
    float2 tc = uv * tex_dims - 0.5f;
    float2 base = floor(tc);
    float2 f = tc - base;
    float4 wx = CatmullRomWeights(f.x);
    float4 wy = CatmullRomWeights(f.y);
    float2 inv = 1.0f / tex_dims;
    float4 sum = float4(0.0f, 0.0f, 0.0f, 0.0f);
    [loop]
    for (int j = -1; j <= 2; ++j) {
        float4 row = float4(0.0f, 0.0f, 0.0f, 0.0f);
        [loop]
        for (int i = -1; i <= 2; ++i) {
            float2 coord = (clamp(base + float2((float)i, (float)j), float2(0.0f, 0.0f), tex_dims - 1.0f) + 0.5f) * inv;
            row += tex.SampleLevel(s_point, coord, 0.0f) * wx[i + 1];
        }
        sum += row * wy[j + 1];
    }
    return sum;
}

// Single-Pass FSR 1.0 EASU (12-tap directional edge-adaptive Lanczos2 with anti-ringing clamp)
float EasuLuma(float4 c) { return dot(c.rgb, float3(0.25f, 0.5f, 0.25f)); }

float4 SampleFsr1Easu(Texture2D<float4> tex, float2 uv, float2 tex_dims) {
    float2 pp = uv * tex_dims - 0.5f;
    float2 fp = floor(pp);
    float2 f = pp - fp;
    float2 inv = 1.0f / tex_dims;

    // 12-tap cross pattern (b,c, e,f,g,h, i,j,k,l, n,o)
    float4 sb = tex.SampleLevel(s_point, (clamp(fp + float2( 0, -1), 0.0f, tex_dims - 1.0f) + 0.5f) * inv, 0.0f);
    float4 sc = tex.SampleLevel(s_point, (clamp(fp + float2( 1, -1), 0.0f, tex_dims - 1.0f) + 0.5f) * inv, 0.0f);
    float4 se = tex.SampleLevel(s_point, (clamp(fp + float2(-1,  0), 0.0f, tex_dims - 1.0f) + 0.5f) * inv, 0.0f);
    float4 sf = tex.SampleLevel(s_point, (clamp(fp + float2( 0,  0), 0.0f, tex_dims - 1.0f) + 0.5f) * inv, 0.0f);
    float4 sg = tex.SampleLevel(s_point, (clamp(fp + float2( 1,  0), 0.0f, tex_dims - 1.0f) + 0.5f) * inv, 0.0f);
    float4 sh = tex.SampleLevel(s_point, (clamp(fp + float2( 2,  0), 0.0f, tex_dims - 1.0f) + 0.5f) * inv, 0.0f);
    float4 si = tex.SampleLevel(s_point, (clamp(fp + float2(-1,  1), 0.0f, tex_dims - 1.0f) + 0.5f) * inv, 0.0f);
    float4 sj = tex.SampleLevel(s_point, (clamp(fp + float2( 0,  1), 0.0f, tex_dims - 1.0f) + 0.5f) * inv, 0.0f);
    float4 sk = tex.SampleLevel(s_point, (clamp(fp + float2( 1,  1), 0.0f, tex_dims - 1.0f) + 0.5f) * inv, 0.0f);
    float4 sl = tex.SampleLevel(s_point, (clamp(fp + float2( 2,  1), 0.0f, tex_dims - 1.0f) + 0.5f) * inv, 0.0f);
    float4 sn = tex.SampleLevel(s_point, (clamp(fp + float2( 0,  2), 0.0f, tex_dims - 1.0f) + 0.5f) * inv, 0.0f);
    float4 so = tex.SampleLevel(s_point, (clamp(fp + float2( 1,  2), 0.0f, tex_dims - 1.0f) + 0.5f) * inv, 0.0f);

    float lb = EasuLuma(sb), lc = EasuLuma(sc), le = EasuLuma(se), lf = EasuLuma(sf);
    float lg = EasuLuma(sg), lh = EasuLuma(sh), li = EasuLuma(si), lj = EasuLuma(sj);
    float lk = EasuLuma(sk), ll = EasuLuma(sl), ln = EasuLuma(sn), lo = EasuLuma(so);

    float2 dir = float2((lg - le) + (lk - li), (lj - lb) + (lk - lc));
    float dirLen = dot(dir, dir);
    float2 normDir = (dirLen > 1e-6f) ? (dir * rsqrt(dirLen)) : float2(1.0f, 0.0f);
    float edgeStr = saturate(sqrt(dirLen) * 2.0f);
    float2 stretch = float2(1.0f + edgeStr * 0.5f, 1.0f / (1.0f + edgeStr * 0.5f));

    float4 accum = float4(0.0f, 0.0f, 0.0f, 0.0f);
    float wsum = 0.0f;
    float2 offsets[12] = {
        float2(0,-1), float2(1,-1), float2(-1,0), float2(0,0),
        float2(1, 0), float2(2, 0), float2(-1,1), float2(0,1),
        float2(1, 1), float2(2, 1), float2( 0,2), float2(1,2)
    };
    float4 taps[12] = { sb, sc, se, sf, sg, sh, si, sj, sk, sl, sn, so };
    [loop]
    for (int t = 0; t < 12; ++t) {
        float2 d = offsets[t] - f;
        float2 rd = float2(d.x * normDir.x + d.y * normDir.y, -d.x * normDir.y + d.y * normDir.x) * stretch;
        float d2 = min(dot(rd, rd), 4.0f);
        float w_a = (2.0f / 5.0f) * d2 - 1.0f;
        float w_b = 1.0f - 0.25f * d2;
        float w = (25.0f / 16.0f) * (w_a * w_a - (25.0f / 16.0f - 1.0f)) * (w_b * w_b);
        accum += taps[t] * w;
        wsum += w;
    }
    float4 res = accum / max(abs(wsum), 1e-5f);
    float4 min4 = min(min(sf, sg), min(sj, sk));
    float4 max4 = max(max(sf, sg), max(sj, sk));
    return clamp(res, min4, max4);
}

float4 SampleTexFiltered(Texture2D<float4> tex, float2 uv, uint mode) {
    float4 out_val = float4(0.0f, 0.0f, 0.0f, 1.0f);
    if (mode == 0u) {
        out_val = tex.SampleLevel(s_point, uv, 0.0f);
    } else if (mode == 1u) {
        out_val = tex.SampleLevel(s_linear, uv, 0.0f);
    } else {
        uint tw = 1u, th = 1u;
        tex.GetDimensions(tw, th);
        float2 dims = float2(max(1u, tw), max(1u, th));
        if (mode == 2u) out_val = SampleBicubic(tex, uv, dims);
        else out_val = SampleFsr1Easu(tex, uv, dims);
    }
    return out_val;
}

// Samples either packed RGBA/BGRA/FP16/U16 or 8/10/12-bit YUV planes.
// Separates logical UV (src_uv in [0,1]) from actual GPU texture dimensions (GetDimensions).
float4 SampleImagePlanes(Texture2D<float4> p0, Texture2D<float4> p1, Texture2D<float4> p2,
                         float2 src_uv, uint pix_fmt, uint yuv_mat, uint mode, inout bool is_premul) {
    float4 out_c = float4(0.0f, 0.0f, 0.0f, 1.0f);
    uint tw = 1u, th = 1u;
    p0.GetDimensions(tw, th);
    float2 tex0_dims = float2(max(1u, tw), max(1u, th));

    if (pix_fmt == PIX_FMT_NV12 || pix_fmt == PIX_FMT_P010) {
        uint cw = 1u, ch = 1u;
        p1.GetDimensions(cw, ch);
        float2 c_dims = float2(max(1u, cw), max(1u, ch));
        float2 y_uv = clamp(src_uv, 0.5f / tex0_dims, 1.0f - 0.5f / tex0_dims);
        float2 c_uv = clamp(src_uv, 0.5f / c_dims, 1.0f - 0.5f / c_dims);
        float y_val = SampleTexFiltered(p0, y_uv, mode).r;
        float2 uv_val = (mode == 0u) ? p1.SampleLevel(s_point, c_uv, 0.0f).rg
                                     : p1.SampleLevel(s_linear, c_uv, 0.0f).rg;
        is_premul = true;
        out_c = float4(ConvertYuvToRgb(y_val, uv_val.x, uv_val.y, yuv_mat), 1.0f);
    } else if (pix_fmt == PIX_FMT_YUV420P8 || pix_fmt == PIX_FMT_YUV444P8 || pix_fmt == PIX_FMT_YUV444P10) {
        uint uw = 1u, uh = 1u, vw = 1u, vh = 1u;
        p1.GetDimensions(uw, uh);
        p2.GetDimensions(vw, vh);
        float2 u_dims = float2(max(1u, uw), max(1u, uh));
        float2 v_dims = float2(max(1u, vw), max(1u, vh));

        float2 y_uv = clamp(src_uv, 0.5f / tex0_dims, 1.0f - 0.5f / tex0_dims);
        float2 u_uv = clamp(src_uv, 0.5f / u_dims, 1.0f - 0.5f / u_dims);
        float2 v_uv = clamp(src_uv, 0.5f / v_dims, 1.0f - 0.5f / v_dims);

        float y_val = SampleTexFiltered(p0, y_uv, mode).r;
        float u_val = (mode == 0u) ? p1.SampleLevel(s_point, u_uv, 0.0f).r : p1.SampleLevel(s_linear, u_uv, 0.0f).r;
        float v_val = (mode == 0u) ? p2.SampleLevel(s_point, v_uv, 0.0f).r : p2.SampleLevel(s_linear, v_uv, 0.0f).r;
        is_premul = true;
        out_c = float4(ConvertYuvToRgb(y_val, u_val, v_val, yuv_mat), 1.0f);
    } else {
        float2 uv = clamp(src_uv, 0.5f / tex0_dims, 1.0f - 0.5f / tex0_dims);
        float4 samp = SampleTexFiltered(p0, uv, mode);
        if (pix_fmt == PIX_FMT_BGRX8) {
            samp.a = 1.0f;
            is_premul = true;
        } else if (pix_fmt == PIX_FMT_GRAY8) {
            samp = float4(samp.rrr, 1.0f);
            is_premul = true;
        }
        out_c = samp;
    }
    return out_c;
}

// 9-level TileIndirectionLUT lookup with parent LOD fallback -> base texture fallback.
bool TrySampleTileAtlas(float2 src_uv, float scale, uint mode, out float4 out_color,
                        out uint out_lod, out float2 out_tile_px) {
    out_color = float4(0.0f, 0.0f, 0.0f, 1.0f);
    out_lod = 0u;
    out_tile_px = float2(256.0f, 256.0f);
    if (atlas_tiles_xy.x == 0u || atlas_tiles_xy.y == 0u ||
        indirection_dims.x == 0u || indirection_dims.y == 0u) {
        return false;
    }
    float desired_lod_f = (scale < 1.0f) ? max(0.0f, floor(-log2(max(scale, 1e-4f)))) : 0.0f;
    uint start_lod = min((uint)desired_lod_f, min(max_lod, 8u));
    float2 full_px = src_uv * image_size;

    [loop]
    for (uint lod = start_lod; lod <= min(max_lod, 8u); ++lod) {
        float lod_scale = exp2((float)lod);
        float2 lod_px = full_px / lod_scale;
        uint2 tile_coord = uint2(floor(lod_px / 512.0f));
        if (tile_coord.x >= indirection_dims.x || tile_coord.y >= indirection_dims.y) {
            continue;
        }
        uint4 entry = t_tile_indir.Load(int4(tile_coord.x, tile_coord.y, lod, 0));
        if (entry.w != 0u) {
            float2 local_px = lod_px - float2(tile_coord) * 512.0f;
            float2 in_tile = clamp(local_px / 512.0f, 0.5f / 512.0f, 1.0f - 0.5f / 512.0f);
            float2 atlas_uv = (float2(entry.y, entry.z) + in_tile) / float2(atlas_tiles_xy);
            out_color = (mode == 0u)
                ? t_tile_atlas.SampleLevel(s_point, float3(atlas_uv, (float)entry.x), 0.0f)
                : t_tile_atlas.SampleLevel(s_linear, float3(atlas_uv, (float)entry.x), 0.0f);
            out_lod = lod;
            out_tile_px = local_px;
            return true;
        }
    }
    return false;
}

float4 PSMain(VSOut input) : SV_Target {
    float2 frag_xy = input.pos.xy;
    float4 bg = EvalBackgroundPremul(frag_xy);

    if (image_size.x <= 0.0f || image_size.y <= 0.0f || zoom_scale <= 0.0f) {
        return bg;
    }

    uint rot = ortho_rot_flip & 3u;
    bool swaps_axes = (rot == 1u || rot == 3u);
    float2 vis_size = swaps_axes ? image_size.yx : image_size.xy;
    float2 scaled_size = vis_size * zoom_scale;

    float2 origin = (viewport_size - scaled_size) * 0.5f + pan_offset;
    if (abs(zoom_scale - 1.0f) <= 0.001f) {
        origin = round(origin);
    }

    float2 rel = frag_xy - origin;
    if (rel.x < 0.0f || rel.y < 0.0f || rel.x >= scaled_size.x || rel.y >= scaled_size.y) {
        return bg;
    }

    float2 vis_uv = rel / scaled_size;
    float2 src_uv = InverseD4Uv(vis_uv, ortho_rot_flip);

    // Dual-image split-wipe selection
    bool use_secondary = (split_ratio >= 0.0f && (flags & UBER_FLAG_HAS_SECONDARY) != 0u &&
                          (frag_xy.x / max(viewport_size.x, 1.0f)) >= split_ratio);

    bool is_premul = use_secondary ? ((secondary_flags & UBER_FLAG_INPUT_PREMULTIPLIED) != 0u)
                                   : ((flags & UBER_FLAG_INPUT_PREMULTIPLIED) != 0u);
    float4 src_color = float4(0.0f, 0.0f, 0.0f, 1.0f);

    bool hit_tile = false;
    uint hit_tile_lod = 0u;
    float2 hit_tile_px = float2(256.0f, 256.0f);
    if (use_secondary) {
        src_color = SampleImagePlanes(t_sec_plane0, t_sec_plane1, t_sec_plane2,
                                      src_uv, secondary_pix_fmt, secondary_yuv_matrix, filter_mode, is_premul);
    } else if ((flags & UBER_FLAG_USE_TILE_ATLAS) != 0u) {
        float4 tile_c;
        if (TrySampleTileAtlas(src_uv, zoom_scale, filter_mode, tile_c, hit_tile_lod, hit_tile_px)) {
            src_color = tile_c;
            hit_tile = true;
        } else {
            src_color = SampleImagePlanes(t_plane0, t_plane1, t_plane2,
                                          src_uv, input_pix_fmt, yuv_matrix, filter_mode, is_premul);
        }
    } else {
        src_color = SampleImagePlanes(t_plane0, t_plane1, t_plane2,
                                      src_uv, input_pix_fmt, yuv_matrix, filter_mode, is_premul);
    }

    // GPU secondary NaN/+-Inf sanitization (audit 02#12)
    float alpha = SanitizeAlpha1(src_color.a);
    float3 rgb = SanitizeFinite3(src_color.rgb);
    if (is_premul && alpha > 1e-5f && alpha < 1.0f) {
        rgb = rgb / alpha;
    }

    const bool has_gain_map = (!use_secondary && (flags & UBER_FLAG_HAS_GAIN_MAP) != 0u && abs(gain_map_weight) > 1e-4f);
    const bool is_hdr_content = ((flags & UBER_FLAG_HDR_CONTENT) != 0u) || has_gain_map ||
                                (transfer_fn == 3u) || (transfer_fn == 4u) ||
                                (input_pix_fmt == PIX_FMT_RGBA16F) ||
                                (input_pix_fmt == PIX_FMT_RGBA32F);
    const bool use_lut3d = ((flags & UBER_FLAG_USE_LUT3D) != 0u);
    const bool gamut_warn = ((flags & UBER_FLAG_ENABLE_GAMUT_WARNING) != 0u);
    const bool hdr_out = ((flags & UBER_FLAG_HDR_OUTPUT) != 0u);

    bool oob_flagged = false;

    if (is_hdr_content) {
        // HDR pipeline order: EOTF -> GainMap -> Exposure -> ToneMap + OKLab -> optional [0,1] Output/Proof LUT.
        // Never clip HDR highlights > 1.0 through a [0,1] 3D LUT before ToneMapping!
        rgb = DecodeEotf(rgb, transfer_fn);
        if (has_gain_map) {
            float4 gm_samp = t_gain_map.SampleLevel(s_linear, src_uv, 0.0f);
            float3 gm_enc = (gm_channels >= 3u) ? saturate(gm_samp.rgb) : (float3)saturate(gm_samp.r);
            float3 safe_gamma = max(gm_gamma, 0.001f);
            float3 gm_pow = float3(
                (gm_enc.r > 0.0f) ? pow(gm_enc.r, 1.0f / safe_gamma.r) : 0.0f,
                (gm_enc.g > 0.0f) ? pow(gm_enc.g, 1.0f / safe_gamma.g) : 0.0f,
                (gm_enc.b > 0.0f) ? pow(gm_enc.b, 1.0f / safe_gamma.b) : 0.0f);
            float3 gm_log = gm_min + (gm_max - gm_min) * gm_pow;
            float3 base_off = (gm_base_is_hdr > 0.5f) ? gm_offset_hdr : gm_offset_sdr;
            float3 alt_off  = (gm_base_is_hdr > 0.5f) ? gm_offset_sdr : gm_offset_hdr;
            float3 out_off  = lerp(base_off, alt_off, abs(gain_map_weight));
            rgb = (rgb + base_off) * exp2(gm_log * gain_map_weight) - out_off;
            rgb = clamp(max(SanitizeFinite3(rgb), 0.0f), 0.0f, kFp16MaxFinite);
        }

        rgb = SanitizeFinite3(rgb * exposure_gain);

        if ((flags & UBER_FLAG_APPLY_TONEMAP) != 0u) {
            rgb = ApplyToneMapping(rgb, tone_map_params);
        }

        // Convert linear source primaries (Rec.2020/P3/ACES) to Linear Rec.709/scRGB
        // BEFORE OKLab negative-gamut roll-off and final OETF.
        rgb = SanitizeFinite3(float3(
            dot(color_matrix[0].xyz, rgb),
            dot(color_matrix[1].xyz, rgb),
            dot(color_matrix[2].xyz, rgb)));

        if (!hdr_out) {
            float disp_peak = max(display_peak_scrgb, 1e-4f);
            rgb = GamutMapOkLabAdaptive(rgb / disp_peak);
            rgb = LinearToSrgb(rgb);
            if (use_lut3d) {
                float4 lut_c = SampleLut3DCentered(t_lut3d, s_linear, rgb);
                rgb = SanitizeFinite3(lut_c.rgb);
                if (gamut_warn && lut_c.a > 0.5f) oob_flagged = true;
            }
        } else {
            // scRGB FP16 HDR output: preserve wide-gamut negative channels; clamp only Y<=0 or Y>peak
            rgb = SanitizeFinite3(rgb);
            float Y = dot(rgb, float3(0.2126f, 0.7152f, 0.0722f));
            float gamut_peak = max(display_peak_scrgb, 1.0f);
            if (!(Y > 0.0f)) {
                rgb = float3(0.0f, 0.0f, 0.0f);
            } else if (Y > gamut_peak) {
                rgb *= (gamut_peak / max(Y, 1e-6f));
            }
            rgb = clamp(SanitizeFinite3(rgb), -kFp16MaxFinite, kFp16MaxFinite);
        }
    } else {
        // SDR pipeline order: optional [0,1] 3D LUT (with half-texel centering) -> Exposure -> Composite
        if (use_lut3d) {
            float4 lut_c = SampleLut3DCentered(t_lut3d, s_linear, rgb);
            rgb = SanitizeFinite3(lut_c.rgb);
            if (gamut_warn && lut_c.a > 0.5f) oob_flagged = true;
        }
        rgb = SanitizeFinite3(rgb * exposure_gain);
        if (hdr_out) {
            rgb = SrgbToLinear(rgb) * max(paper_white_scrgb, 1e-4f);
        }
    }

    // Soft-proof / gamut-warning diagonal zebra highlight (only when interpolated LUT alpha > 0.5)
    if (oob_flagged) {
        uint stripe = ((uint(frag_xy.x) + uint(frag_xy.y)) >> 2u) & 1u;
        float3 warn_col = (stripe != 0u) ? float3(1.0f, 0.15f, 0.75f) : float3(0.15f, 0.02f, 0.12f);
        rgb = lerp(rgb, warn_col, 0.65f);
    }

    // Zero-UI 2px LOD-colored tile border overlay (Ctrl+Shift+T).
    if (hit_tile && (flags & UBER_FLAG_DEBUG_TILE_BORDERS) != 0u) {
        float edge_px = max(1.5f, 2.0f / max(zoom_scale * exp2((float)hit_tile_lod), 0.01f));
        if (hit_tile_px.x < edge_px || hit_tile_px.y < edge_px ||
            hit_tile_px.x > (512.0f - edge_px) || hit_tile_px.y > (512.0f - edge_px)) {
            float3 lc = (hit_tile_lod == 0u) ? float3(0.15f, 0.95f, 0.30f)
                      : (hit_tile_lod == 1u) ? float3(0.15f, 0.85f, 0.95f)
                      : (hit_tile_lod == 2u) ? float3(0.98f, 0.90f, 0.15f)
                      : (hit_tile_lod == 3u) ? float3(1.00f, 0.55f, 0.15f)
                                             : float3(1.00f, 0.20f, 0.25f);
            rgb = lerp(rgb, lc, 0.85f);
        }
    }

    // Premultiplied source-over composite onto premultiplied background
    float3 premul_rgb = rgb * alpha;
    float3 out_rgb = premul_rgb + bg.rgb * (1.0f - alpha);
    float  out_a   = alpha + bg.a * (1.0f - alpha);
    if (!hdr_out) {
        return float4(saturate(out_rgb), saturate(out_a));
    }
    return float4(SanitizeFinite3(out_rgb), saturate(out_a));
}
