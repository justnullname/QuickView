// QuickView v7.0 - Shared HLSL EOTF, Non-Finite Sanitization, Tone Mapping & OKLab Gamut Roll-off.
#ifndef QV7_TONE_MAP_COMMON_HLSLI
#define QV7_TONE_MAP_COMMON_HLSLI

static const float kFp16MaxFinite = 65504.0f;

float3 SanitizeFinite3(float3 v) {
    uint3 bits = asuint(v);
    uint3 absBits = bits & 0x7FFFFFFFu;
    bool3 isInfVal = (absBits == 0x7F800000u);
    bool3 isNanVal = (absBits > 0x7F800000u);
    float3 infRep = ((bits & 0x80000000u) != 0u) ? (float3)(-kFp16MaxFinite) : (float3)kFp16MaxFinite;
    float3 res = isInfVal ? infRep : v;
    res = isNanVal ? float3(0.0f, 0.0f, 0.0f) : res;
    return clamp(res, -kFp16MaxFinite, kFp16MaxFinite);
}

float SanitizeAlpha1(float a) {
    uint absBits = asuint(a) & 0x7FFFFFFFu;
    return (absBits > 0x7F800000u) ? 1.0f : saturate(a);
}

float LinearToPQ(float L) {
    if (!(L > 0.0f)) return 0.0f;
    float L_norm = clamp(L / 125.0f, 0.0f, 1.0f);
    float L_pow = pow(L_norm, 2610.0f / 16384.0f);
    return pow((0.8359375f + 18.8515625f * L_pow) / (1.0f + 18.6875f * L_pow),
               (2523.0f / 4096.0f) * 128.0f);
}

float PQToLinear(float V) {
    float v = saturate(V);
    if (!(v > 0.0f)) return 0.0f;
    float V_pow = pow(v, 1.0f / ((2523.0f / 4096.0f) * 128.0f));
    float num = max(V_pow - 0.8359375f, 0.0f);
    if (!(num > 0.0f)) return 0.0f;
    float den = max(18.8515625f - 18.6875f * V_pow, 1e-6f);
    return pow(num / den, 1.0f / (2610.0f / 16384.0f)) * 125.0f;
}

float3 HLGToLinear(float3 v) {
    float3 s = saturate(v);
    float3 low = (s * s) / 3.0f;
    float3 high = (exp((s - 0.55991073f) / 0.17883277f) + 0.28466892f) / 12.0f;
    float3 e = lerp(low, high, step(0.5f, s));
    float L_S = max(dot(e, float3(0.2627f, 0.6780f, 0.0593f)), 0.0f);
    return (L_S > 0.0f) ? (e * pow(L_S, 0.2f) * 12.5f) : float3(0.0f, 0.0f, 0.0f);
}

float3 SrgbToLinear(float3 c) {
    float3 s = max(c, 0.0f);
    float3 lo = s / 12.92f;
    float3 hi = pow(max((s + 0.055f) / 1.055f, 1e-6f), 2.4f);
    return (s <= 0.04045f) ? lo : hi;
}

float3 LinearToSrgb(float3 c) {
    float3 s = max(c, 0.0f);
    float3 lo = s * 12.92f;
    float3 hi = 1.055f * float3(
        (s.r > 0.0f) ? pow(s.r, 1.0f / 2.4f) : 0.0f,
        (s.g > 0.0f) ? pow(s.g, 1.0f / 2.4f) : 0.0f,
        (s.b > 0.0f) ? pow(s.b, 1.0f / 2.4f) : 0.0f) - 0.055f;
    return saturate((s <= 0.0031308f) ? lo : hi);
}

float3 GammaToLinear(float3 c, float g) {
    float3 s = max(c, 0.0f);
    return float3(
        (s.r > 0.0f) ? pow(s.r, g) : 0.0f,
        (s.g > 0.0f) ? pow(s.g, g) : 0.0f,
        (s.b > 0.0f) ? pow(s.b, g) : 0.0f);
}

float3 Rec709ToLinear(float3 c) {
    float3 s = max(c, 0.0f);
    float3 lo = s / 4.5f;
    float3 hi = pow(max((s + 0.099f) / 1.099f, 1e-6f), 1.0f / 0.45f);
    return (s < 0.081f) ? lo : hi;
}

// TransferFn enum: 0=Unknown, 1=SRGB, 2=Linear, 3=PQ, 4=HLG, 5=Gamma22, 6=Gamma28, 7=Rec709.
float3 DecodeEotf(float3 rgb, uint tf) {
    float3 out_rgb = rgb;
    if (tf == 3u) out_rgb = float3(PQToLinear(rgb.r), PQToLinear(rgb.g), PQToLinear(rgb.b));
    else if (tf == 4u) out_rgb = HLGToLinear(rgb);
    else if (tf == 1u) out_rgb = SrgbToLinear(rgb);
    else if (tf == 5u) out_rgb = GammaToLinear(rgb, 2.2f);
    else if (tf == 6u) out_rgb = GammaToLinear(rgb, 2.8f);
    else if (tf == 7u) out_rgb = Rec709ToLinear(rgb);
    return out_rgb;
}

float SignedCbrt(float v) {
    float av = abs(v);
    if (!(av > 1e-20f)) return 0.0f;
    float r = pow(av, 1.0f / 3.0f);
    return (v >= 0.0f) ? r : -r;
}

// Constant-OKLab-L negative-gamut compression (12-step binary search) + C1 highlight roll-off.
float3 GamutMapOkLabAdaptive(float3 rgb) {
    float minC = min(rgb.r, min(rgb.g, rgb.b));
    float maxC = max(rgb.r, max(rgb.g, rgb.b));
    if (minC >= 0.0f && maxC <= 1.0f) return rgb;
    if (!(maxC > 0.0f)) return float3(0.0f, 0.0f, 0.0f);

    if (minC < 0.0f) {
        float3 norm = rgb / maxC;
        float l = 0.4122214708f * norm.r + 0.5363325363f * norm.g + 0.0514459929f * norm.b;
        float m = 0.2119034982f * norm.r + 0.6806995451f * norm.g + 0.1073969566f * norm.b;
        float s = 0.0883024619f * norm.r + 0.2817188376f * norm.g + 0.6299787005f * norm.b;

        float l_ = SignedCbrt(l);
        float m_ = SignedCbrt(m);
        float s_ = SignedCbrt(s);

        float okL = 0.2104542553f * l_ + 0.7936177850f * m_ - 0.0040720468f * s_;
        float oka = 1.9779984951f * l_ - 2.4285922050f * m_ + 0.4505937099f * s_;
        float okb = 0.0259040371f * l_ + 0.7827717662f * m_ - 0.8086757660f * s_;

        if (!(okL > 0.0f)) {
            rgb = max(rgb, 0.0f);
        } else {
            float lo = 0.0f;
            float hi = 1.0f;
            [loop]
            for (int iter = 0; iter < 12; ++iter) {
                float mid = 0.5f * (lo + hi);
                float ta = oka * mid;
                float tb = okb * mid;
                float tl_ = okL + 0.3963377774f * ta + 0.2158037573f * tb;
                float tm_ = okL - 0.1055613458f * ta - 0.0638541728f * tb;
                float ts_ = okL - 0.0894841775f * ta - 1.2914855480f * tb;
                float tl = tl_ * tl_ * tl_;
                float tm = tm_ * tm_ * tm_;
                float ts = ts_ * ts_ * ts_;
                float tr  =  4.0767416621f * tl - 3.3077115913f * tm + 0.2309699292f * ts;
                float tg  = -1.2684380046f * tl + 2.6097574011f * tm - 0.3413193965f * ts;
                float tb2 = -0.0041960863f * tl - 0.7034186147f * tm + 1.7076147010f * ts;
                if (min(tr, min(tg, tb2)) >= -1e-6f) lo = mid;
                else hi = mid;
            }
            float fa = oka * lo;
            float fb = okb * lo;
            float fl_ = okL + 0.3963377774f * fa + 0.2158037573f * fb;
            float fm_ = okL - 0.1055613458f * fa - 0.0638541728f * fb;
            float fs_ = okL - 0.0894841775f * fa - 1.2914855480f * fb;
            float fl = fl_ * fl_ * fl_;
            float fm = fm_ * fm_ * fm_;
            float fs = fs_ * fs_ * fs_;
            float3 mappedNorm;
            mappedNorm.r =  4.0767416621f * fl - 3.3077115913f * fm + 0.2309699292f * fs;
            mappedNorm.g = -1.2684380046f * fl + 2.6097574011f * fm - 0.3413193965f * fs;
            mappedNorm.b = -0.0041960863f * fl - 0.7034186147f * fm + 1.7076147010f * fs;
            rgb = max(mappedNorm, 0.0f) * maxC;
        }
    }

    float peak = max(rgb.r, max(rgb.g, rgb.b));
    if (peak > 1.0f) {
        float excess = peak - 1.0f;
        float aw = 1.0f - 1.0f / (1.0f + 0.14f * excess * excess);
        float3 base = lerp(rgb / peak, min(rgb, 1.0f), 0.70f);
        rgb = lerp(base, (float3)1.0f, aw);
    }
    return saturate(rgb);
}

// Applies Spline (0), Colorimetric (1), or BT.2390-10 EETF (2) using packed float4 tone_map_params[4].
float3 ApplyToneMapping(float3 color, float4 tm[4]) {
    float contentPeak = max(tm[0].x, 1e-4f);
    float displayPeak = max(tm[0].y, 1e-4f);
    float srcPivot    = tm[0].z;
    float dstPivot    = tm[0].w;
    float pa = tm[1].x, pb = tm[1].y, qa = tm[1].z, qb = tm[1].w;
    float qc = tm[2].x, desatThresh = tm[2].y, desatStr = tm[2].z;
    uint mode = (uint)(tm[2].w + 0.5f);

    float L = dot(color, float3(0.2627f, 0.6780f, 0.0593f));
    if (L <= 0.0f) return color;
    float targetL = L;

    if (mode == 0u) {
        if (contentPeak <= displayPeak + 1e-5f) {
            return color;
        }
        float L_pq = LinearToPQ(L);
        float x = L_pq - srcPivot;
        float targetL_pq;
        if (x > 0.0f) {
            float contentPeakPq = LinearToPQ(contentPeak);
            x = min(x, contentPeakPq - srcPivot);
            targetL_pq = ((qa * x + qb) * x + qc) * x + dstPivot;
        } else {
            x = max(x, -srcPivot);
            targetL_pq = (pa * x + pb) * x + dstPivot;
        }
        float displayPeakPq = LinearToPQ(displayPeak);
        targetL = PQToLinear(clamp(targetL_pq, 0.0f, displayPeakPq));
    } else if (mode == 2u) {
        float srcMaxPq = LinearToPQ(contentPeak);
        float dstMaxPq = LinearToPQ(displayPeak);
        if (srcMaxPq > dstMaxPq && srcMaxPq > 1e-6f) {
            float E1 = LinearToPQ(L) / srcMaxPq;
            float maxE = dstMaxPq / srcMaxPq;
            float ks = max(1.5f * maxE - 0.5f, 0.0f);
            if (E1 > ks) {
                float T = saturate((E1 - ks) / max(1.0f - ks, 1e-6f));
                float T2 = T * T;
                float T3 = T2 * T;
                float h00 = 2.0f * T3 - 3.0f * T2 + 1.0f;
                float h10 = T3 - 2.0f * T2 + T;
                float h01 = -2.0f * T3 + 3.0f * T2;
                float E2 = h00 * ks + h10 * (1.0f - ks) + h01 * maxE;
                targetL = PQToLinear(clamp(E2 * srcMaxPq, 0.0f, dstMaxPq));
            }
        }
    }

    float ratio = targetL / L;
    float3 mapped = color * ratio;
    if (mode != 1u && ratio < desatThresh && desatThresh > 1e-6f) {
        float desatT = clamp((desatThresh - ratio) / desatThresh, 0.0f, 1.0f);
        float desat = pow(desatT, 1.5f) * desatStr;
        float luma = dot(mapped, float3(0.2627f, 0.6780f, 0.0593f));
        mapped = lerp(mapped, (float3)luma, desat);
    }
    return mapped;
}

// Half-texel centered 3D LUT fetch: uvw * ((N - 1) / N) + (0.5 / N).
float4 SampleLut3DCentered(Texture3D<float4> lut, SamplerState lin_samp, float3 rgb01) {
    uint dw = 1u, dh = 1u, dd = 1u;
    lut.GetDimensions(dw, dh, dd);
    float3 dims = max(float3((float)dw, (float)dh, (float)dd), float3(1.0f, 1.0f, 1.0f));
    float3 uvw = saturate(rgb01) * ((dims - 1.0f) / dims) + (0.5f / dims);
    return lut.SampleLevel(lin_samp, uvw, 0.0f);
}

#endif // QV7_TONE_MAP_COMMON_HLSLI
