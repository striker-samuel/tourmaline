// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "world_palette.hlsli"
#include "world_wind.hlsli"

// Mirrors tour::SurfaceLayer. Only scalar graph coefficients cross the
// CPU/GPU boundary. Spatial inputs come from the actual placement site.
struct SurfaceLayer
{
    float4 weights;
    float4 channels;
    float4 shape;
    float4 tint;
};

float ChannelResponse(float amount, float value)
{
    return lerp(1.f, amount < 0.f ? 1.f-value : value, abs(amount));
}

float SurfaceWeight(SurfaceLayer layer, float4 paint, float3 p)
{
    float3 low = PaletteWeights(paint.rb);
    float snow = asfloat(pcT.reliefSettings.y);
    float alpine = snow > 0.f ? smoothstep(snow-240.f,snow+380.f,p.y) : 0.f;
    float4 weights = float4(low * (1.f-alpine),alpine);
    uint slot = uint(layer.channels.w);
    float w = dot(weights,layer.weights);
    if (slot < 4u)
        w *= weights[min(slot,3u)];
    w *= saturate(paint.a) * ChannelResponse(layer.channels.x,paint.g);
    [branch] if (layer.channels.y != 0.f)
    {
        float fertility = WorldPaletteSample(pcT.frameUniforms,PALETTE_SIM,low,float4(1,1,1,1)).g;
        w *= ChannelResponse(layer.channels.y,fertility);
    }
    [branch] if (layer.channels.z != 0.f)
    {
        WindFrame wind = pcT.frameUniforms.Get().wind;
        if (wind.uvScale > 0.f)
            w *= ChannelResponse(layer.channels.z,saturate(length(WorldWindVelocity(wind,p.xz))/32.f));
    }
    return w;
}
