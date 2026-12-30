// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define DS_PASS
#include "common.hlsli"

#if DS_MAX_LIGHTS_PER_TILE > 255
#error Widen the tile report ABI before raising the per-tile cap
#endif
struct TileReport { uint words[131072]; };
struct ReportPush {
    GPU_PTR(DsTileStateBuffer) states;
    GPU_PTR(DsLightListBuffer) lists;
    GPU_PTR(TileReport) output;
    uint tiles;
    uint selected;
};
GPU_PUSH(ReportPush, pc);

[numthreads(64, 1, 1)]
void mainCS(uint3 id : SV_DispatchThreadID)
{
    uint i = id.x;
    if (i >= pc.tiles)
        return;
    uint approx = pc.states.Get().states[4 * i + 2];
    uint accurate = pc.states.Get().states[4 * i + 3];
    uint count = pc.states.Get().states[4 * i + 1];
    uint membership = 0;
    if (pc.selected != 0xffffffffu && count != 0)
        membership = DsFinalListFind(pc.states, pc.lists, i, pc.selected) != 0xffffffffu;
    pc.output.Get().words[i] = approx | (accurate << 8) | (count << 16) | (membership << 24);
}
