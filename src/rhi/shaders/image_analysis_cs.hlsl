// QuickView v7.0 - GPU Image Analysis Compute Shaders (M2-C1)
// Entry points:
//   - CSHistogram256 : 256-bucket R/G/B/Luma histogram via groupshared reduction
//   - CSGamutCoarse  : 256px coarse out-of-gamut pixel counter via 3D LUT alpha (> 0.5)
//   - CSGamutFine    : 1024px fine out-of-gamut mask with 3x3 dilation + atomic counter
//
// TDR Safety Rule: NEVER early-return out-of-bounds threads before GroupMemoryBarrierWithGroupSync().

#include "tone_map_common.hlsli"

cbuffer AnalysisParams : register(b0) {
    uint  src_width;
    uint  src_height;
    uint  grid_width;
    uint  grid_height;
    uint  input_pix_fmt;
    uint  yuv_matrix;
    uint  is_premultiplied;
    uint  _pad;
};

Texture2D<float4> t_src0  : register(t0);
Texture2D<float4> t_src1  : register(t1);
Texture2D<float4> t_src2  : register(t2);
Texture3D<float4> t_lut3d : register(t3);

// Layout for Histogram: [0..255]=R, [256..511]=G, [512..767]=B, [768..1023]=Luma, [1024]=total_pixels
// Layout for Gamut:     [0]=oob_pixel_count
RWStructuredBuffer<uint> u_counts   : register(u0);
RWTexture2D<unorm float> u_oob_mask : register(u1);

SamplerState s_linear : register(s0);

static const uint PIX_FMT_NV12      = 8u;
static const uint PIX_FMT_P010      = 9u;
static const uint PIX_FMT_YUV420P8  = 10u;
static const uint PIX_FMT_YUV444P8  = 11u;
static const uint PIX_FMT_YUV444P10 = 12u;

float3 SampleNormalizedRgb(float2 uv) {
    float3 rgb;
    if (input_pix_fmt == PIX_FMT_NV12 || input_pix_fmt == PIX_FMT_P010) {
        float y = t_src0.SampleLevel(s_linear, uv, 0.0f).r;
        float2 c = t_src1.SampleLevel(s_linear, uv, 0.0f).rg;
        bool full_r = (yuv_matrix & 0x100u) != 0u;
        float yy = full_r ? y : (y - 16.0f / 255.0f) * (255.0f / 219.0f);
        float cb = full_r ? (c.x - 0.5f) : (c.x - 128.0f / 255.0f) * (255.0f / 224.0f);
        float cr = full_r ? (c.y - 0.5f) : (c.y - 128.0f / 255.0f) * (255.0f / 224.0f);
        rgb = saturate(float3(yy + 1.5748f * cr, yy - 0.187324f * cb - 0.468124f * cr, yy + 1.8556f * cb));
    } else if (input_pix_fmt == PIX_FMT_YUV420P8 || input_pix_fmt == PIX_FMT_YUV444P8 || input_pix_fmt == PIX_FMT_YUV444P10) {
        float y = t_src0.SampleLevel(s_linear, uv, 0.0f).r;
        float u = t_src1.SampleLevel(s_linear, uv, 0.0f).r;
        float v = t_src2.SampleLevel(s_linear, uv, 0.0f).r;
        bool full_r = (yuv_matrix & 0x100u) != 0u;
        float yy = full_r ? y : (y - 16.0f / 255.0f) * (255.0f / 219.0f);
        float cb = full_r ? (u - 0.5f) : (u - 128.0f / 255.0f) * (255.0f / 224.0f);
        float cr = full_r ? (v - 0.5f) : (v - 128.0f / 255.0f) * (255.0f / 224.0f);
        rgb = saturate(float3(yy + 1.402f * cr, yy - 0.344136f * cb - 0.714136f * cr, yy + 1.772f * cb));
    } else {
        float4 s = t_src0.SampleLevel(s_linear, uv, 0.0f);
        float a = SanitizeAlpha1(s.a);
        rgb = SanitizeFinite3(s.rgb);
        if (is_premultiplied != 0u && a > 1e-5f && a < 1.0f) {
            rgb = rgb / a;
        }
        rgb = saturate(rgb);
    }
    return rgb;
}

groupshared uint gs_hist_r[256];
groupshared uint gs_hist_g[256];
groupshared uint gs_hist_b[256];
groupshared uint gs_hist_y[256];
groupshared uint gs_total;

[numthreads(16, 16, 1)]
void CSHistogram256(uint3 dtid : SV_DispatchThreadID, uint gidx : SV_GroupIndex) {
    gs_hist_r[gidx] = 0u;
    gs_hist_g[gidx] = 0u;
    gs_hist_b[gidx] = 0u;
    gs_hist_y[gidx] = 0u;
    if (gidx == 0u) gs_total = 0u;
    GroupMemoryBarrierWithGroupSync();

    // Guarded in-bounds execution: NO early return before barrier!
    if (dtid.x < grid_width && dtid.y < grid_height) {
        float2 uv = (float2(dtid.xy) + 0.5f) / float2(max(1u, grid_width), max(1u, grid_height));
        float3 rgb = SampleNormalizedRgb(uv);
        uint br = min(255u, (uint)(rgb.r * 255.0f + 0.5f));
        uint bg = min(255u, (uint)(rgb.g * 255.0f + 0.5f));
        uint bb = min(255u, (uint)(rgb.b * 255.0f + 0.5f));
        float luma = dot(rgb, float3(0.2126f, 0.7152f, 0.0722f));
        uint by = min(255u, (uint)(saturate(luma) * 255.0f + 0.5f));

        InterlockedAdd(gs_hist_r[br], 1u);
        InterlockedAdd(gs_hist_g[bg], 1u);
        InterlockedAdd(gs_hist_b[bb], 1u);
        InterlockedAdd(gs_hist_y[by], 1u);
        InterlockedAdd(gs_total, 1u);
    }
    GroupMemoryBarrierWithGroupSync();

    if (gs_hist_r[gidx] > 0u) InterlockedAdd(u_counts[gidx], gs_hist_r[gidx]);
    if (gs_hist_g[gidx] > 0u) InterlockedAdd(u_counts[256u + gidx], gs_hist_g[gidx]);
    if (gs_hist_b[gidx] > 0u) InterlockedAdd(u_counts[512u + gidx], gs_hist_b[gidx]);
    if (gs_hist_y[gidx] > 0u) InterlockedAdd(u_counts[768u + gidx], gs_hist_y[gidx]);
    if (gidx == 0u && gs_total > 0u) InterlockedAdd(u_counts[1024u], gs_total);
}

groupshared uint gs_oob_count;

[numthreads(16, 16, 1)]
void CSGamutCoarse(uint3 dtid : SV_DispatchThreadID, uint gidx : SV_GroupIndex) {
    if (gidx == 0u) gs_oob_count = 0u;
    GroupMemoryBarrierWithGroupSync();

    if (dtid.x < grid_width && dtid.y < grid_height) {
        float2 uv = (float2(dtid.xy) + 0.5f) / float2(max(1u, grid_width), max(1u, grid_height));
        float3 rgb = SampleNormalizedRgb(uv);
        float4 lut_c = SampleLut3DCentered(t_lut3d, s_linear, rgb);
        if (lut_c.a > 0.5f) {
            InterlockedAdd(gs_oob_count, 1u);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (gidx == 0u && gs_oob_count > 0u) {
        InterlockedAdd(u_counts[0], gs_oob_count);
    }
}

groupshared uint gs_fine_oob;

[numthreads(16, 16, 1)]
void CSGamutFine(uint3 dtid : SV_DispatchThreadID, uint gidx : SV_GroupIndex) {
    if (gidx == 0u) gs_fine_oob = 0u;
    GroupMemoryBarrierWithGroupSync();

    if (dtid.x < grid_width && dtid.y < grid_height) {
        float2 inv = 1.0f / float2(max(1u, grid_width), max(1u, grid_height));
        bool any_oob = false;
        // 3x3 morphological dilation for high-visibility gamut warning overlay
        [loop]
        for (int dy = -1; dy <= 1; ++dy) {
            [loop]
            for (int dx = -1; dx <= 1; ++dx) {
                float2 p = clamp(float2(dtid.xy) + float2((float)dx, (float)dy),
                                 float2(0.0f, 0.0f), float2(grid_width - 1u, grid_height - 1u));
                float3 rgb = SampleNormalizedRgb((p + 0.5f) * inv);
                float4 lut_c = SampleLut3DCentered(t_lut3d, s_linear, rgb);
                if (lut_c.a > 0.5f) {
                    any_oob = true;
                }
            }
        }
        u_oob_mask[dtid.xy] = any_oob ? 1.0f : 0.0f;
        if (any_oob) {
            InterlockedAdd(gs_fine_oob, 1u);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (gidx == 0u && gs_fine_oob > 0u) {
        InterlockedAdd(u_counts[0], gs_fine_oob);
    }
}
