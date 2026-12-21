// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Opaque or masked single-material placement. Only the shared scene prefix is
// available here. The placement vertex shader owns bytes 192..223.
#include "common.hlsli"
#include "environment.hlsli"
#include "shadows.hlsli"
#include "placement_canopy.hlsli"

struct PSIn {
    float4 pos : SV_Position;
    [[vk::location(0)]] float3 color : COLOR0;
    [[vk::location(1)]] float2 uv : TEXCOORD0;
    [[vk::location(2)]] float3 worldPos : TEXCOORD1;
    [[vk::location(3)]] float3 normal : TEXCOORD2;
    [[vk::location(4)]] float4 tangent : TANGENT;
};

float4 mainPS(PSIn input, bool frontFace : SV_IsFrontFace) : SV_Target0 {
    FrameUniforms frame = pc.frameUniforms.Get();
    EnvironmentFrameData env = frame.env;
    MaterialValues mat = pc.bMats.Get().mats[pc.materialId];
    float3 albedo = mat.diffuse.rgb;
    bool canopy = input.color.r < 0;
    if (mat.tex.x >= 0) {
        float4 texel = textures[NonUniformResourceIndex(uint(mat.tex.x))].Sample(samplers[0], input.uv);
        if (canopy && texel.a * mat.diffuse.a < mat.params.x)
            discard;
        albedo *= texel.rgb;
    }
    float3 n = normalize(input.normal) * (frontFace || canopy ? 1.0f : -1.0f);
    float3 l = normalize(env.sunDirection.xyz + 1e-9);
    float3 crown = n;
    float transmission = 0.f;
    float occlusion = 1.f;
    if (canopy) {
        float mask = PlacementLeafMask(albedo);
        transmission = .45f * mask;
        if ((asuint(mat.emissiveFactor.w) & MATERIAL_VEGETATION) != 0u && mat.tex.y >= 0) {
            float4 surface = textures[NonUniformResourceIndex(uint(mat.tex.y))].Sample(samplers[0], input.uv);
            mask = surface.a;
            occlusion = surface.r;
            transmission = saturate(mat.ambient.w) * surface.b;
        }
        albedo = PlacementCrownTint(albedo, input.color.b * 2.f - 1.f, mask);
        n = PlacementCrownNormal(mat, n, input.tangent, input.uv);
    }
    float nl = dot(n, l);
    float visibility = 1.f;
    if (pc.numCascades > 0 && (nl > 0.f || transmission > 0.f)) {
        Light light = pc.bLights.Get().lights[0];
        if (light.shadow_map_index >= 0) {
            // Bias with the stable crown, not normal-map detail.
            visibility = frame.evsmMode != 0u
                ? GetShadowFactorEvsmCascadedFromPC(0, input.worldPos, crown, light,
                      uint(light.shadow_map_index), EVSM_EXPONENT, input.pos.xy)
                : GetShadowFactorCascadedFromPC(pc.comparisonSamplerId, input.worldPos, crown, light);
        }
    }
    // A front layer can shadow several cards representing the same crown.
    // Approximate light scattered through intervening leaves, weighted by
    // both the local leaf thickness and the illuminated side of the crown.
    float wrapped = saturate((nl + .35f) / 1.35f);
    float diffuse = lerp(saturate(nl), wrapped, transmission) * visibility;
    float through = saturate(-nl) * (.48f + .52f * visibility);
    float scatter = .38f * saturate(dot(crown, l)) * (1.f - visibility);
    diffuse += transmission * occlusion * (through + scatter);
    float3 sun = env.sunColor.rgb * max(env.sunColor.w, 0.0f) * diffuse;
    float3 fogHdr;
    float fogDensity;
    float3 sky = EnvSurfaceLighting(input.worldPos, n, frame, fogHdr, fogDensity);
    float3 color = albedo * (sun * 0.318309886f + sky * occlusion);
    float depth = length(input.worldPos - frame.cameraPos.xyz);
    float fog = ComputeFogFactorDensity(depth, input.worldPos.y, env, fogDensity);
    return float4(lerp(color, fogHdr, fog), 1.0f);
}
