// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define TERRAIN_NOPC
#include "common.hlsli"

// One cached 97 x 97 patch in world space, bounded by the local light.
struct Patch { float4 bounds; float heights[9409]; };
// Match the prefix used by editor_light_clay.frag.hlsl. The camera
// address is shared, and the vertex-only patch occupies the light slot.
struct Push {
    float4x4 model;
    GPU_PTR_READ(FrameUniforms) frame;
    GPU_PTR_READ(Patch) patch;
};
GPU_PUSH(Push, lens);
struct Output {
    float4 position : SV_Position;
    [[vk::location(0)]] float4 color : COLOR0;
    [[vk::location(1)]] float2 uv : TEXCOORD0;
    [[vk::location(2)]] float3 world : TEXCOORD1;
    [[vk::location(3)]] float3 normal : TEXCOORD2;
    [[vk::location(7)]] nointerpolation uint material : TEXCOORD5;
};
float heightAt(int2 xy) {
    int2 p = clamp(xy,0,96);
    return lens.patch.Get().heights[p.y*97+p.x];
}
Output mainVS(uint id : SV_VertexID) {
    static const int2 offsets[6] = {int2(0,0),int2(0,1),int2(1,0),int2(1,0),int2(0,1),int2(1,1)};
    int2 p=int2((id/6)%96,id/(6*96))+offsets[id%6];
    float4 b=lens.patch.Get().bounds;
    float2 xz=b.xy+b.zw*p;
    Output o;
    o.world=float3(xz.x,heightAt(p),xz.y);
    float dx=heightAt(p+int2(1,0))-heightAt(p-int2(1,0));
    float dz=heightAt(p+int2(0,1))-heightAt(p-int2(0,1));
    o.normal=normalize(float3(-dx/b.z,2,-dz/b.w));
    o.position=mul(lens.frame.Get().viewProj,float4(o.world,1));
    o.color=1; o.uv=0; o.material=0xffffffffu;
    return o;
}
