// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "meshparticles.hlsli"

// One event owns this range through expiry. Thread order and camera
// visibility have no bearing on the stable ordinal chosen at spawn.
struct MotionCounters { uint requested, granted, expired, dropped; };
struct MotionPositions { float4 value[MESHPARTICLE_MAX]; };
struct MotionStep {
    GPU_PTR(ParticleFreeListBuffer) freeList;
    GPU_PTR(MotionCounters) counters;
    uint4 event;      // owner, generation, seed, ask
    uint4 range;      // granted, resource rows, age ticks, life ticks
    float4 controls;  // radius, delay, settle, size
    float4 surface;   // offset, speed cap, release tick, source valid
    float4 color;
    float4 rotation;
    float4x4 model;
    uint4 delta;      // spawn, elapsed ticks, capacity, pose vertex count
    GPU_PTR_READ(MotionPositions) positions; // 192, null on rigid or detached ticks
    uint2 reserved;
};
struct MotionIds { uint4 value[MESHPARTICLE_MAX]; };
#ifdef MOTION_SURFACE
struct MotionTriangle { float4 aCdf, b, c; uint4 indices; };
struct MotionResource { MotionTriangle tri[MESHPARTICLE_MAX]; };
#else
struct MotionTarget { float4 positionRow, rotation; };
struct MotionResource { MotionTarget rows[MESHPARTICLE_MAX]; };
#endif
struct MotionPush {
    GPU_PTR(MeshParticleBuffer) particles;
    GPU_PTR(MotionIds) ids;
    GPU_PTR_READ(MotionResource) resource;
    GPU_PTR_READ(MotionStep) data;
};
GPU_PUSH(MotionPush, pcMotion);

uint MotionHash(uint x) {
    x ^= x >> 16; x *= 0x7feb352du;
    x ^= x >> 15; x *= 0x846ca68bu;
    return x ^ (x >> 16);
}
float MotionUnit(uint key) { return float(MotionHash(key) >> 8) * (1.0 / 16777216.0); }

#ifdef MOTION_SURFACE
void FollowSurface(in MotionStep s, inout MeshParticleGpu p, inout uint4 id, uint key) {
    bool spawn = s.delta.x != 0;
    if (spawn) {
        float sampleArea = MotionUnit(key);
        uint lo = 0, hi = s.range.y;
        while (lo < hi) {
            uint mid = (lo + hi) / 2;
            if (pcMotion.resource.Get().tri[mid].aCdf.w <= sampleArea) lo = mid + 1;
            else hi = mid;
        }
        id.z = min(lo, s.range.y - 1);
        float r = sqrt(MotionUnit(key + 1)), v = MotionUnit(key + 2);
        // Translation owns the old spin lane. xyz = barycentric weights,
        // w = detached. The legacy integrator never runs for this range.
        p.angVelGrav = float4(1 - r, r * (1 - v), r * v, 0);
    }
    float dt = s.delta.y / 60.0;
    if (p.angVelGrav.w > 0) {
        p.posLife.xyz += dt * p.velSize.xyz;
        return;
    }
    if (!spawn && (s.surface.w == 0 || s.range.z >= s.surface.z)) {
        // Freeze at the last valid position on the release tick.
        p.angVelGrav.w = 1;
        return;
    }
    MotionTriangle t = pcMotion.resource.Get().tri[id.z];
    // Triangle identity and area sampling stay in bind space. Fetch
    // positions by source index, never by the draw's current LOD or order.
    if (s.delta.w != 0) {
        t.aCdf.xyz = s.positions.Get().value[t.indices.x].xyz;
        t.b.xyz = s.positions.Get().value[t.indices.y].xyz;
        t.c.xyz = s.positions.Get().value[t.indices.z].xyz;
    }
    float3 a = mul(s.model, float4(t.aCdf.xyz, 1)).xyz;
    float3 b = mul(s.model, float4(t.b.xyz, 1)).xyz;
    float3 c = mul(s.model, float4(t.c.xyz, 1)).xyz;
    float3 n = cross(b - a, c - a);
    float len = length(n);
    if (!(len > 1e-12) || !isfinite(len)) {
        p.angVelGrav.w = 1;
        return;
    }
    float3 pos = a * p.angVelGrav.x + b * p.angVelGrav.y + c * p.angVelGrav.z + n * (s.surface.x / len);
    float3 v = (pos - p.posLife.xyz) / max(dt, 1.0/60.0);
    p.velSize.xyz = spawn ? 0 : v * min(1.0, s.surface.y / max(1e-12, length(v)));
    p.posLife.xyz = pos;
}
#else
void Assemble(in MotionStep s, inout MeshParticleGpu p, inout uint4 id, uint key) {
    if (s.delta.x != 0) {
        MotionTarget t = pcMotion.resource.Get().rows[id.z];
        float3 target = mul(s.model, float4(t.positionRow.xyz, 1)).xyz;
        p.angVelGrav = float4(target, t.positionRow.w * s.controls.y);
        id.w = uint(floor(p.angVelGrav.w * 60));
        float z = 2 * MotionUnit(key) - 1, angle = 6.28318530718 * MotionUnit(key + 1);
        float r = sqrt(saturate(1 - z * z));
        float3 dir = float3(r * cos(angle), r * sin(angle), z);
        p.posLife.xyz = target + s.controls.x * pow(MotionUnit(key + 2), 1.0 / 3.0) * dir;
        float4 a = s.rotation, b = t.rotation;
        p.rot = normalize(float4(a.w*b.xyz + b.w*a.xyz + cross(a.xyz,b.xyz), a.w*b.w - dot(a.xyz,b.xyz)));
        return;
    }
    // Analytic solution over just the active interval, including the
    // fractional row-delay tick. Never integrate gravity or spin again.
    float h = min(s.delta.y / 60.0, s.range.z / 60.0 - p.angVelGrav.w);
    if (h <= 0) return;
    float3 x = p.posLife.xyz - p.angVelGrav.xyz;
    float w = 6.0 / s.controls.z, e = exp(-w * h);
    float3 b = p.velSize.xyz + w * x;
    p.posLife.xyz = p.angVelGrav.xyz + (x + b * h) * e;
    p.velSize.xyz = (p.velSize.xyz - w * b * h) * e;
}
#endif

[numthreads(64,1,1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    MotionStep s = pcMotion.data.Get();
    uint i = tid.x;
    if (i >= s.range.x) return;
    bool spawn = s.delta.x != 0;
    bool expired = s.range.z >= s.range.w;
    // The complete burst shares one lifetime. The free list is the
    // remaining prefix of the range, reclaimed exactly once as a batch.
    if (i == 0 && (spawn || expired)) {
        s.counters.Get().requested = s.event.w;
        s.counters.Get().granted = s.range.x;
        s.counters.Get().expired = expired ? s.range.x : 0;
        s.counters.Get().dropped = s.event.w - s.range.x;
        s.freeList.Get().count = s.delta.z - (expired ? 0 : s.range.x);
    }
    uint slot = s.delta.z - 1 - i;
    uint4 id;
    MeshParticleGpu p;
    if (spawn) {
        id = uint4(s.event.xy, i, 0);
        p = (MeshParticleGpu)0;
        p.rot = s.rotation;
        p.colorEmit = s.color;
        p.params = float4(60.0 / s.range.w, 0, s.controls.ww);
        p.velSize.w = s.controls.w;
    } else {
        id = pcMotion.ids.Get().value[slot];
        if (any(id.xy != s.event.xy)) return;
        p = pcMotion.particles.Get().p[slot];
        p.previousPosLife = p.posLife;
        p.previousRot = p.rot;
        p.previousVelSize = p.velSize;
    }
    if (expired) {
        pcMotion.particles.Get().p[slot].posLife.w = 0;
        return;
    }
    uint key = MotionHash(s.event.z ^ i);
#ifdef MOTION_SURFACE
    FollowSurface(s, p, id, key);
#else
    Assemble(s, p, id, key);
#endif
    p.posLife.w = (s.range.w - s.range.z) / 60.0;
    if (spawn) {
        p.previousPosLife = p.posLife;
        p.previousRot = p.rot;
        p.previousVelSize = p.velSize;
        pcMotion.ids.Get().value[slot] = id;
    }
    pcMotion.particles.Get().p[slot] = p;
}
