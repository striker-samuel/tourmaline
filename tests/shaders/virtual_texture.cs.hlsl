// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "virtual_texture.hlsli"

[[vk::binding(0, 0)]] Texture2DArray<float4> pages;
[[vk::binding(1, 0)]] SamplerState linearClamp;
[[vk::binding(2, 0)]] StructuredBuffer<uint> pageTable;
[[vk::binding(3, 0)]] RWStructuredBuffer<uint> feedback;
[[vk::binding(4, 0)]] RWStructuredBuffer<float4> result;

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    result[tid.y * 8 + tid.x] = SampleVirtualPage(
        pages, linearClamp, pageTable, feedback, uint2(513, 257), float2(tid.xy) / 7.0, tid.x % 3);
}
