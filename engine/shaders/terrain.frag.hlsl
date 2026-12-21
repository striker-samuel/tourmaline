// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Tiled terrain fragment shader (near tiles + far L3).
//
// Lambert sun + EvaluateIrradiance sky ambient + env fog — the SAME env
// block the scene reads (FrameUniforms.env), so the terrain composites
// with the world's lighting/exposure.
//
// Minimum of PCF/EVSM visibility and heightfield visibility, including
// inter-ridge shadows beyond the last cascade.
//
// Push: ONE block (DXC single-push rule) — the scene mirror + terrain tail
// in terrain_push.hlsli (TERRAIN_NOPC excludes the scene pc from this
// stage). Shadow helpers use the direct (non-FromPC) variants on pcT.
#define TERRAIN_NOPC
#include "light.hlsli"
#include "common.hlsli"
#include "cloud_layers.hlsli"
#include "environment.hlsli"

// Must be defined after common.hlsli symbols.
#include "shadows.hlsli"
#include "terrain_push.hlsli"
#include "terrain_surface.hlsli"
#include "terrain_shadow.hlsli"

static const float PI = 3.14159265359f;

// The ridge atlas has no rolling microrelief or live track pages. Trace
// these against the same bed on both sides of the comparison so changing
// mesh LOD cannot turn a height mismatch into a shadow on the whole patch.
float TerrainLocalSun(float2 uv, float2 xz, float bed, float rut, float3 L, float distanceToEye)
{
    float horizontal = length(L.xz);
    if (!pcT.tracks || pcT.surfaceMode == 1u || distanceToEye >= 112.f ||
        horizontal < 1e-4f || L.y <= 0.f)
        return 1.f;
    float amount = vk::RawBufferLoad<float>(pcT.tracks + 8u);
    float2 dir = L.xz / horizontal;
    float slope = L.y / horizontal;
    float receiver = bed + TerrainBumps(xz, amount).x *
        smoothstep(.15f, 1.3f, bed - pcT.waterLevel) - rut;
    float visibility = 1.f;
    // Begin one track texel away. Farther taps cover the 4.6 m bumps
    // and overlap the first coarse heightfield samples.
    static const float taps[8] = {.15f, .32f, .65f, 1.2f, 2.f, 3.3f, 5.4f, 8.6f};
    [loop] for (uint i = 0; i < 8; ++i) {
        float t = taps[i];
        float2 offset = dir * t;
        float2 sampleUv = uv + offset * pcT.invWorldSize;
        if (any(sampleUv < 0.f) || any(sampleUv > 1.f))
            break;
        float h = pcT.baseY + TerrainHeight01(pcT.atlasSlot, sampleUv) * pcT.range;
        float2 q = xz + offset;
        h += TerrainBumps(q, amount).x * smoothstep(.15f, 1.3f, h - pcT.waterLevel)
           - TerrainTrackSample(pcT.tracks, q).x;
        float width = .032f + .046f * t;
        visibility = min(visibility, smoothstep(-width, width, receiver + slope * t + width - h));
        if (visibility <= 0.f)
            break;
    }
    return lerp(visibility, 1.f, smoothstep(75.f, 112.f, distanceToEye));
}

// Schlick with ice F0. The macro normal controls the grazing envelope,
// while the half vector below selects the individual flashing facets.
float SnowGlintGain(float NoV)
{
    float m = 1.f - saturate(NoV);
    float m2 = m * m;
    float fresnel = .018f + .982f * m2 * m2 * m;
    // Compress the near-horizon peak so a crystal cannot blow out a track.
    return 4.25f * fresnel / (.13f + fresnel);
}

// Facets are entirely local to the snow pixel shader. Each crystal has
// a fixed world orientation. Moving the view sweeps the specular lobe
// across those normals without animation, billboards or screen-space rays.
float SnowGlints(float2 xz, float2 dx, float2 dy, float3 halfVector, float pitch)
{
    float2 cell = floor(xz / pitch);
    uint2 key = asuint(int2(cell));
    uint seed = key.x * 1597334677u + key.y * 3812015801u;
    uint4 bits = seed + uint4(0, 0x9e3779b9u, 0x85ebca6bu, 0xc2b2ae35u);
    bits = (bits ^ (bits >> 16)) * 2246822519u;
    bits = (bits ^ (bits >> 13)) * 3266489917u;
    float4 h = float4(bits >> 8) * (1.f / 16777216.f);
    float2 axis;
    sincos(6.2831853f * h.w, axis.x, axis.y);
    axis *= sqrt(1.f - h.z * h.z);
    float3 crystal = float3(axis.x,h.z,axis.y);
    float flash = exp2(175.f * (dot(crystal,halfVector) - 1.f));
    float2 d = xz - (cell + .2f + .6f*h.xy) * pitch;
    float det = dx.x*dy.y - dx.y*dy.x;
    float2 pixel = abs(float2(d.x*dy.y-d.y*dy.x, dx.x*d.y-dx.y*d.x)) / max(1e-8f,abs(det));
    float footprint = max(length(dx),length(dy)) / pitch;
    float core = exp2(-1.28f*dot(pixel,pixel));
    return flash * core * (1.f-smoothstep(.08f,.23f,footprint));
}

float4 mainPS(VSOut IN) : SV_Target0
{
    float2 uv = (IN.worldPos.xz - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
    TerrainSurface ground = TerrainGroundSurface(IN, uv);
    // Editor inspection reads the same interpolated channels as shading.
    // Keep coverage clipping and terrain relief, bypass soil/rock blending.
    const uint channel = pcT.reliefSettings.y;
    if (channel != 0u && pcT.surfaceMode != 1u)
    {
        float4 mask = saturate(IN.color);
        float3 tint;
        if (channel == 1u)
        {
            tint = float3(0.13, 0.46, 0.10) * saturate(1.0 - mask.r - mask.b)
                 + float3(0.85, 0.36, 0.06) * mask.r
                 + float3(0.065, 0.40, 0.82) * mask.b;
        }
        else
        {
            float value = channel == 2u ? mask.g : mask.a;
            tint = lerp(float3(0.02, 0.025, 0.03), float3(0.10, 0.85, 0.62), value);
        }
        float shade = 0.45 + 0.55 * saturate(dot(ground.normal, normalize(float3(-0.4, 0.8, 0.6))));
        // Match the other debug views. The scene tonemapper applies
        // frame exposure to HDR input, including this overlay.
        return float4(tint * shade / max(pcT.frameUniforms.Get().exposure, 1e-6), 1.0);
    }
    float3 N = ground.normal;
    float3 albedo = ground.albedo;
    FrameUniforms frame = pcT.frameUniforms.Get();
    EnvironmentFrameData env = frame.env;
    float viewDepth = length(IN.worldPos - frame.cameraPos.xyz);

    // Direct sun (Lambert 1/PI, the scene convention).
    float3 L = normalize(env.sunDirection.xyz + 1e-9);
    float NdotL = saturate(dot(N, L));
    // Approximate short-range subsurface transport with a normalized
    // wrap around the smoother snow bed. Only the diffuse lobe spreads.
    // The visibility tests also cover the band past the local terminator.
    float3 beam = env.sunColor.rgb * max(env.sunColor.w, 0.0);
    float3 sunE = beam * NdotL;
    float wrap = 0.f;
    [branch] if (ground.scatter > 0.f)
    {
        float bed = dot(normalize(IN.normal), L);
        float cosine = lerp(dot(N, L), bed, .55f);
        wrap = max(0.f, cosine + .42f) / (1.42f * 1.42f);
    }
    float lit = max(NdotL, wrap);

    // Shadow: shadowmap receive (lights[0] sun convention; the numCascades
    // guard is the pass-off switch, same as the cascade debug view).
    float shadow = 1.0f;
    if (pcT.hfShadow >= 1)
    {
        // Bias follows the geometric surface, independent of parallax.
        shadow = TerrainSunVisibility(IN.worldPos, ground.shadowNormal, L, IN.pos.xy);
        // Only Main has the camera depth that produced contact / RT visibility.
        // Mirrored views pass hfShadow=0 and must never sample this screen.
        uint visibilitySlot = pcT.reliefSettings.w != 0xffffffffu
            ? pcT.reliefSettings.w : frame.contactShadowIndex;
        if (visibilitySlot != 0xffffffffu && pcT.surfaceMode != 1u)
        {
            float2 screen = IN.pos.xy * frame.invViewportSize;
            float visibility = textures[NonUniformResourceIndex(visibilitySlot)]
                .SampleLevel(samplers[0], screen, 0).r;
            shadow = min(shadow, saturate(visibility));
        }
        // Heightfield raymarch: min() keeps the darkest occluder without
        // double-darkening where both agree.
        if (pcT.hfShadow >= 2 && lit > 0.0f && shadow > 0.0f)
        {
            float groundY = pcT.baseY + TerrainHeight01(pcT.atlasSlot, uv) * pcT.range;
            shadow = min(shadow, TerrainRaymarchShadow(uv, groundY, L, viewDepth));
            [branch] if (shadow > 0.f && pcT.hfSteps > 0)
                shadow = min(shadow, TerrainLocalSun(uv, IN.worldPos.xz, groundY,
                                                     ground.trackDepth, L, viewDepth));
        }
    }
    // Unresolved forest beyond the last directional cascade. The same
    // mask controls the GPU placement probability. Estimate projected
    // crown overlap along the light direction with a porous canopy model.
    // Use min at the handoff so real tree shadows never double-darken.
    [branch] if (pcT.surfaceMode > 1u && pcT.hfShadow >= 2 && IN.color.g > 0.f && L.y > 0.f)
    {
        float fade = 1.f;
        if (pcT.numCascades > 0) {
            uint last = pcT.numCascades - 1;
            float end = pcT.cascadeBuffer.Get().dir.cascades[last].splitEnd;
            float begin = last ? pcT.cascadeBuffer.Get().dir.cascades[max(last, 1u) - 1u].splitEnd : 0.f;
            float band = max(.15f, pcT.cascadeBuffer.Get().dir.finalCascadeFade);
            float z = -mul(frame.view, float4(IN.worldPos, 1.f)).z;
            fade = smoothstep(end - max(.01f, band * (end - begin)), end, z);
        }
        float2 area = float2(pcT.surfaceMode & 65535u, pcT.surfaceMode >> 16u) / 256.f;
        float projected = length(area * float2(1.f, length(L.xz) / max(.3f, L.y)));
        float transmittance = exp(-min(2.f, saturate(IN.color.g) * projected));
        shadow = min(shadow, lerp(1.f, transmittance, fade));
    }
    // World-space transmittance also works in reflected views. It affects
    // the direct beam and snow glints, leaving indirect light alone.
    [branch] if (frame.clouds.cloudUvScale > 0. && env.sunColor.w > 0. && lit * shadow > 0.)
        shadow *= CloudSunVisibility(IN.worldPos, L, frame.time, frame.clouds);
    sunE *= shadow;

    float3 fogHdr;
    float fogDensity;
    float3 skyE = EnvSurfaceLighting(IN.worldPos, N, frame, fogHdr, fogDensity);
    skyE = DistantTerrainDiffuse(frame, IN.worldPos, N, skyE);
    float3 diffuse = sunE;
    [branch] if (ground.scatter > 0.f)
    {
        // Redistribute part of the existing irradiance. Backlighting
        // favours transmission through loose, raised edges. Keep the sky
        // term tied to the incident light so the snow cannot glow at night.
        float3 view = (frame.cameraPos.xyz - IN.worldPos) / max(viewDepth, 1e-4f);
        float back = saturate(dot(-view, L));
        back *= back;
        float3 tint = float3(.78f, .93f, 1.f);
        float3 transmitted = beam * shadow * wrap * tint * (1.f + .74f * back * back);
        diffuse = lerp(sunE, transmitted, .48f * ground.scatter);
        skyE *= lerp(1.f, tint, .32f * ground.scatter);
    }
    float3 color = albedo * (diffuse / PI + skyE * ground.ambientVisibility);
    float2 dxSnow = ddx(IN.worldPos.xz), dySnow = ddy(IN.worldPos.xz);
    [branch] if (ground.snow > 0.0f && viewDepth < 240.0f && shadow > 0.0f)
    {
        float3 V = (frame.cameraPos.xyz - IN.worldPos) / max(viewDepth,1e-4f);
        float3 H = normalize(L+V+1e-6f);
        float glitter = SnowGlints(IN.worldPos.xz,dxSnow,dySnow,H,.28f)
                      + SnowGlints(IN.worldPos.xz,dxSnow,dySnow,H,.83f);
        float fade = 1.f - smoothstep(145.f,240.f,viewDepth);
        float gain = SnowGlintGain(dot(N, V));
        color += sunE * float3(.89f,.96f,1.f) * (gain * glitter * fade * ground.snow);
    }
    float fog = ComputeFogFactorDensity(viewDepth, IN.worldPos.y, env,
        fogDensity);
    color = lerp(color, fogHdr, fog);

    return float4(color, 1.0);
}
