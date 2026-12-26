// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Resolve the selected terrain triangle once per planted tree. The main
// camera, sun and reflected views use the same result for culling and draw.
// The original placement pose and its distance-based LOD stay immutable.
#define PLACEMENT_INSTANCED_PASS
#include "common.hlsli"
#include "placement_common.hlsli"
#include "gpu_platform.hlsli"
#include "placement_ground.hlsli"
#include "terrain_grain.hlsli"
#include "terrain_snow.hlsli"
#include "canopy_lighting.hlsli"
#include "terrain_tracks.hlsli"

struct RootTile {
    uint64_t instances, count, heights;
    uint low, high; // ordered float keys, including current terrain LOD
};
struct RootPush {
    uint64_t tiles, surface, contacts, tracks;
    float2 eye;
    float water;
    uint powder;
};
struct RootHeights {
    float y[PLACEMENT_MAX_TILE_INSTANCES];
};
GPU_PUSH(RootPush, pc);

// Shared by the colour, depth, shadow and reflected tree draws. Match the
// fine snow mesh at its grid vertices. In the mixed alpine transition the
// approximation omits underlying rock relief, grass, roads and river gravel.
void SnowContact(uint i)
{
    if (i >= CONTACT_SIDE * CONTACT_SIDE)
        return;
    float4 map = vk::RawBufferLoad<float4>(pc.surface + 16u);
    float step = map.z / 2048.f;
    float2 origin = map.xy + (floor((pc.eye - map.xy)/step) - CONTACT_SIDE/2u)*step;
    GPU_PTR_WRITE(RootContacts) result = GPU_PTR_WRITE(RootContacts)(pc.contacts);
    if (i == 0u)
        result.Get().grid = float4(origin,step,rcp(step));
    float2 p = origin + float2(i % CONTACT_SIDE, i / CONTACT_SIDE) * step;
    float y = PlacementGroundY(pc.surface,float3(p.x,-1.e20f,p.y));
    float2 snow = vk::RawBufferLoad<float2>(pc.tracks + 8u);
    float alpine = AlpineWeight(snow.y, y);
    [branch] if (y > -1.e19f)
    {
        float rise = TerrainBumps(p, snow.x).x * smoothstep(.15f,1.3f,y-pc.water);
        y += rise - TerrainTrackSample(pc.tracks,p).x;
        [branch] if (alpine > 0.f) {
            float3 a = TerrainGrain(p,0.f,7.1f,float2(.96f,-.28f));
            float3 b = TerrainGrain(p,0.f,2.3f,float2(.28f,.96f));
            float mip = max(0.f, log2(256.f*step) + float(pc.powder >> 16u));
            float h = textures[NonUniformResourceIndex(pc.powder & 65535u)]
                .SampleLevel(samplers[0], TerrainDriftUV(p,.25f), mip).b;
            float drift = (1.f-smoothstep(.48f,.94f,step)) * SnowRidge(p,0.f).x;
            y += clamp(.17f*a.x + .10f*b.x + alpine*(.16f*(h-.5f)+drift),-.14f,.14f);
        }
    }
    result.Get().y[i] = y;
    // The stand and paint fields change much more slowly than the snow.
    // Sample one centre per 6x6 block and let the rim vertices interpolate.
    uint2 cell = uint2(i % CONTACT_SIDE, i / CONTACT_SIDE);
    if (all(cell % 6u == 3u)) {
        float cover = 0.f;
        if (alpine > 0.f && y > -1.e19f)
            cover = GroundCrownCover(pc.surface, float3(p.x, y, p.y))
                  * StandCrownArea(pc.surface, p, 0.f).x;
        result.Get().cover[(cell.y / 6u) * COVER_SIDE + cell.x / 6u] = saturate(cover);
    }
}

[numthreads(128, 1, 1)]
void mainCS(uint3 id : SV_DispatchThreadID)
{
    uint row = id.y;
    if (pc.contacts != 0) {
        if (row == 0u) {
            SnowContact(id.x);
            return;
        }
        --row;
    }
    GPU_PTR_WRITE(RootTile) tile = GPU_PTR_WRITE(RootTile)(pc.tiles + uint64_t(row) * 32u);
    PlacementCountBuffer count = GPU_PTR_READ(PlacementCountBuffer)(tile.Get().count).Get();
    if (id.x >= min(count.count, count.capacity))
        return;
    float3 p = GPU_PTR_READ(PlacementInstanceBuffer)(tile.Get().instances).Get().items[id.x].position;
    float y = PlacementGroundY(pc.surface, p);
    GPU_PTR_WRITE(RootHeights)(tile.Get().heights).Get().y[id.x] = y;

    // A selected LOD triangle can reach outside the harvested source range.
    // Extend it using exactly the root values consumed by all six views.
    uint bits = asuint(y);
    uint key = bits ^ ((bits & 0x80000000u) ? 0xffffffffu : 0x80000000u);
    uint low = WaveActiveMin(key);
    uint high = WaveActiveMax(key);
    if (WaveIsFirstLane()) {
        InterlockedMin(tile.Get().low, low);
        InterlockedMax(tile.Get().high, high);
    }
}
