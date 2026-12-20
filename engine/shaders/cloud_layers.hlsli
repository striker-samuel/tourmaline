// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

struct CloudLayerParams
{
    uint cloudCoverage;
    uint cloudShape;
    float cloudUvScale;
    float reserved;
    float2 wind;
    float lowerY;
    float upperY;
    float2 cloudUvBias;
    uint clampSampler;
    uint pad;
};


// Two thin sheets, one coverage lookup and one packed shape tap per hit.
// A world-locked weather map controls where the drifting detail condenses.
float3 CloudLayer(float3 hdr, float3 eye, float3 ray, float hit, bool high,
                  float time, EnvironmentFrameData env, CloudLayerParams w)
{
    float dy = (high ? w.upperY : w.lowerY) - eye.y;
    // Fade the sheet into local mist while crossing its altitude. Do not
    // stretch a horizon-parallel ray or project through foreground terrain.
    [branch]
    if (ray.y * dy <= 0.0 || abs(ray.y) < 0.012 || abs(dy) < 45.0)
        return hdr;
    float t = dy / ray.y;
    [branch]
    if (t >= min(hit, 45500.0))
        return hdr;
    float2 xz = eye.xz + ray.xz * t;
    float coverage = textures[w.cloudCoverage].SampleLevel(samplers[w.clampSampler],
        xz * w.cloudUvScale + w.cloudUvBias, 0).r;
    float2 p = xz - w.wind * (time * (high ? 1.63 : 1.0));
    // Rotate the upper sheet and stretch the wisps along one axis.
    float2 uv = high ? float2(dot(p, float2(.8, -.6)), dot(p, float2(.6, .8)))
                       / float2(25400.0, 14400.0) + float2(.17, .45)
                     : p * (1.0 / 11700.0);
    float4 cloud = textures[w.cloudShape].SampleLevel(samplers[0], uv, 0);
    float nearDetail = 1.0 - smoothstep(11500.0, 31000.0, t);
    float body = cloud.r + (cloud.a - .5) * (.21 * nearDetail);
    float threshold = lerp(.93, .12, coverage);
    float thickness = smoothstep(threshold - .09, threshold + .19, body);
    float opacity = thickness * (high ? .54 : .93) * saturate(coverage * 5.0);
    opacity *= smoothstep(45.0, 290.0, abs(dy)) * smoothstep(0.0, 190.0, hit - t);
    opacity *= smoothstep(.012, .075, abs(ray.y)) * (1.0 - smoothstep(12500.0, 45500.0, t));

    // The same relief is lit from above and below. A dark underside and
    // a forward-scattering rim approximate depth without a cloud march.
    float3 sun = normalize(env.sunDirection.xyz + 1e-9);
    float2 slope = cloud.gb * 2.0 - 1.0;
    if (high)
        slope = float2(dot(slope, float2(.8, .6)), dot(slope, float2(-.6, .8)));
    float up = dy < 0.0 ? 1.0 : -1.0;
    float3 normal = normalize(float3(slope.x, up * .68, slope.y));
    float relief = saturate(dot(normal, sun) * .75 + .35);
    float edge = 1.0 - thickness;
    float rim = pow(saturate(dot(ray, sun)), 12.0) * (.10 + .75 * edge);
    float shade = (dy < 0.0 ? .14 : .035) + .21 * relief + .085 * edge + rim;
    float3 ambient = env.skyZenith.rgb * env.skyZenith.w * (1.20 + .75 * edge);
    float3 direct = env.sunColor.rgb * env.sunColor.w * smoothstep(-.06, .16, sun.y);
    return lerp(hdr, ambient + direct * shade, opacity);
}

float3 CloudLayers(float3 hdr, float3 eye, float3 ray, float hit, float time,
                   EnvironmentFrameData env, CloudLayerParams weather)
{
    // Far sheet first, including observers above both decks.
    hdr = CloudLayer(hdr, eye, ray, hit, ray.y > 0, time, env, weather);
    return CloudLayer(hdr, eye, ray, hit, ray.y <= 0, time, env, weather);
}
