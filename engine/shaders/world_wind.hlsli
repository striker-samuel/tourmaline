// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// WindChannel.h packs horizontal velocity in m/s as RG8_SNORM. The
// sampler clamps to the outermost authored point beyond the map.
float2 WorldWindVelocity(WindFrame wind, float2 xz)
{
    if (wind.uvScale <= 0.f)
        return 0;
    float2 uv = xz * wind.uvScale + float2(wind.biasX, wind.biasZ);
    return 32.f * textures[NonUniformResourceIndex(wind.slot)].SampleLevel(
        samplers[NonUniformResourceIndex(wind.samplerIndex)], uv, 0).rg;
}

// Fixed spatial phases avoid rotating a wave around the world origin
// when adjacent velocity samples point in different directions.
float2 WorldWindGust(float2 velocity, float2 xz, float seconds, float gust)
{
    float2 weight = velocity * velocity;
    weight /= max(weight.x + weight.y, 1e-8f);
    float2 phase = xz * float2(.085f, .11f) - sign(velocity) * seconds * float2(1.7f, 2.1f);
    return velocity * (1.f + gust * dot(weight, sin(phase)));
}
