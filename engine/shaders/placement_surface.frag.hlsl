// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Opaque or masked single-material placement. Only the shared scene prefix is
// available here. The placement vertex shader owns bytes 192..223.
#include "common.hlsli"
#include "cloud_layers.hlsli"
#include "environment.hlsli"
#include "ddgi_surface.hlsli"
#include "shadows.hlsli"
#include "placement_canopy.hlsli"
#include "canopy_lighting.hlsli"
#include "local_lighting.hlsli"
#include "surface_debug.hlsli"
#include "gpu_scene_palette.hlsli"

struct PSIn {
    float4 pos : SV_Position;
    [[vk::location(0)]] float3 color : COLOR0;
    [[vk::location(1)]] float2 uv : TEXCOORD0;
    [[vk::location(2)]] float3 worldPos : TEXCOORD1;
    [[vk::location(3)]] float3 normal : TEXCOORD2;
    [[vk::location(4)]] float4 tangent : TANGENT;
    [[vk::location(5)]] float3 cardOffset : TEXCOORD3;
    [[vk::location(6)]] nointerpolation uint meshletColor : TEXCOORD4;
    // 7/8 are the standard meshMaterial/ditherCloseup debug channels
    // (unconsumed here); the crown atlases moved up to 9/10/11.
    [[vk::location(9)]] float2 alternateB : TEXCOORD8;
    [[vk::location(10)]] float2 alternateC : TEXCOORD9;
    [[vk::location(11)]] nointerpolation float4 split : TEXCOORD10;
};

// Water mirrors have one HDR target. The camera has two additional
// outputs and owns the cascade maps and screen-space light lists.
#ifdef PLACEMENT_PLANAR
float4 mainPS(PSIn input, bool frontFace : SV_IsFrontFace) : SV_Target0 {
#else
float4 mainPS(PSIn input, bool frontFace : SV_IsFrontFace,
              out float4 aoTerm : SV_Target1, out float4 envSpec : SV_Target2) : SV_Target0 {
    // Vegetation replaces the ground. Keep tree contact darkening off.
    aoTerm = envSpec = float4(0,0,0,1);
#endif
    FrameUniforms frame = pc.frameUniforms.Get();
    EnvironmentFrameData env = frame.env;
    MaterialValues mat = pc.bMats.Get().mats[pc.materialId];
    float3 albedo = mat.diffuse.rgb;
    bool canopy = input.color.r < 0;
    CrownSampling sampling;
    float2 uv = CrownSelect(input.uv, input.alternateB, input.alternateC, input.split, input.pos.xy,
                            mat.tex.x, sampling.gradients);
    sampling.bias = CrownMipBias(uv, input.color, input.cardOffset);
    if (mat.tex.x >= 0) {
        float4 texel = SampleCrown(textures[NonUniformResourceIndex(uint(mat.tex.x))], uv, sampling);
        if (canopy && !PlacementCrownCovered(mat, texel.a, uv, input.color, input.pos, input.cardOffset))
            discard;
        albedo *= texel.rgb;
    }
    // Keep the lit cutout and card LOD fade, even for indexed fallback.
    [branch] if ((frame.surfaceDebugView & 255u) == VIEW_MESHLETS) {
        uint packed = input.meshletColor;
        float3 rgb = float3(uint3(packed, packed >> 8u, packed >> 16u) & 255u) / 255.f;
        if (packed == 0xffffffffu)
            rgb = .45f;
        return float4(SanitizeHdr(rgb / max(frame.exposure, 1.e-6f)), 1.f);
    }
    float3 n = normalize(input.normal) * (frontFace || canopy ? 1.0f : -1.0f);
    float3 l = normalize(env.sunDirection.xyz + 1e-9);
    float3 crown = n;
    float transmission = 0.f;
    float occlusion = 1.f;
    float roughness = mat.params.z;
    bool snowSolid = canopy && input.color.g >= 2.f;
    bool footing = snowSolid && input.color.g > 3.5f;
    [branch] if (snowSolid) {
        roughness = .88f;
        albedo = PlacementSnowPigment(n, input.cardOffset, footing);
        occlusion = footing ? lerp(.56f, .95f, smoothstep(.36f, 1.1f, length(input.cardOffset.xz)))
                            : .83f + .13f * n.y;
        transmission = footing ? 0.f : .13f;
    } else if (canopy) {
        float mask = PlacementLeafMask(albedo);
        float spray = mask;
        transmission = .45f * mask;
        if ((asuint(mat.emissiveFactor.w) & MATERIAL_VEGETATION) != 0u && mat.tex.y >= 0) {
            float4 surface = SampleCrown(textures[NonUniformResourceIndex(uint(mat.tex.y))], uv, sampling);
            roughness *= surface.g;
            mask = surface.a;
            occlusion = surface.r;
            spray = surface.b;
            transmission = saturate(mat.ambient.w) * surface.b;
        }
        float accent;
        albedo = PlacementCrownTint(albedo, input.color.b, mask, pc.frameUniforms, accent);
        transmission = min(spray, transmission * (1.f + .22f * accent));
        n = PlacementCrownNormal(mat, n, input.tangent, uv, sampling, input.color.g < 0.f);
        if (input.color.g < 0.f)
            crown = n;
        float attachment = input.color.g >= 0.f ? input.cardOffset.x : 0.f;
        if (attachment < -.5f)
            occlusion *= .65f;
        float snow = PlacementCrownSnow(frame.snowLine, input.worldPos.y, spray, occlusion, attachment, n, albedo);
        roughness = lerp(roughness, .88f, snow);
        transmission *= 1.f - .92f * snow;
    }
    // Coverage and tint use the same selected crown as the lit view.
    // Debug draws bypass all lighting and atmospheric composition.
    const uint view = frame.surfaceDebugView & 255u;
    if (view != 0u)
    {
        float3 debugColor;
        if (DebugResolvedMaterial(view, albedo, roughness, mat.params.y, uv, frame.exposure, debugColor))
            return float4(debugColor, 1.f);
        if (DebugSurfaceColor(view, albedo, crown, n, frame.exposure, debugColor))
            return float4(debugColor, 1.f);
        if (view == VIEW_LODS || view == VIEW_VERTEX_COLORS || view == VIEW_CONTACT_SHADOWS)
        {
            // The canopy draw has two representations. Its packed COLOR is
            // metadata and the lit crown does not receive contact shadows.
            float3 color = .18f;
            if (view == VIEW_LODS && canopy)
                color = LodPaletteColor(input.color.g < 0.f ? 1u : 0u);
            return float4(color / max(frame.exposure, 1.e-6f), 1.f);
        }
    }
#ifndef PLACEMENT_PLANAR
    [branch] if (frame.cubemapDebug != 0u)
    {
        float3 probe = ProbeFieldDebug(frame, input.pos.xy, input.worldPos, n,
            pc.fpTileSize, pc.fpTileCountX, pc.fpLightCount, pc.fpMaxPerTile,
            pc.fpTileCounts, pc.fpTileIndices, pc.fpLights);
        return float4(SanitizeHdr(probe), 1.f);
    }
#endif
    float nl = dot(n, l);
    float visibility = 1.f;
#ifndef PLACEMENT_PLANAR
    if (pc.numCascades > 0 && (nl > 0.f || transmission > 0.f || footing)) {
        Light light = pc.bLights.Get().lights[0];
        if (light.shadow_map_index >= 0) {
            // Bias with the stable crown, not normal-map detail.
            float3 receiver = input.worldPos;
            if (canopy && input.color.g < 0.f) {
                // A flat camera card crosses other crowns and the ground.
                // Keep receivers within the sun-facing crown volume instead.
                float3 shift = input.cardOffset;
                float3 footprint = shift - l * dot(shift, l);
                receiver += .28f * footprint - shift - .40f * input.color.g * l;
            }
            visibility = frame.evsmMode != 0u
                ? GetShadowFactorEvsmCascadedFromPC(0, receiver, crown, light,
                      uint(light.shadow_map_index), EVSM_EXPONENT, input.pos.xy)
                : GetShadowFactorCascadedFromPC(pc.comparisonSamplerId, receiver, crown, light);
        }
    }
    if (view == VIEW_CASCADES)
    {
        float3 color = .18f;
        if (pc.numCascades > 0u)
        {
            float depth = max(-mul(frame.view, float4(input.worldPos, 1.f)).z, 0.f);
            color = CascadeDebugColor(SelectReceiverTile(depth, input.worldPos, pc.cascadeBuffer, pc.numCascades))
                  * (.3f + .7f * visibility);
        }
        return float4(color / max(frame.exposure, 1.e-6f), 1.f);
    }
#endif
    // A front layer can shadow several cards representing the same crown.
    // Approximate light scattered through intervening leaves, weighted by
    // both the local leaf thickness and the illuminated side of the crown.
    float wrapped = saturate((nl + .35f) / 1.35f);
    float diffuse = lerp(saturate(nl), wrapped, transmission) * visibility;
    float through = saturate(-nl) * (.48f + .52f * visibility);
    float scatter = .38f * saturate(dot(crown, l)) * (1.f - visibility);
    diffuse += transmission * occlusion * (through + scatter);
    float3 beam = env.sunColor.rgb * max(env.sunColor.w, 0.0f);
    [branch] if (frame.clouds.cloudUvScale > 0.f && env.sunColor.w > 0.f && (canopy || diffuse > 0.f))
        beam *= CloudSunVisibility(input.worldPos, l, frame.time, frame.clouds);
    // Impostors don't have the overlapping branches which shadow one
    // another on the full mesh. Use the baked open-sky fraction of each
    // hit, leaving the sky irradiance and live CSM shadows independent.
    if (canopy && input.color.g < 0.f)
        diffuse *= saturate(occlusion * 1.12f);
    float3 sun = beam * diffuse;
    float3 fogHdr;
    float fogDensity;
    float3 sky = EnvSurfaceLighting(input.worldPos, n, frame, fogHdr, fogDensity);
    // A ground drift sits under its host tree. Use the same filtered
    // skylight as the forest floor on the shaded side of the rim.
    if (footing) {
        float bounce = CanopyShadowWeight(input.color.b, 1.f - visibility, length(input.worldPos-frame.cameraPos.xyz));
        sky += CanopyScatter(beam, l, crown, sky) * bounce * env.fogEndAndFlags.w;
        float3 view = normalize(frame.cameraPos.xyz - input.worldPos);
        PowderScatter(beam * visibility, l, view, crown, PowderWrap(n, crown, l), .79f, sun, sky);
    } else if (canopy && !snowSolid) {
        float incident = saturate(1.65f * l.y) * (1.f - saturate(diffuse * 2.f));
        float3 indirect = beam * (incident * .318309886f) * float3(.085f, .098f, .073f);
        sky += min(indirect, dot(sky, float3(.3f, .6f, .1f)) * 8.f) * env.fogEndAndFlags.w;
    }
#ifdef PLACEMENT_PLANAR
    float3 localE = 0.f;
#else
    sky = DdgiSurfaceDiffuse(frame, input.worldPos, crown, n, sky);
    float3 localE = LocalDiffuseIrradiance(frame, pc.fpLights, pc.fpLightCount,
        (uint2)input.pos.xy, input.worldPos, n, view == VIEW_CLAY ? 0.f : transmission, 0xffffffffu);
    if (view == VIEW_CLAY)
        return float4(.72f * ((beam * saturate(nl) * visibility + localE) / DDGI_PI + .96f * sky), 1.f);
#endif
    float wet = frame.clouds.rain * saturate(.32f + .68f * n.y);
    float3 color = albedo * (1.f - .26f * wet) * ((sun + localE) * 0.318309886f + sky * occlusion);
    if (wet > 0.f) {
        float3 V = normalize(frame.cameraPos.xyz - input.worldPos);
        float spec = pow(saturate(dot(n, normalize(l + V + 1.e-6f))), 38.f);
        color += wet * (.055f * sun * spec + .035f * sky * occlusion);
    }
    float depth = length(input.worldPos - frame.cameraPos.xyz);
    float fog = ComputeFogFactorDensity(depth, input.worldPos.y, env, fogDensity);
#ifndef PLACEMENT_PLANAR
    if (footing)
        aoTerm.rgb = albedo * (1.f - .26f * wet) * sky * occlusion * (1.f - fog);
#endif
    return float4(lerp(color, fogHdr, fog), 1.0f);
}
