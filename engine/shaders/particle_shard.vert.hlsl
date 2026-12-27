// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "gpu_platform.hlsli"

// Four original UVs, the pivot, launch velocity and angular speed.
// Sharing cooked corners across edges makes the first draw watertight.
struct Shard { float4 top; float4 bottom; float4 pivotSpeed; float4 spin; };
struct Pieces { Shard pieces[65536]; };
struct FracturePush {
    GPU_PTR_READ(Pieces) mesh;
    uint imageIndex;
    float seconds;
    float2 extent;
    float impulse;
    float opacity;
};
GPU_PUSH(FracturePush, pc);
struct Vertex { float4 position : SV_Position; float2 uv : TEXCOORD0; };

Vertex mainVS(uint id : SV_VertexID, uint instance : SV_InstanceID) {
    Shard shard = pc.mesh.Get().pieces[instance];
    float4 pair = id == 0 || id == 1 || id == 5 ? shard.top : shard.bottom;
    float2 uv = id == 1 || id == 2 || id == 3 ? pair.zw : pair.xy;
    float t = pc.seconds;
    float theta = shard.spin.x * t * pc.impulse;
    float s, c;
    sincos(theta, s, c);
    float2 pivot = shard.pivotSpeed.xy;
    // Rotate in display pixels, preserving the aspect ratio of each piece.
    float2 p = (uv - pivot) * pc.extent;
    float2 moved = pivot + float2(c*p.x-s*p.y, s*p.x+c*p.y) / pc.extent;
    moved += t * pc.impulse * (shard.pivotSpeed.zw + float2(0, .56*t));
    Vertex result;
    result.uv = uv;
    result.position = float4((theta == 0 && (t == 0 || pc.impulse == 0) ? uv : moved)*2-1, 0, 1);
    return result;
}
