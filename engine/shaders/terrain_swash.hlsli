// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "terrain_grain.hlsli"

// Coordinates on the ocean contour are shared by the ribbon vertices
// and airborne spray. No pass derives phase from an append-buffer ID.
static const float SwashSpacing = 8.f;
static const float SwashWaterline = 1.f / 9.f;
static const float SwashSpanPhase = 14.45f;
static const float SwashFrequency = 1.65f;
static const float SwashPeakHeight = .60f;
static const float SwashEndDistance = 165.f;

struct SwashProfile {
    float2 crossing, outward;
    float width, eyeDistance, phase, strength, breakage, runup, lift;
};

struct SwashPoint {
    float3 position;
    float crest, wave, rise, phaseCos;
};

float SwashBed(uint atlas, float2 uv)
{
    return textures[NonUniformResourceIndex(atlas)].SampleLevel(samplers[2], saturate(uv), 0).r;
}

SwashProfile SwashAt(float2 crossing, float2 uv, float3 camera, float level, float invWorld,
                     float baseY, float range, uint atlas, float3 shape, float time)
{
    SwashProfile profile;
    // Smooth over the width of a breaker to limit ribbon folds in coves.
    float2 dp = float2(SwashSpacing * invWorld, 0);
    float2 plus = float2(SwashBed(atlas,uv+dp), SwashBed(atlas,uv+dp.yx));
    float2 minus = float2(SwashBed(atlas,uv-dp), SwashBed(atlas,uv-dp.yx));
    float2 slope = plus - minus;
    profile.outward = -slope * rsqrt(max(dot(slope,slope),1e-14f));
    float reach = 1.f + shape.y * TerrainGrain(crossing, 0, 38.f, float2(.8f,.6f)).x;
    // On a steep saddle, divergence on one axis can cancel convergence
    // on the other and fan a single grid column far out to sea. Ease
    // from signed to positive-only curvature over 4-18 percent grade.
    float centre = SwashBed(atlas,uv);
    float2 curvature = plus + minus - 2.f*centre;
    float bend = max(0.f, curvature.x + curvature.y);
    float grade = range * length(slope) / (2.f * SwashSpacing);
    bend = lerp(bend, max(bend, max(curvature.x,curvature.y)), smoothstep(.04f,.18f,grade));
    float width = reach * shape.x;
    float turn = 2.f * bend * width / (SwashSpacing * max(length(slope),1.e-6f));
    profile.width = width * rsqrt(1.f + 2.25f * turn*turn);
    // Project the piecewise-linear contour onto the bilinear heightfield.
    float lift = baseY - level + range * centre;
    crossing += profile.outward * clamp(SwashSpacing*lift / max(range*length(slope),.01f), -.72f,.72f);
    profile.crossing = crossing;
    profile.eyeDistance = length(float3(crossing - camera.xz, level - camera.y));
    float t = time * shape.z;
    float swell = TerrainGrain(crossing, 0.f, 13.f, float2(.8f,.6f)).x;
    float group = TerrainGrain(crossing, 0.f, 6.7f, float2(.96f,-.28f)).x;
    profile.phase = t * SwashFrequency - dot(crossing, float2(.11f,.065f)) + swell * 2.8f + group * 1.7f;
    float set = sin(t * .71f + dot(crossing, float2(.053f,-.092f)) - swell * 2.f);
    profile.strength = smoothstep(-.85f,.55f,set + .45f*swell);
    profile.breakage = smoothstep(-.44f,.55f,group + .40f*swell + .26f*set);
    profile.runup = .5f + .36f*sin(profile.phase) + .14f*set;
    float near = (1.f-smoothstep(74.f,SwashEndDistance,profile.eyeDistance)) * smoothstep(1.4f,7.f,profile.width);
    profile.lift = near * (.46f+.54f*profile.breakage) * (.84f+.16f*profile.strength);
    return profile;
}

float SwashEnvelope(float band)
{
    return smoothstep(.12f,.31f,band) * (1.f-smoothstep(.67f,.98f,band));
}

// Increasing phase seaward moves the train towards land as time advances.
SwashPoint SwashSample(SwashProfile profile, float level, float band)
{
    SwashPoint wavePoint;
    float s, c;
    sincos(profile.phase + SwashSpanPhase * (band - SwashWaterline), s, c);
    wavePoint.wave = .5f + .5f * s;
    wavePoint.phaseCos = c;
    float waveLift = SwashEnvelope(band) * profile.lift;
    wavePoint.crest = wavePoint.wave * wavePoint.wave * waveLift;
    wavePoint.rise = SwashPeakHeight * SwashSpanPhase * waveLift * wavePoint.wave * c / max(1.f,profile.width);
    float2 xz = profile.crossing + profile.outward * (profile.width * (band - SwashWaterline));
    wavePoint.position = float3(xz.x, level + .025f + SwashPeakHeight * wavePoint.crest, xz.y);
    return wavePoint;
}

// The displaced crest is above the plane. Break against the resting
// depth so that the shoal stays fixed as the wave passes.
float SwashShoal(float bedDepth)
{
    return smoothstep(.10f,.42f,bedDepth) * (1.f-smoothstep(1.23f,2.85f,bedDepth));
}

struct SwashFoam {
    float lace, bubbles, patches, fine, front, broken, beads, cap, lip, current;
};

SwashFoam SwashFroth(float2 p, float footprint, float2 outward, float runup, float phaseCos,
                     float breakage, float crest, float shoal)
{
    SwashFoam f;
    // The foreshore follows the wash. On the breaking lip, the local
    // negative cosine increases through the moving peak, carrying foam
    // shoreward even when the previous wave is already drawing back.
    float2 slip = outward * lerp(runup, .51f - .74f*phaseCos, smoothstep(.045f,.29f,crest));
    f.lace = TerrainGrain(p + .68f*slip, footprint, 1.3f, float2(.6f,-.8f)).x;
    f.bubbles = TerrainGrain(p + .35f*slip, footprint, .34f, float2(.96f,.28f)).x;
    f.patches = TerrainGrain(p, footprint, 4.7f, float2(.28f,.96f)).x;
    float3 detail = TerrainGrain(p + .17f*slip, footprint, .095f, float2(-.8f,.6f));
    f.fine = detail.x;
    f.current = .23f * dot(detail.yz,outward);
    // Positive phase cosine is the shore-facing side.
    f.front = smoothstep(-.49f,.31f,phaseCos + .46f*f.lace + .29f*f.fine);
    f.broken = smoothstep(-.22f,.33f,f.patches + .71f*f.lace + .47f*f.bubbles + .32f*(breakage-.5f));
    f.beads = smoothstep(-.23f,.25f,f.bubbles + .37f*f.lace + .78f*f.fine);
    f.cap = shoal * smoothstep(.19f,.65f,crest + .24f*f.lace + .19f*f.bubbles + .11f*f.fine);
    f.lip = f.cap * (.10f+.90f*f.broken) * (.23f+.77f*f.front) * (.49f+.51f*f.beads);
    return f;
}
