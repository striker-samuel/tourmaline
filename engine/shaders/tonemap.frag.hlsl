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
    uint debugView; // 0=scene, 1=motion, 2..4=clipping, 5=linear, 6=depth, 7=ray world, 8/9=probe, 10/11=Forward+
    uint debugTextureIndex; // 0xffffffff = disabled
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
    uint pointSamplerIndex;   // nearest/clamp sampler for motion and depth
    float2 motionTexelSize;   // motion image size in texels (UV -> pixels scale)
    uint lensFlareTextureIndex; // immutable optical LUT, 0xffffffff = disabled
    float lensFlareIntensity;
    float2 sunUv;
    GPU_PTR_READ(ForwardPlusTileCountBuffer) tileCounts; // 136
    GPU_PTR_READ(ForwardPlusTileIndexBuffer) tileIndices;
    GPU_PTR_READ(ForwardPlusLightBuffer) tileLights;
    GPU_PTR_READ(FrameUniforms) tileFrame;
    uint tileWidth, tileHeight, tileSize, tileColumns, tileCapacity, tileLightCount;
};

GPU_PUSH(TonemapPush, tp);

float3 CameraColor(uint bits)
{
    float3 c = float3(bits & 255u, (bits >> 8u) & 255u, (bits >> 16u) & 255u) / 255.0f;
    return c * c;
}

// Use TLAS depth, not the raster G-buffer. Proxy surfaces can be several
// metres away from the raster hit. No temporal history to smear on camera cuts.
float3 ProbeInspection(float2 uv)
{
    uint id = NonUniformResourceIndex(tp.debugTextureIndex);
    uint w, h;
    textures[id].GetDimensions(w, h);
    int2 last = int2(w, h) - 1;
    int2 p = clamp(int2(uv * float2(w, h)), 0, last);
    uint center = asuint(textures[id].Load(int3(p, 0)).r);
    uint depth = center >> 24u;
    float3 color = CameraColor(center);
    if (tp.debugView == 8u || depth == 126u)
        return color;

    float3 sum = color;
    float weight = 1.0f;
    // A one-path estimate often alternates between black and nearly
    // white in an interior. Reject geometric edges, not that variance.
    [loop] for (int y = -3; y <= 3; ++y)
    [loop] for (int x = -3; x <= 3; ++x)
    {
        int2 q = p + int2(x, y);
        if ((x == 0 && y == 0) || any(q < 0) || any(q > last))
            continue;
        uint tap = asuint(textures[id].Load(int3(q, 0)).r);
        int delta = int(tap >> 24u) - int(depth);
        if (abs(delta) > 1)
            continue;
        float3 c = CameraColor(tap);
        float k = exp2(-0.17f * (x*x + y*y) - 1.5f * abs(delta));
        sum += c * k;
        weight += k;
    }
    return sum / weight;
}

float3 ForwardPlusOverlay(float2 uv, float3 hdr)
{
    float luma = dot(hdr, float3(0.2126f, 0.7152f, 0.0722f)) * tp.exposure;
    float3 base = 0.26f * luma / (1.0f + luma);
    if (!tp.tileSize || !tp.tileColumns)
        return base;
    uint2 size = uint2(tp.tileWidth, tp.tileHeight);
    uint2 pixel = min(uint2(uv * float2(size)), size - 1u);
    uint2 tile = pixel / tp.tileSize;
    uint row = tile.y * tp.tileColumns + tile.x;
    if (row >= MAX_FP_TILES)
        return base;
    uint slots = FpTileLightSlots(tp.tileCapacity);
    // Upper 16 bits and the dedicated tail slots are reflection probes.
    uint n = min(tp.tileCounts.Get().counts[row] & 65535u, slots);
    uint work = n;
    if (tp.debugView == 10u)
    {
        // Test the depth receiver against each candidate. The separate
        // tiles view deliberately shows the pre-rejection list instead.
        float z = textures[NonUniformResourceIndex(tp.debugTextureIndex)].Load(int3(pixel, 0)).r;
        if (z <= 0.0f || n == 0u)
            return base;
        float2 ndc = (float2(pixel) + 0.5f) * (2.0f / float2(size)) - 1.0f;
        FrameUniforms frame = tp.tileFrame.Get();
        float4 v = mul(frame.invProj, float4(ndc, z, 1.0f));
        float3 local = mul((float3x3)frame.invView, v.xyz / max(v.w, 1e-9f));
        precise float3 world = frame.cameraOriginHigh.xyz + (frame.cameraOriginLow.xyz + local);
        work = 0u;
        uint start = row * (slots + MAX_FP_PROBE_TILE_SLOTS);
        [loop] for (uint i = 0u; i < n; ++i)
        {
            uint index = tp.tileIndices.Get().indices[start + i];
            if (index >= tp.tileLightCount)
                continue;
            ForwardPlusLight light = tp.tileLights.Get().lights[index];
            float3 offset = world - light.position;
            float radius = length(offset);
            if ((light.range > 0.0f && radius > light.range) || light.intensity <= 0.0f)
                continue;
            if (light.type == 1 && dot(offset, normalize(light.direction)) < radius * cos(light.outerAngle))
                continue;
            ++work;
            work += (light.shadowMapIndex >= 0 && light.shadowTile >= 0) ? 2u : 0u;
            work += (light.type == 1 && light.cookieIndex >= 0) ? 1u : 0u;
            work += light.functionType > 0 ? 1u : 0u;
        }
    }
    float3 yellow = float3(1.0f, 0.74f, 0.015f);
    float3 heat = work < 4u ? lerp(float3(0.02f, 0.68f, 0.16f), yellow, (float(work)-1.0f)/3.0f)
                            : lerp(yellow, float3(1, 0.03f, 0.01f), saturate((float(work)-4.0f)/4.0f));
    if (tp.debugView == 11u && n == slots)
        heat = float3(1, 0, 0.7f);
    float3 color = work ? base * 0.65f + heat * 0.75f : base;
    if (tp.debugView == 11u && any(pixel % tp.tileSize == 0u))
        color = lerp(color, 0.38f.xxx, 0.22f);
    return color;
}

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

// Sun-driven anamorphic streak and internal lens reflections. Observe the
// visible source through the same HDR window as the scene. The blurred
// highlight stabilizes thin foliage, the sharp core rejects occluded suns.
float3 LensFlare(float2 uv, float aspect)
{
    SamplerState smp = samplers[NonUniformResourceIndex(tp.samplerIndex)];
    float2 sampleUv = lerp(tp.srcUvWindow.xy, tp.srcUvWindow.zw, tp.sunUv);
    float3 core = SanitizeHdr(textures[tp.hdrTextureIndex].SampleLevel(smp, sampleUv, 0).rgb);
    float3 glow = SanitizeHdr(textures[tp.bloomTextureIndex].SampleLevel(smp, sampleUv, 0).rgb);
    float2 edge = min(tp.sunUv, 1.0f - tp.sunUv);
    float fade = smoothstep(0.0f, 0.045f, min(edge.x, edge.y));
    float luma = dot(core, float3(0.2126f, 0.7152f, 0.0722f));
    float strength = fade * smoothstep(0.22f, 1.25f, luma * tp.exposure);
    [branch] if (strength <= 0.0f)
        return 0.0f;

    float2 scale = float2(aspect, 1.0f);
    float2 axis = (tp.sunUv - 0.5f) * scale;
    float2 p = (uv - 0.5f) * scale;
    float2 d = abs(p - axis);
    // Warm white hairline, broad blue glass and two displaced cyan lobes.
    float3 streak = float3(0.74f, 0.91f, 1.0f) * exp2(-650.0f * d.y - 5.2f * d.x);
    streak += float3(0.08f, 0.27f, 0.61f) * exp2(-102.0f * d.y - 4.1f * d.x);
    float2 lobe = float2((d.x - 0.22f) * 9.0f, d.y * 206.0f);
    streak += float3(0.06f, 0.24f, 0.46f) * exp2(-dot(lobe, lobe));

    Texture2D profile = textures[tp.lensFlareTextureIndex];
    float3 ghosts = 0.0f;
    const float3 centers = float3(0.42f, -0.53f, -1.32f);
    const float3 widths = float3(0.024f, 0.058f, 0.125f);
    [unroll] for (uint i = 0; i < 3; ++i)
    {
        float r = length(p - centers[i] * axis) / widths[i];
        float ring = saturate(1.0f - abs(r - 0.82f) * 9.0f);
        float3 tint = profile.SampleLevel(smp, float2(0.15f + 0.33f * i, 0.25f), 0).rgb;
        ghosts += tint * (0.12f * ring * ring + 0.18f * saturate(1.0f - r * r));
    }
    float3 halo = profile.SampleLevel(smp,
        float2(0.03125f + 0.9375f * saturate(length(p + axis) * 3.2f), 0.75f), 0).rgb;
    float3 color = 0.55f * glow + 0.45f * core;
    // Keep an overexposed sun from bleaching the entire frame.
    color /= max(1.0f, max(color.r, max(color.g, color.b)) * tp.exposure);
    return strength * color * (streak + ghosts + 0.11f * halo);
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

    if ((tp.debugView == 8u || tp.debugView == 9u) && tp.debugTextureIndex < 100000u)
    {
        float3 color = ProbeInspection(IN.uv);
        OUT.outColor = float4(tp.gammaEncode ? SrgbEncode(color) : color, 1.0f);
        return OUT;
    }
    if (tp.debugView == 7u && tp.debugTextureIndex < 100000u)
    {
        float v = textures[NonUniformResourceIndex(tp.debugTextureIndex)]
            .Sample(samplers[NonUniformResourceIndex(tp.pointSamplerIndex)], IN.uv).r;
        // Inverse of EncodeCameraRGB. Point sampling is required before unpacking.
        float3 color = CameraColor(uint(v));
        OUT.outColor = float4(tp.gammaEncode ? SrgbEncode(color) : color, 1.0f);
        return OUT;
    }

    // Reverse-Z stores near / distance. Spread 16 stops across grayscale
    // while preserving clear depth (0) and the near plane (1) exactly.
    if (tp.debugView == 6u && tp.debugTextureIndex < 100000u)
    {
        float depth = textures[NonUniformResourceIndex(tp.debugTextureIndex)]
            .Sample(samplers[NonUniformResourceIndex(tp.pointSamplerIndex)], IN.uv).r;
        float value = log2(1.0f + 65535.0f * saturate(depth)) / 16.0f;
        float3 gray = value.xxx;
        OUT.outColor = float4(tp.gammaEncode ? SrgbEncode(gray) : gray, 1.0f);
        return OUT;
    }

    // Motion vector debug view: direction -> hue, magnitude -> intensity.
    // Replaces the scene composite entirely while enabled. The raw vectors
    // include the temporal-jitter delta (non-zero on a still camera with
    // T2x/DLSS active - required for their reprojection); strip it so the
    // view shows TRUE motion only.
    if (tp.debugView == 1 && tp.debugTextureIndex != 0xffffffff && tp.debugTextureIndex < 100000)
    {
        // Point-sample the velocity buffer at the FULL-frame uv (the motion
        // image is always full-extent; the HDR srcUvWindow remap is wrong
        // for it on stacked/sub-rect layers, and a linear tap bleeds motion
        // across depth silhouettes - the "misaligned texture" artifact).
        float2 v = textures[NonUniformResourceIndex(tp.debugTextureIndex)]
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

    if (tp.debugView == 10u || tp.debugView == 11u)
    {
        float3 color = ForwardPlusOverlay(uv, hdr);
        OUT.outColor = float4(tp.gammaEncode ? SrgbEncode(color) : color, 1.0f);
        return OUT;
    }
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
    if ((tp.debugView == 0u || (tp.debugView >= 2u && tp.debugView <= 4u)) &&
        tp.displayTestPattern == 0u &&
        hdrIdx < 100000u && tp.bloomTextureIndex < 100000u && tp.lensFlareTextureIndex < 100000u &&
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
