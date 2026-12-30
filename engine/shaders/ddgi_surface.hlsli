// SPDX-License-Identifier: MIT
#pragma once
#include "ddgi_sample.hlsli"

// Diffuse-only receivers (terrain, cutouts, clay) use the same live history,
// visibility, solar interpolation and coverage as the material shader.
// Keep raw irradiance linear until the final diffuse response.
DdgiSampleResult DdgiSurfaceField(DdgiParams p, float3 eye, float3 world,
                                  float3 geometric, float3 n, bool bakedOnly)
{
    DdgiSampleResult live = (DdgiSampleResult)0;
    float weight = bakedOnly ? 0.f : DdgiOuterWeight(p, eye, world);
    [branch] if (weight > 0.f) {
        live = DdgiSampleIrradiance(p, eye, world, geometric, n, n, false).diffuse;
        weight *= live.valid;
    }
    [branch] if (weight < 1.f && (p.bakedPageCount != 0u || p.farMask != 0u)) {
        DdgiSampleResult page = DdgiSampleBakedPages(p, world, geometric, n);
        if (page.valid > 0.f) {
            page.irradiance = lerp(page.irradiance, live.irradiance, weight);
            return page;
        }
    }
    live.valid = weight;
    return live;
}

float3 DdgiSurfaceDiffuse(FrameUniforms frame, float3 world, float3 geometric,
                          float3 n, float3 fallback)
{
    const DdgiParams p = frame.ddgiParams.Get();
    [branch] if (p.strength <= 0.f || (p.debug != 0u && p.debug != 4u))
        return fallback;
    DdgiSampleResult field = DdgiSurfaceField(p, frame.cameraPos, world, geometric, n, p.debug == 4u);
    float3 E = field.irradiance;
    float pivot = .1f * DDGI_PI * max(0.f, frame.env.ground.w);
    float luma = dot(E, float3(.2126f, .7152f, .0722f));
    E *= lerp(1.f, clamp(sqrt(pivot / max(luma, 1.e-5f)), 1.f, 16.f), p.shadowLift);
    return lerp(fallback, E / DDGI_PI, saturate(p.strength) * field.valid);
}
