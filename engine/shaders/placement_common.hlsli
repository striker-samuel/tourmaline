// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// placement_common.hlsli â€” GPU mirror of placement_ids.h + placement_point.h.
// Bit-identical 32-bit integer hashing (plain uint math, no Int64 â€” the
// engine avoids Capability Int64, cf. gfx_types.h's push-constant comments).
// DXC 2018-compatible: no static_assert at global scope.

#ifndef PLACEMENT_COMMON_HLSLI
#define PLACEMENT_COMMON_HLSLI

#include "placement_shared.hlsl.h"

// One camera-local bed in the tail of the shared per-flight root buffer.
// Mirrors PlacementWorldRuntime::ContactSide and ContactBytes.
static const uint CONTACT_SIDE = 96u;
static const uint COVER_SIDE = CONTACT_SIDE / 6u;
struct RootContacts {
    float4 grid;
    float y[CONTACT_SIDE*CONTACT_SIDE];
    float cover[COVER_SIDE*COVER_SIDE];
};

// Winner priority compare: returns true when a beats b (hi, then lo).
bool PlacementPriorityBeats(uint2 a, uint2 b) {
    return (a.y > b.y) || (a.y == b.y && a.x > b.x);
}

// CPU SelectBySlope parity: retain the weighted choice on gentle slopes,
// and use prototype 1 for rock when a layer has >= 2 prototypes.
// Uses the same clamped acos degrees as SlopeDegFromNormal on CPU.
uint PlacementSlopeToRock(uint weightedProto, float3 normal,
    uint protoCount, uint enabled, float thresholdDeg) {
    if (enabled == 0u || protoCount <= 1u)
        return weightedProto;
    // The CPU oracle caps down-facing normals at 90 degrees.
    const float slopeDeg = normal.y >= 1.0f ? 0.0f
        : (normal.y <= 0.0f ? 90.0f
           : acos(clamp(normal.y, 0.0f, 1.0f)) * 57.29578f);
    return slopeDeg > thresholdDeg ? 1u : weightedProto;
}

// Must match C++ RenderInstance (56 bytes): pos(12) rootGrade(4) rotation(16)
// scale(12) proto(4) stableLow(4) customB(4). rotation is a full quaternion
// (xyzw) so baked vegetation keeps its terrain-aligned tilt; the procedural
// scatter shaders write QuatFromYaw.
struct PlacementRenderInstance {
    float3 position;
    uint rootGrade;
    float4 rotation;
    float3 scale;
    uint prototypeId;
    uint stableLow;
    uint customB;
};

// Quaternion -> rotation matrix (q = xyzw). The standard form, shared with
// the mesh-particle draw/cull (MeshParticleQuatMatrix).
float3x3 PlacementQuatMatrix(float4 q)
{
    const float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
    const float xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    const float wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    return float3x3(
        float3(1.0 - 2.0 * (yy + zz), 2.0 * (xy - wz), 2.0 * (xz + wy)),
        float3(2.0 * (xy + wz), 1.0 - 2.0 * (xx + zz), 2.0 * (yz - wx)),
        float3(2.0 * (xz - wy), 2.0 * (yz + wx), 1.0 - 2.0 * (xx + yy)));
}

// Yaw (about +Y) -> quaternion (xyzw), the shader-side mirror of QuatFromYaw.
float4 PlacementQuatFromYaw(float yaw)
{
    float s, c;
    sincos(yaw * 0.5, s, c);
    return float4(0.0, -s, 0.0, c);
}

// Per-tile output: instance array (fixed bound, BDA view allocates
// nothing) + the append-counter triple (16 bytes).
//
//   count    â€” the RAW atomic append result. On overflow it keeps growing
//              past capacity (every over-capacity thread still bumps it);
//              consumers MUST clamp with min(count, capacity) before
//              indexing items[] (the constraint kernels do).
//   overflow â€” how many ACCEPTED candidates the capacity guard dropped.
//              A successful tile reports 0; > 0 is a capacity/diagnostic
//              error, never a silently truncated success.
//   capacity â€” the items[] append bound, written by PlacementPass::
//              ClearTile before every dispatch (DEVICE_LOCAL pages
//              recycle garbage on churn â€” the zero-on-creation
//              convention; the guard reads it back here).
#define PLACEMENT_MAX_TILE_INSTANCES 65536

struct PlacementInstanceBuffer
{
    PlacementRenderInstance items[PLACEMENT_MAX_TILE_INSTANCES];
};

struct PlacementCountBuffer
{
    uint count;
    uint overflow;
    uint capacity;
    uint pad;
};

#endif
