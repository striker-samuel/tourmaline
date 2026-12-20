// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

struct CloudLayerParams
{
    uint cloudCoverage;
    uint cloudShape;
    float cloudUvScale;
    float storm;
    float2 wind;
    float lowerY;
    float upperY;
    float2 cloudUvBias;
    uint clampSampler;
    uint pad;
};


// Upper wisps are distant enough for a single surface. The lower bank
// has thickness and can pass between the camera and the mountains.
float CloudCoverage(float2 xz, CloudLayerParams w)
{
    float c = textures[w.cloudCoverage].SampleLevel(samplers[w.clampSampler],
        xz * w.cloudUvScale + w.cloudUvBias, 0).r;
    return lerp(c, 1.f, .9f * w.storm);
}

float3 HighCloud(float3 hdr, float3 eye, float3 ray, float hit, float time,
                 EnvironmentFrameData env, CloudLayerParams w)
{
    float dy = w.upperY - eye.y;
    if (ray.y * dy <= 0.0 || abs(ray.y) < .012 || abs(dy) < 45.)
        return hdr;
    float t = dy / ray.y;
    [branch] if (t >= min(hit, 45500.))
        return hdr;
    float2 xz = eye.xz + ray.xz * t;
    float cover = CloudCoverage(xz, w);
    float2 p = xz - w.wind * (time * 1.63);
    float2 uv = float2(dot(p, float2(.8, -.6)), dot(p, float2(.6, .8)))
                / float2(25400., 14400.) + float2(.17, .45);
    float4 cloud = textures[w.cloudShape].SampleLevel(samplers[0], uv, 0);
    float body = cloud.r + (cloud.a - .5) * (.21 * (1. - smoothstep(11500., 31000., t)));
    float threshold = lerp(.93, .12, cover);
    float thickness = smoothstep(threshold - .09, threshold + .19, body);
    float opacity = thickness * .54 * saturate(cover * 5.);
    opacity *= smoothstep(45., 290., abs(dy)) * smoothstep(0., 190., hit - t);
    opacity *= smoothstep(.012, .075, abs(ray.y)) * (1. - smoothstep(12500., 45500., t));
    float3 sun = normalize(env.sunDirection.xyz + 1e-9);
    float2 slope = cloud.gb * 2. - 1.;
    slope = float2(dot(slope, float2(.8, .6)), dot(slope, float2(-.6, .8)));
    float3 normal = normalize(float3(slope.x, dy < 0. ? .68 : -.68, slope.y));
    float edge = 1. - thickness;
    float rim = pow(saturate(dot(ray, sun)), 12.) * (.10 + .75 * edge);
    float shade = (dy < 0. ? .14 : .035) + .21 * saturate(dot(normal, sun) * .75 + .35)
                + .085 * edge + rim;
    float3 ambient = env.skyZenith.rgb * env.skyZenith.w * (1.20 + .75 * edge);
    float3 direct = env.sunColor.rgb * env.sunColor.w * smoothstep(-.06, .16, sun.y);
    return lerp(hdr, ambient + direct * shade, opacity);
}

float3 CloudBank(float3 hdr, float3 eye, float3 ray, float hit, float time,
                 EnvironmentFrameData env, CloudLayerParams w)
{
    // Intersect a finite slab, including views inside it and grazing rays.
    float halfHeight = min(lerp(360., 610., w.storm), .42 * (w.upperY - w.lowerY));
    if (halfHeight < 1.)
        return hdr;
    float y = eye.y - w.lowerY;
    float dy = abs(ray.y) < 1e-6 ? (ray.y < 0. ? -1e-6 : 1e-6) : ray.y;
    float2 bounds = (float2(-halfHeight, halfHeight) - y) / dy;
    float begin = max(0., min(bounds.x, bounds.y));
    float end = min(min(hit, 40500.), max(bounds.x, bounds.y));
    [branch] if (begin >= end)
        return hdr;

    // Six fixed midpoints keep parallax stable under motion without
    // temporal history. The same packed tile supplies relief and erosion.
    const int steps = 6;
    float stepLen = (end - begin) / steps;
    float3 sun = normalize(env.sunDirection.xyz + 1e-9);
    float forward = pow(saturate(dot(ray, sun)), 12.);
    float3 direct = env.sunColor.rgb * env.sunColor.w * smoothstep(-.06, .16, sun.y);
    float3 ambient = env.skyZenith.rgb * env.skyZenith.w;
    float3 light = 0.;
    float through = 1.;
    [loop] for (int i = 0; i < steps; ++i)
    {
        float t = begin + (i + .5) * stepLen;
        float h = (y + ray.y * t) / halfHeight;
        float2 xz = eye.xz + ray.xz * t;
        float cover = CloudCoverage(xz, w);
        float2 uv = (xz - w.wind * time) / 11700.;
        float4 shape = textures[w.cloudShape].SampleLevel(samplers[0],
            uv + h * float2(.012, -.008), 0);
        float erosion = textures[w.cloudShape].SampleLevel(samplers[0],
            uv.yx * 2.6 + float2(.38, .14) + h * float2(.054, .023), 0).r;
        float envelope = saturate(1. - h * h);
        float body = shape.r + .22 * (erosion - .5) + .13 * (shape.a - .5);
        float threshold = lerp(.95, .15, cover) + .34 * h * h;
        float density = smoothstep(threshold - .09, threshold + .19, body)
                      * envelope * saturate(cover * 5.) * (1. - smoothstep(13500., 40500., t));
        // Approximate sun extinction from the local column above this sample.
        float column = density * (1. - h) / max(.3, sun.y);
        float sunT = exp2(-1.65 * column);
        float relief = saturate(.52 + dot(shape.gb * 2. - 1., sun.xz) * .65 + .35 * h);
        float shade = .035 + sunT * (.11 + .31 * relief + forward * (.12 + .65 * (1. - density)));
        float opacity = 1. - exp2(-density * min(stepLen, 1900.) * .0065);
        light += through * opacity * (ambient * (1.1 + .55 * h) + direct * shade);
        through *= 1. - opacity;
        if (through < .008)
            break;
    }
    return light + hdr * through;
}

float3 CloudLayers(float3 hdr, float3 eye, float3 ray, float hit, float time,
                   EnvironmentFrameData env, CloudLayerParams w)
{
    if (ray.y > 0.)
        hdr = HighCloud(hdr, eye, ray, hit, time, env, w);
    hdr = CloudBank(hdr, eye, ray, hit, time, env, w);
    if (ray.y <= 0.)
        hdr = HighCloud(hdr, eye, ray, hit, time, env, w);
    return hdr;
}
