// QuickView v7.0 - Single-Pass Uber Canvas Shader (M1 Foundation)
// Supports:
//   - Procedural fullscreen triangle (zero vertex buffer / zero input layout)
//   - GPU zero-copy D4 dihedral orthogonal rotation & flip (ortho_rot_flip 0..7)
//   - 100% +/- 0.1% orthogonal integer pixel-snapping
//   - Straight/Premultiplied BGRA8 & RGBA8 + YUV420P8 / YUV444P8 odd/1x1 safe sampling
//   - BT.601 / BT.709 / BT.2020 Full & Limited studio range YUV->RGB conversion
//   - Solid / 16x16 Checkerboard / TransparentMica premultiplied output

cbuffer UberCanvasUniforms : register(b0) {
    float2 viewport_size;
    float2 image_size;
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
};

Texture2D<float4> t_plane0 : register(t0);
Texture2D<float4> t_plane1 : register(t1);
Texture2D<float4> t_plane2 : register(t2);

SamplerState s_point  : register(s0);
SamplerState s_linear : register(s1);

static const uint PIX_FMT_BGRA8    = 1u;
static const uint PIX_FMT_BGRX8    = 2u;
static const uint PIX_FMT_RGBA8    = 3u;
static const uint PIX_FMT_GRAY8    = 7u;
static const uint PIX_FMT_YUV420P8 = 10u;
static const uint PIX_FMT_YUV444P8 = 11u;

static const uint BG_DARK_SOLID       = 0u;
static const uint BG_LIGHT_SOLID      = 1u;
static const uint BG_CUSTOM_SOLID     = 2u;
static const uint BG_CHECKERBOARD     = 3u;
static const uint BG_TRANSPARENT_MICA = 4u;

static const uint UBER_FLAG_INPUT_PREMULTIPLIED = 1u << 4;

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint vid : SV_VertexID) {
    VSOut o;
    float2 uv = float2((vid << 1) & 2u, vid & 2u);
    o.uv = uv;
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

float4 UnpackRgba8(uint packed_rgba) {
    // Format matches 0xAARRGGBB: B in [0..7], G in [8..15], R in [16..23], A in [24..31].
    float b = float(packed_rgba & 0xFFu) / 255.0;
    float g = float((packed_rgba >> 8u) & 0xFFu) / 255.0;
    float r = float((packed_rgba >> 16u) & 0xFFu) / 255.0;
    float a = float((packed_rgba >> 24u) & 0xFFu) / 255.0;
    return float4(r, g, b, a);
}

float4 EvalBackgroundPremul(float2 frag_xy) {
    if (bg_mode == BG_TRANSPARENT_MICA) {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    if (bg_mode == BG_LIGHT_SOLID) {
        return float4(0.95, 0.95, 0.95, 1.0);
    }
    if (bg_mode == BG_DARK_SOLID) {
        float4 c = UnpackRgba8(bg_color_rgba8 != 0u ? bg_color_rgba8 : 0xFF141414u);
        return float4(c.rgb, 1.0);
    }
    if (bg_mode == BG_CUSTOM_SOLID) {
        float4 c = UnpackRgba8(bg_color_rgba8);
        return float4(c.rgb * c.a, c.a);
    }
    // BG_CHECKERBOARD: 16x16 physical pixel grid matching Frame 0 GDI parity.
    uint2 cell = uint2(floor(frag_xy / 16.0));
    bool alt = ((cell.x ^ cell.y) & 1u) != 0u;
    float4 base_c = UnpackRgba8(bg_color_rgba8 != 0u ? bg_color_rgba8 : 0xFF1E1E1Eu);
    float luma = dot(base_c.rgb, float3(0.2126, 0.7152, 0.0722));
    float3 alt_rgb = (luma < 0.5) ? saturate(base_c.rgb + 0.06) : saturate(base_c.rgb - 0.08);
    return float4(alt ? alt_rgb : base_c.rgb, 1.0);
}

// Inverse D4 dihedral mapping from visual [0,1]^2 back to unrotated source [0,1]^2.
// ortho_rot_flip = (rot_cw_steps & 3) | (phys_flip_h ? 4 : 0).
float2 InverseD4Uv(float2 vis_uv, uint d4) {
    uint rot = d4 & 3u;
    bool flip_h = (d4 & 4u) != 0u;
    float2 p;
    if (rot == 1u) {
        p = float2(vis_uv.y, 1.0 - vis_uv.x);
    } else if (rot == 2u) {
        p = float2(1.0 - vis_uv.x, 1.0 - vis_uv.y);
    } else if (rot == 3u) {
        p = float2(1.0 - vis_uv.y, vis_uv.x);
    } else {
        p = vis_uv;
    }
    if (flip_h) {
        p.x = 1.0 - p.x;
    }
    return p;
}

float3 ConvertYuvToRgb(float y_raw, float u_raw, float v_raw, uint matrix_packed) {
    uint mat_id = matrix_packed & 0xFFu;
    bool full_range = (matrix_packed & 0x100u) != 0u;

    float y, cb, cr;
    if (full_range) {
        y  = y_raw;
        cb = u_raw - (128.0 / 255.0);
        cr = v_raw - (128.0 / 255.0);
    } else {
        y  = (y_raw - (16.0 / 255.0)) * (255.0 / 219.0);
        cb = (u_raw - (128.0 / 255.0)) * (255.0 / 224.0);
        cr = (v_raw - (128.0 / 255.0)) * (255.0 / 224.0);
    }

    float3 rgb;
    if (mat_id == 2u) {
        // BT.709
        rgb.r = y + 1.5748 * cr;
        rgb.g = y - 0.187324 * cb - 0.468124 * cr;
        rgb.b = y + 1.8556 * cb;
    } else if (mat_id == 3u) {
        // BT.2020
        rgb.r = y + 1.4746 * cr;
        rgb.g = y - 0.164553 * cb - 0.571353 * cr;
        rgb.b = y + 1.8814 * cb;
    } else {
        // BT.601 (JFIF default)
        rgb.r = y + 1.402 * cr;
        rgb.g = y - 0.344136 * cb - 0.714136 * cr;
        rgb.b = y + 1.772 * cb;
    }
    return saturate(rgb);
}

float4 SamplePlane(Texture2D<float4> tex, float2 uv, bool use_point) {
    float4 val = float4(0.0, 0.0, 0.0, 1.0);
    if (use_point) {
        val = tex.SampleLevel(s_point, uv, 0.0);
    } else {
        val = tex.SampleLevel(s_linear, uv, 0.0);
    }
    return val;
}

float4 PSMain(VSOut input) : SV_Target {
    float2 frag_xy = input.pos.xy;
    float4 bg = EvalBackgroundPremul(frag_xy);

    if (image_size.x <= 0.0 || image_size.y <= 0.0 || zoom_scale <= 0.0) {
        return bg;
    }

    uint rot = ortho_rot_flip & 3u;
    bool swaps_axes = (rot == 1u || rot == 3u);
    float2 vis_size = swaps_axes ? image_size.yx : image_size.xy;
    float2 scaled_size = vis_size * zoom_scale;

    float2 origin = (viewport_size - scaled_size) * 0.5 + pan_offset;
    if (abs(zoom_scale - 1.0) <= 0.001) {
        origin = round(origin);
    }

    float2 rel = frag_xy - origin;
    if (rel.x < 0.0 || rel.y < 0.0 || rel.x >= scaled_size.x || rel.y >= scaled_size.y) {
        return bg;
    }

    bool use_point = (filter_mode == 0u);
    float2 vis_uv = rel / scaled_size;
    float2 src_uv = InverseD4Uv(vis_uv, ortho_rot_flip);
    float2 src_px = src_uv * image_size;

    float4 src_color = float4(0.0, 0.0, 0.0, 1.0);
    bool is_premul = (flags & UBER_FLAG_INPUT_PREMULTIPLIED) != 0u;

    if (input_pix_fmt == PIX_FMT_YUV420P8 || input_pix_fmt == PIX_FMT_YUV444P8) {
        uint y_tw = 1u, y_th = 1u;
        uint u_tw = 1u, u_th = 1u;
        uint v_tw = 1u, v_th = 1u;
        t_plane0.GetDimensions(y_tw, y_th);
        t_plane1.GetDimensions(u_tw, u_th);
        t_plane2.GetDimensions(v_tw, v_th);

        float2 y_max = max(float2(0.5, 0.5), image_size - 0.5);
        float2 y_px = use_point ? (floor(clamp(src_px, 0.0, image_size - 0.001)) + 0.5)
                                : clamp(src_px, 0.5, y_max);
        float2 y_uv = y_px / float2(max(1u, y_tw), max(1u, y_th));

        bool is_420 = (input_pix_fmt == PIX_FMT_YUV420P8);
        float2 chroma_logical = is_420 ? ceil(image_size * 0.5) : image_size;
        float2 c_max = max(float2(0.5, 0.5), chroma_logical - 0.5);
        float2 raw_c_px = is_420 ? (src_px * 0.5) : src_px;
        float2 c_px = use_point ? (floor(clamp(raw_c_px, 0.0, chroma_logical - 0.001)) + 0.5)
                                : clamp(raw_c_px, 0.5, c_max);
        float2 u_uv = c_px / float2(max(1u, u_tw), max(1u, u_th));
        float2 v_uv = c_px / float2(max(1u, v_tw), max(1u, v_th));

        float y_val = SamplePlane(t_plane0, y_uv, use_point).r;
        float u_val = SamplePlane(t_plane1, u_uv, use_point).r;
        float v_val = SamplePlane(t_plane2, v_uv, use_point).r;
        src_color = float4(ConvertYuvToRgb(y_val, u_val, v_val, yuv_matrix), 1.0);
        is_premul = true;
    } else {
        uint tw = 1u, th = 1u;
        t_plane0.GetDimensions(tw, th);
        float2 p_max = max(float2(0.5, 0.5), image_size - 0.5);
        float2 px = use_point ? (floor(clamp(src_px, 0.0, image_size - 0.001)) + 0.5)
                              : clamp(src_px, 0.5, p_max);
        float2 uv = px / float2(max(1u, tw), max(1u, th));
        float4 samp = SamplePlane(t_plane0, uv, use_point);
        if (input_pix_fmt == PIX_FMT_BGRX8) {
            samp.a = 1.0;
            is_premul = true;
        } else if (input_pix_fmt == PIX_FMT_GRAY8) {
            samp = float4(samp.rrr, 1.0);
            is_premul = true;
        }
        src_color = samp;
    }

    src_color.rgb *= exposure_gain;
    if (!is_premul) {
        src_color.rgb *= src_color.a;
    }

    // Premultiplied source-over composite onto premultiplied background:
    float3 out_rgb = src_color.rgb + bg.rgb * (1.0 - src_color.a);
    float  out_a   = src_color.a + bg.a * (1.0 - src_color.a);
    return float4(saturate(out_rgb), saturate(out_a));
}
