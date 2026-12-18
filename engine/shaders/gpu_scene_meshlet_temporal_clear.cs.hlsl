// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// Clear the acquired flight's task masks or indexed visibility hash.
// Never clear the previous completed flight. A graphics/compute barrier is
// required after this pass and before task-shader history writes.
#include "gpu_platform.hlsli"
#define GS_TEMPORAL_HASH_LIMIT 1048576u
#define GS_MAX_TASK_GROUPS 16777216u
struct History { uint words[GS_MAX_TASK_GROUPS]; };
struct Push { GPU_PTR(History) current; uint capacity; uint groupMasks; uint pad1; uint pad2; };
GPU_PUSH(Push,pc);
[numthreads(256,1,1)]
void mainCS(uint3 tid:SV_DispatchThreadID) {
    const uint i=tid.x;
    if (pc.groupMasks != 0u) {
        [unroll] for (uint j=0u;j<4u;++j) {
            const uint address=i*4u+j;
            if (address<min(pc.capacity,GS_MAX_TASK_GROUPS))
                pc.current.Get().words[address]=0u;
        }
        return;
    }
    if(pc.capacity==0u || pc.capacity>GS_TEMPORAL_HASH_LIMIT ||
       (pc.capacity&(pc.capacity-1u))!=0u) return;
    // Indexed history header (overflow + padding) followed by uint4 entries.
    if(i==0u) pc.current.Get().words[0]=0u;
    if(i<pc.capacity) pc.current.Get().words[4u+4u*i]=0u;
}
