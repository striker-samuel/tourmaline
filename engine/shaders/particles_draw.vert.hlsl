// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Particle billboards: camera-facing quads expanded entirely in the vertex
// shader from SV_VertexID + SV_InstanceID — no vertex buffer, no CPU-side
// alive list (the app issues a fixed Draw(6, maxParticles)). Dead slots
// (life <= 0) collapse to a degenerate quad parked off-screen: every
// coordinate is outside the clip volume, so no pixels survive, but the
// values stay finite (w = 1) to keep rasterizer input well-formed.
//
// Billboard basis: work in VIEW space (camera looks down -Z, right +X, up
// +Y by construction), offset the quad there, then project. This sidesteps
// any matrix-layout ambiguity of extracting world-space camera axes.
// worldPos for lighting comes back through invView.

#define PARTICLES_DRAW_TYPES
#define PARTICLES_PASS // keep the scene-wide pc push out of scope
#include "light.hlsli"
#include "common.hlsli"
#include "shadows.hlsli"
#include "cloud_layers.hlsli"
#include "heightfield_sun.hlsli"
#include "particles.hlsli"
#include "gpu_platform.hlsli"

GPU_PUSH(ParticlesDrawPush, pcDraw);

struct ParticleVsOut
{
    float4 clipPos : SV_Position;
    float3 worldPos : WORLDPOS;
    float4 color : COLOR0;   // rgb spawn tint, a sun visibility
    float2 quad : QUAD0;     // -1..1 quad-space uv (pre-rotation)
    float4 params : PARAMS0; // x = life t (0 spawn .. 1 death), y = emitter idx
};

static const float2 kQuadCorners[6] =
{
    float2(-1.0, -1.0), float2(1.0, -1.0), float2(1.0, 1.0),
    float2(-1.0, -1.0), float2(1.0, 1.0), float2(-1.0, 1.0),
};

// One visibility value across each card. Shadow bias follows the light,
// so rotating the camera or spinning the sprite cannot move its shadow tap.
float ParticleSunVisibility(float3 center, float4 clip, float radius)
{
    if (clip.w <= 0.f || radius <= 0.f || pcDraw.frameUniforms.Get().env.sunColor.w <= 0.f)
        return 1.f;
    float3 sun = normalize(pcDraw.frameUniforms.Get().env.sunDirection.xyz + 1e-9f);
    float visibility = 1.f;
    [branch] if (pcDraw.numCascades && pcDraw.shadowMapIndex != 0xffffffffu)
    {
        if (pcDraw.frameUniforms.Get().evsmMode != 0u)
        {
            float2 pixel = (clip.xy / clip.w * .5f + .5f) / pcDraw.frameUniforms.Get().invViewportSize;
            visibility = GetShadowFactorEvsmCascaded(0, center, sun, -sun, pcDraw.shadowMapIndex,
                pcDraw.numCascades, pcDraw.frameUniforms.Get().view, pcDraw.cascadeBuffer,
                pcDraw.shadowMapIndex, EVSM_EXPONENT, pixel);
        }
        else
            visibility = GetShadowFactorCascaded(pcDraw.comparisonSamplerId, center, sun, -sun,
                pcDraw.shadowMapIndex, pcDraw.numCascades, pcDraw.frameUniforms.Get().view,
                pcDraw.cascadeBuffer);
    }
    [branch] if (visibility > 0.f && pcDraw.hfSteps > 0 && pcDraw.shadowHeightSlot != 0xffffffffu)
    {
        // The small pool of live centers can skip the terrain pyramid.
        HeightfieldSunData field = { pcDraw.shadowHeightSlot, 0xffffffffu, pcDraw.hfSteps,
            pcDraw.invWorldSize, pcDraw.baseY, pcDraw.range, pcDraw.invAtlasRes,
            pcDraw.frameUniforms.Get().terrainShadowReach,
            pcDraw.frameUniforms.Get().terrainShadowViewDistance };
        float2 uv = (center.xz - float2(pcDraw.originX, pcDraw.originZ)) * field.invWorldSize;
        float dist = length(center - pcDraw.frameUniforms.Get().cameraPos);
        visibility = min(visibility, HeightfieldSunVisibility(field, uv, center.y, sun, dist));
    }
    [branch] if (visibility > 0.f && pcDraw.frameUniforms.Get().clouds.cloudUvScale > 0.f)
        visibility *= CloudSunVisibility(center, sun, pcDraw.frameUniforms.Get().time,
                                         pcDraw.frameUniforms.Get().clouds);
    return visibility;
}

ParticleVsOut mainVS(uint vertId : SV_VertexID, uint instance : SV_InstanceID)
{
    ParticleVsOut o;

    const float4 kDegenerate = float4(4.0, 4.0, 0.5, 1.0);

    if (instance >= pcDraw.maxParticles ||
        instance >= (uint) MAX_PARTICLES)
    {
        o.clipPos = kDegenerate;
        o.worldPos = 0.0f;
        o.color = 0.0f;
        o.quad = 0.0f;
        o.params = 0.0f;
        return o;
    }

    // Death test BEFORE the remaining field loads: dead slots cost one
    // 16-byte BDA read (posLife carries life in .w) instead of the full
    // 48 bytes the old `ParticleGpu p = ...` aggregate pulled first (DXC
    // scalarized the aggregate to the same three narrow loads, but issued
    // all of them above this branch). NOTE: -O3 is free to hoist
    // side-effect-free loads back above the branch — after rebuilding,
    // disassemble the .spv (spirv-dis) and confirm the params/colorRot
    // OpLoads sit below the early-out OpBranchConditional; if they moved
    // back up, this ordering bought nothing and should be revisited.
    float4 posLife =
        pcDraw.particles.Get().particles[instance].posLife;

    if (posLife.w <= 0.0f)
    {
        o.clipPos = kDegenerate;
        o.worldPos = 0.0f;
        o.color = 0.0f;
        o.quad = 0.0f;
        o.params = 0.0f;
        return o;
    }

    float4 pParams =
        pcDraw.particles.Get().particles[instance].params;
    float4 colorRot =
        pcDraw.particles.Get().particles[instance].colorRot;

    const float alpha = saturate(pcDraw.interpolationAlpha);
    posLife = lerp(pcDraw.particles.Get().particles[instance].previousPosLife, posLife, alpha);
    colorRot = lerp(pcDraw.particles.Get().particles[instance].previousColorRot, colorRot, alpha);

    uint e = (uint) (pParams.y + 0.5f);
    if (e >= (uint) MAX_PARTICLE_EMITTERS)
        e = 0;

    ParticleEmitterGpu em =
        pcDraw.emitters.Get().emitters[e];

    // Two blend modes cannot share a pipeline. Reject instances belonging
    // to the other pass; both passes use the same GPU-resident pool.
    bool premultiplied = em.tail.y > 0.5f;
    if (premultiplied != (pcDraw.renderMode == 1u))
    {
        o.clipPos = kDegenerate;
        o.worldPos = 0.0f;
        o.color = 0.0f;
        o.quad = 0.0f;
        o.params = 0.0f;
        return o;
    }

    float t =
        saturate(1.0f - posLife.w * pParams.x);

    float size =
        lerp(
            max(em.size.x, 1e-4f),
            max(em.size.y, 1e-4f),
            t);
    if (em.life.w == PARTICLE_SHAPE_RAPID || em.life.w == PARTICLE_SHAPE_SHORE ||
        em.life.w == PARTICLE_SHAPE_TERRAIN_DRIFT) {
        // Let passing spray or powder dissolve before its billboard fills the lens.
        size *= smoothstep(.5f, 4.f, length(posLife.xyz - pcDraw.frameUniforms.Get().cameraPos));
    }
    if (em.life.w == PARTICLE_SHAPE_BOX && em.fade.w > 0.0)
    {
        // Hide the toroidal wrap and keep near-eye flakes off the lens.
        // Scale live particles too when crossing into a different ecotope.
        float distanceToEye = length(posLife.xyz - pcDraw.frameUniforms.Get().cameraPos);
        float visibility = smoothstep(.08, .27, distanceToEye / em.fade.w)
                         * (1.0 - smoothstep(.76, 1.0, distanceToEye / em.fade.w));
        size *= visibility * saturate(em.tail.z);
    }

    float2 corner =
        kQuadCorners[vertId < 6u ? vertId : 0u];

    float s, c;
    sincos(colorRot.w, s, c);

    o.quad = corner;
    // A rotating torn blade flutters around its long axis.
    if (em.tail.y == PARTICLE_LEAF)
        corner.y *= (.25f + .75f * abs(c)) / max(em.size.z, 1.f);
    float2 spun = float2(
        corner.x * c - corner.y * s,
        corner.x * s + corner.y * c);

    [branch] if (em.tail.y < -1.f || em.tail.y == PARTICLE_STRANDS)
    {
        // Velocity-aligned sprites shorten as they turn toward the eye.
        float3 v = pcDraw.particles.Get().particles[instance].velSize.xyz;
        float3 viewV = mul(pcDraw.frameUniforms.Get().view, float4(v, 0.f)).xyz;
        float projected = length(viewV.xy);
        float2 axis = projected > .001f ? viewV.xy / projected : float2(1.f, 0.f);
        float aspect = lerp(1.f, em.tail.y == PARTICLE_STRANDS ? em.size.z : -em.tail.y, projected / max(.001f, length(viewV)));
        spun = axis * (corner.x * aspect) + float2(-axis.y, axis.x) * corner.y;
    }
    float2 offset = spun * size;

    float4 centerClip = mul(
        pcDraw.frameUniforms.Get().viewProj,
        float4(posLife.xyz, 1.0f));

    float4 clipOffset = mul(
        pcDraw.frameUniforms.Get().proj,
        float4(offset, 0.0f, 0.0f));

    o.clipPos = centerClip + clipOffset;

    float3 worldOffset = mul(
        pcDraw.frameUniforms.Get().invView,
        float4(offset, 0.0f, 0.0f)).xyz;

    o.worldPos = posLife.xyz + worldOffset;

    float sunVisibility = 1.f;
    [branch] if (em.tail.y >= PARTICLE_FLAKE)
        sunVisibility = ParticleSunVisibility(posLife.xyz, centerClip, size);
    o.color = float4(colorRot.rgb, sunVisibility);
    o.params = float4(t, (float) e, 0.0f, 0.0f);

    return o;
}
