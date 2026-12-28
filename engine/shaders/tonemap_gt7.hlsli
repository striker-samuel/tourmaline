// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#ifndef TOURMALINE_TONEMAP_GT7_HLSLI
#define TOURMALINE_TONEMAP_GT7_HLSLI

// ----- GT7 tonemapping (Polyphony Digital, SIGGRAPH 2025, MIT) -----
// Port of the SDR path of the official gt7_tone_mapping.cpp sample
// (gt7_tone_mapping.cpp v1.0 2025-08-10, Copyright (c) 2025
// Polyphony Digital Inc., MIT License):
// GTToneMappingCurveV2 (peak=2.5fb/250nits, alpha=0.25, mid=0.538,
// linearSection=0.444, toe=1.28) per-channel + ICtCp chroma preservation
// (blend 0.6, fade 0.98-1.16) + 1/2.5 SDR correction. Input is the
// exposure-scaled HDR (hdr * exposure, 1.0 == 100 nits); output is linear
// LDR 0..1 ready for the sRGB encode below. Applied in the working-space
// RGB (reference assumes Rec.2020; gamut mapping is approximate here).
float GT7Smooth(float edge0, float edge1, float x)
{
    float t = saturate((x - edge0) / (edge1 - edge0));
    return t * t * (3.0f - 2.0f * t);
}

// GTToneMappingCurveV2.fit for the SDR defaults (see constants above).
// k=(0.444-1)/(0.25-1)=0.7413333, kA=2.9633333, kB=-3.3733512,
// kC=-0.5395683, linearSection*peak=1.11.
float GT7CurveEval(float x)
{
    if (x <= 0.0f)
        return 0.0f;
    float shoulder = 2.9633333f + (-3.3733512f) * exp(x * (-0.5395683f));
    if (x < 1.11f)
    {
        float wLinear = GT7Smooth(0.0f, 0.538f, x);
        float toeMapped = 0.538f * pow(x / 0.538f, 1.28f);
        return (1.0f - wLinear) * toeMapped + wLinear * x;
    }
    return shoulder;
}

// ST-2084 PQ helpers rescaled to the GT framebuffer convention
// (1.0 fb == 100 nits). Mirrors eotfSt2084/inverseEotfSt2084.
float GT7InvPQ(float v)
{
    float y = saturate((v * 100.0f) / 10000.0f);
    float ym = pow(y, 0.1593017578125f);
    float num = 0.8359375f + 18.8515625f * ym;
    float den = 1.0f + 18.6875f * ym;
    return exp2(78.84375f * (log2(num) - log2(den)));
}
float GT7PQ(float n)
{
    n = saturate(n);
    float np = pow(n, 1.0f / 78.84375f);
    float l = max(np - 0.8359375f, 0.0f) / (18.8515625f - 18.6875f * np);
    return pow(l, 1.0f / 0.1593017578125f) * 100.0f; // 10000 nits / 100 fb
}
float3 GT7RgbToICtCp(float3 rgb)
{
    float l = (rgb.r * 1688.0f + rgb.g * 2146.0f + rgb.b * 262.0f) / 4096.0f;
    float m = (rgb.r * 683.0f + rgb.g * 2951.0f + rgb.b * 462.0f) / 4096.0f;
    float s = (rgb.r * 99.0f + rgb.g * 309.0f + rgb.b * 3688.0f) / 4096.0f;
    float lPQ = GT7InvPQ(l);
    float mPQ = GT7InvPQ(m);
    float sPQ = GT7InvPQ(s);
    return float3(
        (2048.0f * lPQ + 2048.0f * mPQ) / 4096.0f,
        (6610.0f * lPQ - 13613.0f * mPQ + 7003.0f * sPQ) / 4096.0f,
        (17933.0f * lPQ - 17390.0f * mPQ - 543.0f * sPQ) / 4096.0f);
}
float3 GT7ICtCpToRgb(float3 c)
{
    float l = c.x + 0.00860904f * c.y + 0.11103f * c.z;
    float m = c.x - 0.00860904f * c.y - 0.11103f * c.z;
    float s = c.x + 0.560031f * c.y - 0.320627f * c.z;
    float lLin = GT7PQ(l);
    float mLin = GT7PQ(m);
    float sLin = GT7PQ(s);
    return max(float3(
        3.43661f * lLin - 2.50645f * mLin + 0.0698454f * sLin,
        -0.79133f * lLin + 1.9836f * mLin - 0.192271f * sLin,
        -0.0259499f * lLin - 0.0989137f * mLin + 1.12486f * sLin), 0.0f);
}
float3 GT7Tonemap(float3 c)
{
    c = max(c, 0.0f);
    float3 ucs = GT7RgbToICtCp(c);
    float3 skewed = float3(GT7CurveEval(c.r), GT7CurveEval(c.g), GT7CurveEval(c.b));
    float3 skewedUcs = GT7RgbToICtCp(skewed);
    // I of grey 2.5fb (250 nits paper white) == 0.6025592.
    float chromaScale = 1.0f - GT7Smooth(0.98f, 1.16f, ucs.x / 0.6025592f);
    float3 scaledUcs = float3(skewedUcs.x, ucs.y * chromaScale, ucs.z * chromaScale);
    float3 scaledRgb = GT7ICtCpToRgb(scaledUcs);
    float3 blended = 0.4f * skewed + 0.6f * scaledRgb; // blendRatio 0.6
    return 0.4f * min(blended, 2.5f); // SDR correction 1/2.5, clamp to peak
}

float3 TonemapGT7Sdr(float3 c)
{
    // GT7's SDR reference uses a 2.5 framebuffer-unit peak before its
    // 1/2.5 output correction. Compensate the shared exposure on input
    // so switching from ACES does not dramatically darken midtones;
    // keep the reference curve and SDR output normalization unchanged.
    const float gt7ExposureCompensation = 2.5f;
    return GT7Tonemap(c * gt7ExposureCompensation);
}

#endif
