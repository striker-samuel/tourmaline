// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define TERRAIN_NOPC
#define TERRAIN_WATER
#include "light.hlsli"
#include "common.hlsli"
#include "environment.hlsli"
#include "shadows.hlsli"
#include "terrain_push.hlsli"
#include "terrain_shadow.hlsli"
#include "terrain_grain.hlsli"

struct WaterIn {
    float4 pos : SV_Position;
    [[vk::location(0)]] float3 worldPos : TEXCOORD0;
    [[vk::location(1)]] nointerpolation float3 skyScale : TEXCOORD1;
    // At grazing angles a thin triangle may cover only one MSAA sample.
    // Keep the palette inside that triangle so extinction cannot extrapolate
    // below zero and amplify light exponentially. Leave position and its
    // derivatives at pixel centres for wave filtering.
    [[vk::location(2)]] centroid float4 deep : TEXCOORD2;
    [[vk::location(3)]] centroid float4 shallows : TEXCOORD3;
    [[vk::location(4)]] float4 river : TEXCOORD4;
    [[vk::location(5)]] float4 flow : TEXCOORD5;
};

// Ripples animate shading on fixed geometry. By design they emit no
// wave motion vectors. Temporal passes retain the opaque prepass velocity.

// Air to fresh water. Unpolarized parallel and perpendicular components.
// The same indices determine the refracted view ray and its radiance scale.
static const float kEta = 1.0f / 1.333f;
static const float kInvPi = 1.0f / 3.14159265f;

float WaterCosT(float cosI)
{
    return sqrt(1.0f - kEta * kEta * (1.0f - cosI * cosI));
}

float WaterFresnel(float cosI)
{
    float cosT = WaterCosT(cosI);
    float rs = (kEta * cosI - cosT) / (kEta * cosI + cosT);
    float rp = (cosI - kEta * cosT) / (cosI + kEta * cosT);
    return 0.5f * (rs * rs + rp * rp);
}

// Cook-Torrance with correlated Smith masking. Include the incident cosine.
// Broadening the normalized GGX distribution preserves the sun's energy as
// the waves become subpixel. The solar disc subtends half its angle in H.
float WaterSun(float3 N, float3 V, float3 L, float NoV, float alpha2, float discCos)
{
    float NoL = saturate(dot(N, L));
    float3 H = (V + L) * rsqrt(max(dot(V + L, V + L), 1e-8f));
    float NoH = saturate(dot(N, H));
    float VoH = saturate(dot(V, H));
    float a2 = alpha2 + (discCos > 0.0f ? 0.5f * (1.0f - discCos) : 0.0f);
    float d = (1.0f - NoH * NoH) + NoH * NoH * a2;
    float D = kInvPi * a2 / (d * d);
    float gv = NoL * sqrt(NoV * NoV * (1.0f - alpha2) + alpha2);
    float gl = NoV * sqrt(NoL * NoL * (1.0f - alpha2) + alpha2);
    return WaterFresnel(VoH) * D * (0.5f * NoL / max(gv + gl, 1e-5f));
}

// Use the same sky radiance scale as the scene IBL. The sky dome also
// contains the direct sun and its halo, so sampling it here would add
// a second highlight on top of the microfacet lobe.
float3 WaterSky(float3 R, EnvironmentFrameData env, float3 skyScale)
{
    if (env.fogEndAndFlags.y < 0.5f)
        return 0;
    return EvaluateSkyGradient(float3(R.x, abs(R.y), R.z), env) * skyScale;
}

// Gravity wave dispersion, omega^2 = g k. Cross-seas and phase modulation
// break up long regular wave trains. Fade before the wavelength aliases.
float2 Wave(float2 p, float footprint, float2 dir, float wavelength, float t, float phase)
{
    float k = 6.2831853f / wavelength;
    float a = dot(p, dir) * k - sqrt(9.81f * k) * t + phase;
    float fade = 1.0f - smoothstep(0.13f, 0.5f, footprint / wavelength);
    return dir * fade * cos(a);
}

// Advect different bands along the wind. Stretch the crests across
// the flow and rotate each lattice to break up parallel wave trains.
float2 Ripple(float2 p, float footprint, float2 wind, float spacing, float speed, float time)
{
    float2 crossWind = float2(-wind.y, wind.x);
    float2 q = float2(dot(p, wind) - time * speed, dot(p, crossWind) * 0.39f);
    float2 gradient = TerrainGrain(q, footprint, spacing, float2(0.8f, 0.6f)).yz;
    return wind * gradient.x + crossWind * (0.39f * gradient.y);
}

// A steep change in the wave normal can sweep the mirror lookup across a
// sunlit ridge in one pixel. Integrate along the projected vertical, where
// slope changes at grazing incidence stretch the reflection most. Filter
// coverage together with radiance so a gap still admits the sky.
float4 WaterMirror(float2 uv, float2 stride)
{
    float4 sum = 4.0f * textures[NonUniformResourceIndex(pcT.waterReflection)].SampleLevel(
        samplers[2], uv, 0);
    [unroll]
    for (int i = 1; i <= 3; ++i)
    {
        float2 delta = float(i) * stride;
        sum += float(4 - i) * (
            textures[NonUniformResourceIndex(pcT.waterReflection)].SampleLevel(samplers[2], uv - delta, 0) +
            textures[NonUniformResourceIndex(pcT.waterReflection)].SampleLevel(samplers[2], uv + delta, 0));
    }
    return sum * (1.0f / 16.0f);
}

[earlydepthstencil]
float4 mainPS(WaterIn input) : SV_Target0
{
    FrameUniforms frame = pcT.frameUniforms.Get();
    EnvironmentFrameData env = frame.env;
    float3 P = input.worldPos;
    float2 p = P.xz;
    float2 uv = (p - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
    const bool river = pcT.waterModel == WATER_RIVER;
    const bool ocean = pcT.waterModel == WATER_OCEAN;
    bool onMap = all(uv >= 0.0f) && all(uv <= 1.0f);
    float ground = pcT.baseY + TerrainHeight01(pcT.atlasSlot, saturate(uv)) * pcT.range;
    float depth = max(P.y - ground, 0.0f);
    if (ocean && !onMap)
        depth += length(uv - saturate(uv)) / pcT.invWorldSize * 0.08f;
    float distanceToEye = length(frame.cameraPos - P);
    float3 V = (frame.cameraPos - P) / max(distanceToEye, 0.0001f);
    float3 L = normalize(env.sunDirection.xyz + 1e-9f);
    float t = frame.time;
    float footprint = max(length(ddx(p)), length(ddy(p)));
    [branch] if (pcT.waterModel == WATER_SWASH)
    {
        // World-anchored, procedural foam texture. The swash advances and
        // breaks into smaller bubbles before the following wave arrives.
        t *= input.flow.w;
        float band = input.river.z;
        float2 coast = input.river.xy;
        float swell = TerrainGrain(coast, footprint, 13.f, float2(.8f,.6f)).x;
        // Two oblique wave trains break at different points along the
        // contour. The slower swell leaves gaps between groups of breakers.
        float wave = sin(t * 1.65f - dot(coast, float2(.13f,.073f)) + swell * 4.f);
        float set = sin(t * .71f + dot(coast, float2(.053f,-.092f)) - swell * 2.f);
        float strength = smoothstep(-.85f,.55f,set + .45f * swell);
        float runup = .5f + .36f * wave + .14f * set;
        float lace = TerrainGrain(p + .34f * runup, footprint, 1.3f, float2(.6f,-.8f)).x;
        float bubbles = TerrainGrain(p - .16f * runup, footprint, .34f, float2(.96f,.28f)).x;
        float patches = TerrainGrain(p, footprint, 4.7f, float2(.28f,.96f)).x;
        float across = band + .26f * patches + .19f * lace + .1f * bubbles;
        float front = .21f + .36f * runup + .19f * strength + .11f * swell;
        float ridge = 1.f - smoothstep(.024f,.11f,abs(across - front));
        float froth = (1.f - smoothstep(.12f,front,across)) *
                      smoothstep(-.28f,.22f,lace + .66f * bubbles + .12f);
        float breakup = smoothstep(-.37f,.14f,patches + .24f * lace + .33f * strength);
        float alpha = max(.81f * ridge, froth) * breakup * lerp(.28f,1.f,strength) * input.river.w *
                      smoothstep(0,.12f,band) * (1.f-smoothstep(.78f,1.f,band));
        float3 fogHdr;
        float fogDensity;
        float3 up = float3(0,1,0);
        float3 sky = EnvSurfaceLighting(P, up, frame, fogHdr, fogDensity);
        float visibility = TerrainSunVisibility(P, up, L, input.pos.xy);
        if (onMap && pcT.hfShadow >= 2 && L.y > 0 && visibility > 0)
            visibility = min(visibility, TerrainRaymarchShadow(uv, P.y, L, distanceToEye));
        float3 light = sky + env.sunColor.rgb * (max(env.sunColor.w,0) * saturate(L.y) * visibility * kInvPi);
        float fog = ComputeFogFactorDensity(distanceToEye, P.y, env, fogDensity);
        return float4(SanitizeHdr(lerp(input.flow.rgb * float3(.71f,.79f,.78f) * light, fogHdr, fog)), saturate(alpha));
    }
    float2 slope = 0;
    float2 swellSlope = 0;
    float foam = 0;
    float2 baseSlope = 0;
    [branch]
    if (river)
    {
        float2 downstream = normalize(input.flow.xy);
        float2 across = float2(-downstream.y, downstream.x);
        float2 st = input.river.xy;
        st.y -= t * input.river.z;
        // Stretch foam filaments along the stream. Broad, slowly turning
        // eddies warp the smaller bands instead of a regular noise grid.
        float3 swell = TerrainGrain(st * float2(1.0f,0.42f), footprint, 3.2f, float2(0.8f,0.6f));
        st += 0.39f * swell.yz;
        float3 current = TerrainGrain(st * float2(1.35f, 0.50f), footprint, 0.89f, float2(0.6f,-0.8f));
        float3 eddies = TerrainGrain(st + float2(0, 0.38f * t), footprint, 0.34f, float2(0.8f,0.6f));
        float3 spray = TerrainGrain(st * float2(1.3f, 1.0f), footprint, 0.095f, float2(0.6f,-0.8f));
        float grade = input.flow.z;
        baseSlope = downstream * grade;
        float2 wave = swell.yz * 0.055f + current.yz * 0.11f + eddies.yz * 0.082f + spray.yz * 0.066f;
        wave += 0.038f * Wave(st, footprint * 1.6f, float2(0.28f, -0.96f), 1.18f, t,
                               current.x * 3.8f + swell.x * 5.2f);
        slope = across * wave.x + downstream * wave.y;
        float bank = smoothstep(0.60f, 1.0f, abs(input.flow.w));
        float aeration = saturate(0.05f + bank * 0.20f + max(grade, 0.0f) * 2.1f);
        float crests = 0.43f * swell.x + 0.55f * current.x + 0.46f * eddies.x + 0.37f * spray.x;
        float streaks = 1.0f - smoothstep(0.005f, 0.11f, abs(current.x + 0.18f * eddies.x + 0.09f * spray.x));
        float bubbles = smoothstep(0.42f, 0.78f, crests + aeration)
                      + 0.55f * streaks * smoothstep(0.24f, 0.55f, aeration + crests);
        bubbles *= saturate(0.74f + 0.72f * spray.x + 0.35f * eddies.x);
        foam = saturate(input.river.w * lerp(bubbles, 0.25f * aeration, smoothstep(0.05f, 0.5f, footprint)));
    }
    else if (ocean)
    {
        float4 waves = asfloat(pcT.reliefSettings);
        t *= waves.x;
        float3 wind = TerrainGrain(p - t * float2(1.7f, 3.8f), footprint, 94.0f, float2(0.96f,0.28f));
        float3 swell = TerrainGrain(p - t * float2(3.2f, 2.4f), footprint, 19.0f, float2(0.8f,0.6f));
        float3 chop = TerrainGrain(p - t * float2(0.7f, 1.5f), footprint, 1.35f, float2(0.6f,-0.8f));
        float2 sea = p + 8.0f * wind.yz + 2.1f * swell.yz;
        swellSlope = 0.018f * wind.yz + 0.068f * swell.yz
              + 0.045f * Wave(sea, footprint * 1.6f, float2(0.6f,0.8f), 29.5f, t, 3.5f * swell.x)
              + 0.039f * Wave(sea, footprint * 1.7f, float2(0.28f,0.96f), 9.7f, t, 4.2f * swell.x);
        slope = swellSlope + 0.044f * chop.yz
              + 0.032f * Wave(sea, footprint * 2.1f, float2(-0.6f,0.8f), 4.3f, t, 2.4f * chop.x)
              + 0.068f * Ripple(p, footprint, float2(0.12, 0.99), 0.73f, 0.81f, t)
              + 0.065f * Ripple(p, footprint, float2(0.87, 0.49), 0.22f, 0.53f, t);
        slope = waves.y * swellSlope + waves.z * (slope - swellSlope);
        swellSlope *= waves.y;
        float surf = (1.0f - smoothstep(0.3f, 3.2f, depth)) * smoothstep(0.0f, 0.25f, depth);
        float crest = 0.5f * swell.x + 0.65f * chop.x + length(slope);
        foam = saturate(waves.w * max(surf * smoothstep(0.06f, 0.46f, crest), smoothstep(0.56f, 0.74f, crest)));
    }
    else
    {
        float3 breeze = TerrainGrain(p - t * float2(0.24f,0.32f), footprint, 4.6f, float2(0.8f,0.6f));
        float2 pond = p + 0.43f * breeze.yz;
        swellSlope = 0.017f * breeze.yz
              + 0.010f * Wave(pond, footprint * 1.6f, float2(0.6f,0.8f), 2.4f, t, 4.8f * breeze.x);
        slope = swellSlope
              + 0.008f * Wave(pond, footprint * 1.6f, float2(-0.28f,0.96f), 0.77f, t, 3.6f * breeze.x)
              + 0.036f * Ripple(p, footprint, float2(0.6f, 0.8f), 0.37f, 0.41f, t)
              + 0.032f * Ripple(p, footprint, float2(-0.3f, 0.95f), 0.14f, 0.25f, t);
    }
    float waveScale = input.shallows.a * lerp(0.35f, 1.0f, smoothstep(0, 1.5f, depth));
    slope *= waveScale;
    slope += baseSlope;
    float3 N = normalize(float3(slope.x, 1, slope.y));
    float3 R = reflect(-V, N);

    // The projected wave variance goes into the microfacet lobe as detail
    // disappears. This also suppresses single-pixel specular flashes.
    float3 nx = ddx(N), ny = ddy(N);
    float variance = min(0.06f, 0.17f * (dot(nx, nx) + dot(ny, ny)));
    float alpha = river ? 0.046f : (ocean ? 0.016f : 0.009f);
    float unresolved = river ? 0.072f : (ocean ? 0.030f : 0.020f);
    alpha += unresolved * input.shallows.a * smoothstep(0.035f, 0.95f, footprint);
    float alpha2 = alpha * alpha + variance;
    float NoV = saturate(dot(N, V));
    float NoL = saturate(dot(N, L));
    float fresnel = WaterFresnel(max(NoV, 0.50f * sqrt(alpha2)));
    float3 reflected = WaterSky(R, env, input.skyScale);
    // A ribbon cannot share an ocean's planar camera. Estimate the reflected
    // horizon from the heightfield so enclosed rivers reflect their banks
    // instead of an uninterrupted sky. Filter in slope space to suppress
    // glints as a ripple crosses the silhouette. No extra scene render.
    [branch] if (river && onMap && fresnel > 0.035f)
    {
        float horizontal = max(0.001f, length(R.xz));
        float2 stepUV = R.xz * (pcT.invWorldSize / horizontal);
        float horizon = 0.0f;
        float rangeM = max(2.0f, 1.5f * pcT.invAtlasRes / pcT.invWorldSize);
        [unroll] for (int i = 0; i < 10; ++i)
        {
            float2 tap = uv + stepUV * rangeM;
            float top = pcT.baseY + TerrainHeight01(pcT.atlasSlot, saturate(tap)) * pcT.range;
            if (all(saturate(tap) == tap))
                horizon = max(horizon, (top - P.y) / rangeM);
            rangeM *= 1.75f;
        }
        float blur = 0.10f + sqrt(alpha2);
        float openSky = smoothstep(horizon - blur, horizon + blur, R.y / horizontal);
        float influence = smoothstep(0.035f, 0.085f, fresnel);
        reflected *= lerp(1.0f, lerp(float3(0.12f,0.15f,0.13f), 1.0f, openSky), influence);
    }
    if (!river && pcT.waterReflection != 0xffffffffu)
    {
        // Project the deviation from a flat mirror through the mirrored
        // camera. Blend back to the sky at the edge of the capture.
        float2 screen = input.pos.xy * frame.invViewportSize;
        // The narrow reflected features need a lower frequency normal than
        // the sun and refraction. Keep resolved ripples on close water.
        float detail = 1.0f - smoothstep(0.008f, 0.085f, footprint);
        float2 mirrorSlope = lerp(swellSlope * waveScale, slope, detail);
        float3 mirrorN = normalize(float3(mirrorSlope.x, 1, mirrorSlope.y));
        float3 delta = reflect(-V, mirrorN) - float3(-V.x, V.y, -V.z);
        float3 viewDelta = mul((float3x3)frame.view, delta * float3(1,-1,1));
        float2 focal = float2(frame.proj[0][0], frame.proj[1][1]);
        float2 ndc = screen * 2.0f - 1.0f;
        float2 offset = viewDelta.xy * focal + ndc * viewDelta.z;
        float2 tap = screen + offset * (0.18f * saturate(depth * 0.8f));
        float2 edge = min(tap, 1 - tap);
        float weight = smoothstep(0, 0.025f, min(edge.x, edge.y));
        float3 down = mul((float3x3)frame.view, float3(0, -1, 0));
        float2 dir = (down.xy * focal + ndc * down.z) * frame.viewportSize;
        float2 stepUV = frame.invViewportSize * dir * rsqrt(max(dot(dir, dir), 1e-8f));
        float contact = onMap ? 1.0f - smoothstep(0.5f, 2.0f, depth / max(footprint, 1e-4f)) : 0;
        float spread = length(fwidth(tap) * frame.viewportSize);
        float stride = min(3.0f, alpha * 0.04f * frame.viewportSize.y + 0.10f * spread);
        float4 mirror = WaterMirror(tap, stepUV * (stride * (1.0f - contact)));
        // The clipped half-resolution mirror can miss the first strip of
        // shore, exposing sky or a more distant hillside. At grazing angles
        // a single water pixel spans many metres, so use its footprint.
        [branch]
        if (contact > 0)
        {
            // Step 1.5 mirror texels into the reflection along projected
            // world down. Normalize in pixels to handle aspect and roll.
            float4 shore = textures[NonUniformResourceIndex(pcT.waterReflection)].SampleLevel(
                samplers[2], saturate(tap + 3.0f * stepUV), 0);
            // Premultiplied "over" preserves the original tap wherever
            // the extra sample finds no geometry.
            mirror += contact * (shore - saturate(shore.a) * mirror);
        }
        // Transparent black in uncovered texels. Linear filtering returns premultiplied RGB.
        reflected = reflected * (1 - weight * saturate(mirror.a)) + weight * mirror.rgb;
    }

    float3 up = float3(0, 1, 0);
    float3 surfaceN = normalize(float3(baseSlope.x, 1, baseSlope.y));
    float visibility = TerrainSunVisibility(P, surfaceN, L, input.pos.xy);
    if (onMap && pcT.hfShadow >= 2 && L.y > 0 && visibility > 0)
        visibility = min(visibility, TerrainRaymarchShadow(uv, P.y, L, distanceToEye));
    float3 sun = env.sunColor.rgb * max(env.sunColor.w, 0) * visibility * smoothstep(0, 0.025f, L.y);
    float3 fogHdr;
    float fogDensity;
    float3 indirect = EnvSurfaceLighting(P, up, frame, fogHdr, fogDensity);

    float incoming = saturate(dot(surfaceN, L));
    float extinction = input.deep.a * (pcT.waterModel == WATER_LAKE ? 0.56f : 1.0f);
    float3 submerged = input.deep.rgb * 0.22f;
    // At depth >= 16 m there is no bed correction. Both refracted legs
    // are at least the vertical depth. Even blue transmits at most
    // exp(-2 * 0.16 * 30) < 0.00007 here. Clear water stays on the full path.
    [branch]
    if (depth < 16.0f || depth * extinction < 30.0f)
    {
        // Refract onto the local heightfield, then correct the path once for
        // sloping beds. No sampling Main attachments during their write.
        float3 T = -kEta * V + (kEta * NoV - WaterCosT(NoV)) * N;
        float invDown = rcp(max(-T.y, 0.25f));
        float2 bedPos = p + T.xz * (min(depth, 16.0f) * invDown);
        float bedGrain = 0;
        [branch]
        if (onMap && depth < 16.0f)
        {
            float2 bedUV = (bedPos - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
            float bedY = pcT.baseY + TerrainHeight01(pcT.atlasSlot, saturate(bedUV)) * pcT.range;
            float bedDepth = clamp(P.y - bedY, depth * 0.5f, depth * 2.0f);
            float fade = smoothstep(10.0f, 16.0f, depth);
            depth = lerp(bedDepth, depth, fade);
            bedGrain = TerrainGrain(bedPos, footprint, 0.85f, float2(0.8f,0.6f)).x
                     + TerrainGrain(bedPos, footprint, 0.17f, float2(0.6f,-0.8f)).x;
            bedGrain *= 1.0f - fade;
        }
        // Beer-Lambert attenuation for both the downward illumination and
        // the return path. Palette RGB tints the wet bed and the asymptotic
        // in-scattered light. Only transmitted energy crosses the interface.
        float path = depth * (invDown + rcp(WaterCosT(incoming)));
        float3 trans = exp(-path * extinction * float3(0.475f, 0.245f, 0.16f));
        float3 bed = input.shallows.rgb * (0.28f + 0.10f * bedGrain);
        submerged = lerp(submerged, bed, trans);
    }
    float3 inWater = indirect + sun * (incoming * (1.0f - WaterFresnel(incoming)) * kInvPi);
    float3 body = submerged * (kEta * kEta) * inWater;
    float3 color = lerp(body, reflected, fresnel);
    // Attenuate the reflected solar beam through the same air column
    // used for the visible sun disc, including at a low sun elevation.
    float2 column = AtmosphereOutwardColumn(kAtmosphereRadius + frame.atmosphere.w,
        frame.atmosphere.w, saturate(L.y), frame.airScale.zw);
    float3 beam = sun * AtmosphereTransmittance(column, frame.atmosphere.xy);
    color += beam * WaterSun(N, V, L, NoV, alpha2, env.sunDirection.w);
    float3 foamLight = indirect + sun * (kInvPi * lerp(incoming, NoL, 0.25f));
    color = lerp(color, foamLight * float3(0.52f, 0.56f, 0.55f), foam);
    float fog = ComputeFogFactorDensity(distanceToEye, P.y, env, fogDensity);
    return float4(SanitizeHdr(lerp(color, fogHdr, fog)), 1);
}
