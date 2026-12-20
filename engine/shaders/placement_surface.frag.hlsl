// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Opaque or masked single-material placement. Only the shared scene prefix is
// available here. The placement vertex shader owns bytes 192..223.
#include "common.hlsli"
#include "environment.hlsli"
#include "shadows.hlsli"

struct PSIn {
    float4 pos : SV_Position;
    [[vk::location(0)]] float3 color : COLOR0;
    [[vk::location(1)]] float2 uv : TEXCOORD0;
    [[vk::location(2)]] float3 worldPos : TEXCOORD1;
    [[vk::location(3)]] float3 normal : TEXCOORD2;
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
    float nl = dot(n, l);
    float diffuse = saturate(nl);
    if (canopy) {
        float habitat = input.color.b * 2.0f - 1.0f;
        // Transfer brightness from the green channel to copper leaves,
        // preserving bark and the projected branch shading in the atlas.
        float leaf = saturate((albedo.g - albedo.r * 0.78f) / max(albedo.g, .012f) * 3);
        float3 copper = float3(1.55f * albedo.g, .57f * albedo.g, .25f * albedo.g);
        float3 cedar = albedo * float3(.46f, .74f, 1.28f) + float3(.02f,.06f,.21f) * albedo.g;
        float3 frost = lerp(cedar, albedo.g * float3(1.1f, 1.42f, 1.55f),
                            smoothstep(.65f, .98f, habitat));
        albedo = lerp(albedo, habitat < 0 ? copper : frost, saturate(abs(habitat) * 2.4f) * leaf);
        diffuse += 0.45f * leaf * saturate(-nl);
    }
    float3 sun = env.sunColor.rgb * max(env.sunColor.w, 0.0f) * diffuse;
    if (pc.numCascades > 0 && diffuse > 0.0f) {
        Light light = pc.bLights.Get().lights[0];
        if (light.shadow_map_index >= 0) {
            float visibility = frame.evsmMode != 0u
                ? GetShadowFactorEvsmCascadedFromPC(0, input.worldPos, n, light,
                      uint(light.shadow_map_index), EVSM_EXPONENT, input.pos.xy)
                : GetShadowFactorCascadedFromPC(pc.comparisonSamplerId, input.worldPos, n, light);
            sun *= visibility;
        }
    }
    float3 fogHdr;
    float fogDensity;
    float3 sky = EnvSurfaceLighting(input.worldPos, n, frame, fogHdr, fogDensity);
    float3 color = albedo * (sun * 0.318309886f + sky);
    float depth = length(input.worldPos - frame.cameraPos.xyz);
    float fog = ComputeFogFactorDensity(depth, input.worldPos.y, env, fogDensity);
    return float4(lerp(color, fogHdr, fog), 1.0f);
}
