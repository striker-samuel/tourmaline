// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define TONEMAP_PASS
#include "common.hlsli"
#include "gpu_platform.hlsli"

struct PSIn
{
    float2 uv : TEXCOORD0;
};

struct PSOut
{
    float4 outColor : SV_Target0;
};

struct TonemapPush
{
    uint hdrTextureIndex;
    uint samplerIndex;
    float exposure;
    uint tonemapMode; // 0=Reinhard, 1=ACES, 2=Uncharted2, 3=GT7
    uint bloomTextureIndex; // 0xffffffff = disabled
    float bloomIntensity;
    uint debugView; // 0=scene, 1=motion vectors
    uint motionTextureIndex; // 0xffffffff = disabled
    float motionDebugScale;
    uint gammaEncode; // 1 = write encoded bytes (UNORM LDR target), 0 = linear into the sRGB swapchain
    uint aoTextureIndex; // half-res SSAO, 0xffffffff = disabled
    float aoIntensity;
    uint lutTextureIndex; // 1024x32 LUT strip (32^3), 0xffffffff = disabled
    float lutIntensity;
    float2 jitterDelta; // debugView 1: (prevJitter - currJitter) UV, stripped
                        // so the motion visualizer shows TRUE motion
    // Sub-rect source window (element stacking, see the C++ mirror in
    // tonemap.h): xy = min uv, zw = max uv of the sampled rect of the
    // (possibly larger) HDR image - the render-area 0..1 uv remaps into
    // this window before every sample. (0,0,1,1) = full image (identity).
    float4 srcUvWindow;
    // Clipping debug views (debugView 2..4): display-encoded SDR luma
    // thresholds (C++ mirror: tonemap.h TonemapPush - layout-identical
    // appended tail).
    float shadowClipThreshold;
    float highlightClipThreshold;
    float displayRedGain;
    float displayGreenGain;
    float displayBlueGain;
    float displayBrightness;
    uint displayTestPattern;
    uint pointSamplerIndex;   // nearest/clamp sampler for the motion texture (debugView 1)
    float2 motionTexelSize;   // motion image size in texels (UV -> pixels scale)
    uint lensFlareTextureIndex; // immutable optical LUT, 0xffffffff = disabled
    float lensFlareIntensity;
};

GPU_PUSH(TonemapPush, tp);

// ----- helpers -----
float3 Reinhard(float3 c)
{
    return c / (c + 1.0f);
}

// ACES approx (Hill) – handles HDR > 10k lux
float3 ACESFilm(float3 x)
{
    float a = 2.51f;
    float b = 0.03f;
    float c = 2.43f;
    float d = 0.59f;
    float e = 0.14f;
    return saturate((x*(a*x+b))/(x*(c*x+d)+e));
}

float3 Uncharted2Tonemap(float3 x)
{
    float A = 0.15f; float B = 0.50f; float C = 0.10f;
    float D = 0.20f; float E = 0.02f; float F = 0.30f;
    return ((x*(A*x+C*B)+D*E)/(x*(A*x+B)+D*F))-E/F;
}
float3 Uncharted2(float3 c)
{
    float3 curr = Uncharted2Tonemap(c * 2.0f);
    float3 whiteScale = 1.0f / Uncharted2Tonemap(float3(11.2f,11.2f,11.2f));
    return curr * whiteScale;
}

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

// SDR-only preview: upper band is a 10-step linear gray ramp,
// lower band displays black, white, and Rec.709 primaries/secondaries.
// The pattern bypasses exposure, tonemapping and the artistic LUT.
float3 DisplayCalibrationPattern(float2 uv)
{
    if (uv.y < 0.5f)
    {
        float gray = floor(saturate(uv.x) * 9.999f) / 9.0f;
        return gray.xxx;
    }
    uint patch = min((uint)(saturate(uv.x) * 8.0f), 7u);
    if (patch == 0u) return float3(0, 0, 0);
    if (patch == 1u) return float3(1, 1, 1);
    if (patch == 2u) return float3(1, 0, 0);
    if (patch == 3u) return float3(0, 1, 0);
    if (patch == 4u) return float3(0, 0, 1);
    if (patch == 5u) return float3(1, 1, 0);
    if (patch == 6u) return float3(0, 1, 1);
    return float3(1, 0, 1);
}

float3 ApplyDisplayCalibration(float3 linearSdr)
{
    float3 gains = max(float3(tp.displayRedGain, tp.displayGreenGain,
                               tp.displayBlueGain), 0.0f);
    return saturate(linearSdr * gains * max(tp.displayBrightness, 0.0f));
}

float3 Tonemap(float3 c, uint mode)
{
    if (mode == 0) return Reinhard(c);
    if (mode == 2) return Uncharted2(c);
    if (mode == 3)
    {
        // GT7's SDR reference uses a 2.5 framebuffer-unit peak before its
        // 1/2.5 output correction. Compensate the shared exposure on input
        // so switching from ACES does not dramatically darken midtones;
        // keep the reference curve and SDR output normalization unchanged.
        const float gt7ExposureCompensation = 2.5f;
        return GT7Tonemap(c * gt7ExposureCompensation);
    }
    return ACESFilm(c); // default 1 = ACES
}

float3 HsvToRgb(float3 c)
{
    float4 K = float4(1.0, 2.0 / 3.0, 1.0 / 3.0, 3.0);
    float3 p = abs(frac(c.xxx + K.xyz) * 6.0 - K.www);
    return c.z * lerp(K.xxx, saturate(p - K.xxx), c.y);
}

// Artistic grading: TPP-style 32x32x32 LUT stored as a 1024x32 strip (32
// tiles along x, blue = tile, red = column, green = row). The strip bytes
// are sRGB-encoded (authored in Photoshop) and the texture uses an _SRGB
// view, so sampling lands in linear space - the grading composites in
// linear, pre-encode. The sampler is linear/clamp (tp.samplerIndex).
float3 SampleLut(float3 c)
{
    c = saturate(c);
    float blue = c.b * 31.0f;
    float tile = floor(blue);
    float fracB = blue - tile;
    Texture2D lut = textures[NonUniformResourceIndex(tp.lutTextureIndex)];
    SamplerState smp = samplers[NonUniformResourceIndex(tp.samplerIndex)];
    float2 uv0 = float2((tile * 32.0f + c.r * 31.0f + 0.5f) / 1024.0f,
                        (c.g * 31.0f + 0.5f) / 32.0f);
    float2 uv1 = float2(uv0.x + 32.0f / 1024.0f, uv0.y);
    float3 a = lut.Sample(smp, uv0).rgb;
    float3 b = lut.Sample(smp, uv1).rgb;
    return lerp(a, b, fracB);
}

// Lens flares reuse the existing thresholded, blurred HDR bloom image. Each
// affine reflection maps a highlight to a different point along the optical
// axis; the radial halo is aspect-correct. All taps stay inside this layer's
// source window, and fade out before crossing the viewport edge (no wrapping).
float3 FlareBrightTap(Texture2D bright, SamplerState smp, float2 localUv)
{
    float2 edge = min(localUv, 1.0f - localUv);
    float fade = smoothstep(0.0f, 0.06f, min(edge.x, edge.y));
    float2 sourceUv = lerp(tp.srcUvWindow.xy, tp.srcUvWindow.zw, saturate(localUv));
    return SanitizeHdr(bright.SampleLevel(smp, sourceUv, 0).rgb) * fade;
}

// The original CC0 RGBA8 atlas stores a chromatic gradient in row zero
// and an annular aperture falloff in row one. Sample texel centers in Y,
// and keep X within the center of the end texels (16x2 texture).
float3 FlareProfile(Texture2D profile, SamplerState smp, float t, float row)
{
    return profile.SampleLevel(smp, float2((saturate(t) * 15.0f + 0.5f) / 16.0f, row), 0).rgb;
}

float3 LensFlare(float2 localUv, float aspect)
{
    Texture2D bright = textures[NonUniformResourceIndex(tp.bloomTextureIndex)];
    Texture2D profile = textures[NonUniformResourceIndex(tp.lensFlareTextureIndex)];
    SamplerState smp = samplers[NonUniformResourceIndex(tp.samplerIndex)];
    float2 centered = localUv - 0.5f;
    float2 aspectScale = float2(aspect, 1.0f);
    float radius = length(centered * aspectScale);
    float3 flare = float3(0, 0, 0);
    const float scales[3] = { 1.65f, 0.85f, 0.45f };
    const float weights[3] = { 0.55f, 0.32f, 0.13f };
    [unroll]
    for (uint i = 0; i < 3; ++i)
    {
        float2 ghostUv = 0.5f - centered * scales[i];
        float t = saturate(length(ghostUv - 0.5f) * 1.41421356f);
        float3 tint = FlareProfile(profile, smp, frac(t * 0.5f + float(i) / 3.0f), 0.25f);
        flare += FlareBrightTap(bright, smp, ghostUv) * tint * weights[i];
    }

    // Offset the mirrored sample radially to form a halo around a bright
    // source. The safe denominator keeps the exact optical center finite.
    float2 axis = centered / max(radius, 1e-5f);
    float2 haloUv = 0.5f - centered + axis * 0.28f;
    float3 haloTint = FlareProfile(profile, smp, radius / 0.7f, 0.75f);
    flare += FlareBrightTap(bright, smp, haloUv) * haloTint *
             (0.35f * smoothstep(0.0f, 0.06f, radius));
    return SanitizeHdr(flare);
}

PSOut mainPS(PSIn IN)
{
    PSOut OUT;
    uint hdrIdx = tp.hdrTextureIndex;
    uint smpIdx = tp.samplerIndex;
    float exposure = tp.exposure;
    uint mode = tp.tonemapMode;

    // Sub-rect source window (element stacking): the fullscreen triangle's
    // uv spans 0..1 across THIS PASS's render area; a layered caller (a
    // shared full-window HDR with per-viewport layers) needs the pass's
    // pixels to sample the matching SUB-RECT of the source image instead.
    // The window carries texel centers, so linear taps never bleed the
    // content just outside the rect. Full-image layers pass (0,0,1,1).
    const float2 uv = lerp(tp.srcUvWindow.xy, tp.srcUvWindow.zw, IN.uv);

    // Motion vector debug view: direction -> hue, magnitude -> intensity.
    // Replaces the scene composite entirely while enabled. The raw vectors
    // include the temporal-jitter delta (non-zero on a still camera with
    // T2x/DLSS active - required for their reprojection); strip it so the
    // view shows TRUE motion only.
    if (tp.debugView == 1 && tp.motionTextureIndex != 0xffffffff && tp.motionTextureIndex < 100000)
    {
        // Point-sample the velocity buffer at the FULL-frame uv (the motion
        // image is always full-extent; the HDR srcUvWindow remap is wrong
        // for it on stacked/sub-rect layers, and a linear tap bleeds motion
        // across depth silhouettes - the "misaligned texture" artifact).
        float2 v = textures[NonUniformResourceIndex(tp.motionTextureIndex)]
            .Sample(samplers[NonUniformResourceIndex(tp.pointSamplerIndex)], IN.uv).rg;
        v = v - tp.jitterDelta;
        // UV delta -> screen pixels, then a readable magnitude ramp. The
        // scale slider is now "max pixels shown at full brightness".
        float mag = saturate(length(v * tp.motionTexelSize) / tp.motionDebugScale);
        float hue = atan2(v.y, v.x) * 0.15915494 + 0.5; // /2pi + 0.5
        float3 rgb = HsvToRgb(float3(hue, 1.0, mag));
        OUT.outColor = float4(tp.gammaEncode ? SrgbEncode(rgb) : rgb, 1.0f);
        return OUT;
    }

    float3 hdr = float3(0,0,0);
    if (hdrIdx != 0xffffffff && hdrIdx < 100000)
        // Sanitize: a stale/foreign +inf texel in the RGBA16F target turns
        // Reinhard/ACES into inf/inf = NaN -> saturate(NaN) = 0 (black
        // blocks); same discipline as bloom_down's tap clamp.
        hdr = SanitizeHdr(textures[NonUniformResourceIndex(hdrIdx)].Sample(samplers[NonUniformResourceIndex(smpIdx)], uv).rgb);

    if (tp.debugView == 5u)
    {
        OUT.outColor = float4(hdr, 1.f);
        return OUT;
    }
    // SSAO composite (half-res AO, bilinearly upscaled by the sampler).
    // Pre-bloom, pre-tonemap; disabled when index is 0xffffffff.
    // NOTE: this app consumes SSAO in the opaque lighting pass instead
    // (default_lit.frag.hlsl + ao.hlsli, depth-guided upsample); this path is
    // dormant here. The plain bilinear tap below has no depth authority —
    // it would leak AO across geometry/sky silhouettes if ever reused.
    if (tp.aoTextureIndex != 0xffffffff && tp.aoTextureIndex < 100000 && tp.aoIntensity > 0.0f)
    {
        float ao = textures[NonUniformResourceIndex(tp.aoTextureIndex)].Sample(samplers[NonUniformResourceIndex(smpIdx)], uv).r;
        hdr *= lerp(1.0f, saturate(ao), saturate(tp.aoIntensity));
    }

    // Bloom composite (HDR add, pre-tonemap). Disabled when index is 0xffffffff.
    if (tp.bloomTextureIndex != 0xffffffff && tp.bloomTextureIndex < 100000 && tp.bloomIntensity > 0.0f)
    {
        float3 bloom = textures[NonUniformResourceIndex(tp.bloomTextureIndex)].Sample(samplers[NonUniformResourceIndex(smpIdx)], uv).rgb;
        hdr += bloom * tp.bloomIntensity;
    }

    // Optical artifacts belong in linear HDR, not on the graded SDR/UI.
    // The same bloom input/barrier is reused; no extra render target or pass.
    if (tp.debugView == 0u && tp.displayTestPattern == 0u &&
        tp.bloomTextureIndex < 100000u && tp.lensFlareTextureIndex < 100000u &&
        tp.lensFlareIntensity > 0.0f)
    {
        // Fullscreen-triangle UV derivatives describe THIS render area, not
        // the potentially larger source image (split/stacked viewport safe).
        float aspect = abs(ddy(IN.uv.y)) / max(abs(ddx(IN.uv.x)), 1e-6f);
        hdr = SanitizeHdr(hdr + LensFlare(IN.uv, aspect) * tp.lensFlareIntensity);
    }

    float3 mapped = Tonemap(hdr * exposure, mode);
    if (tp.lutTextureIndex != 0xffffffff && tp.lutTextureIndex < 100000 && tp.lutIntensity > 0.0f)
        mapped = lerp(mapped, SampleLut(mapped), saturate(tp.lutIntensity));

    // Test colors are defined in linear SDR, independent of scene exposure,
    // chosen tone curve, bloom, and LUT. Apply the same display trims.
    if (tp.displayTestPattern != 0u)
        mapped = DisplayCalibrationPattern(IN.uv);
    mapped = ApplyDisplayCalibration(mapped);

    // Clipping debug views (2 = combined, 3 = shadows, 4 = highlights):
    // inspect the FINAL image — after exposure, bloom, tonemap AND LUT
    // grading, the exact pixels the player sees. The comparison runs in
    // display-encoded SDR space (sRGB luma) so the thresholds correspond
    // approximately to VISIBLE brightness. BLUE flags luma at/below the
    // shadow threshold (crushed shadows), RED at/above the highlight
    // threshold (clipped highlights); everything else keeps its normal
    // color. This is a NEAR-CLIPPING WARNING, not a proof of irreversible
    // loss: a legitimately black surface flags blue and a legitimately
    // white one flags red (hard pre-saturate channel clipping could be
    // flagged separately if ever needed).
    if (tp.debugView >= 2u && tp.debugView <= 4u)
    {
        float3 displayRgb = SrgbEncode(saturate(mapped));
        float luma = dot(displayRgb, float3(0.2126f, 0.7152f, 0.0722f));
        bool dark = luma <= tp.shadowClipThreshold;
        bool bright = luma >= tp.highlightClipThreshold;
        float3 result = saturate(mapped);
        if (dark && tp.debugView != 4u)
            result = float3(0.0f, 0.0f, 1.0f); // blue = crushed shadows
        if (bright && tp.debugView != 3u)
            result = float3(1.0f, 0.0f, 0.0f); // red = clipped highlights
        // Same encode convention as the scene path below (linearity is
        // irrelevant for the flat markers, but the in-range pixels keep
        // their exact normal output).
        OUT.outColor = float4(
            tp.gammaEncode ? SrgbEncode(result) : result, 1.0f);
        return OUT;
    }

    // sRGB swapchain: store linear, the hardware encodes. Only the UNORM
    // SMAA ldr target (gammaEncode) needs the curve applied here.
    float3 ldr = tp.gammaEncode ? SrgbEncode(mapped) : saturate(mapped);
    OUT.outColor = float4(ldr, 1.0f);
    return OUT;
}
