// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// Per-flight visibility snapshot; GPU-writes generations of surviving work.
// Distinct Clear/Commit DISPATCHES with an explicit shader-memory barrier
// between them. The repo's DXC rule compiles every .cs.hlsl with the single
// `mainCS` entry point (DXC emits exactly one OpEntryPoint per invocation),
// so the two legs share that entry point and switch on the push `mode`
// word; the host binds the SAME pipeline twice with different pushes.
#include "gpu_table.hlsli"
#define GS_MAX_WORK 1048576u
#define GS_MAX_COMMANDS (8u * GS_MAX_WORK)
#define GS_MAX_INSTANCES 4194304u
struct RasterIndirectCmd { uint indexCount; uint instanceCount; uint firstIndex; int vertexOffset; uint firstInstance; };
typedef gpu::Table<RasterIndirectCmd, GS_MAX_COMMANDS> RasterCmds;
struct WorkRow { uint4 identity; uint4 detail; };
typedef gpu::Table<WorkRow, GS_MAX_WORK> WorkRows;
struct History { uint generations[GS_MAX_INSTANCES]; };
struct Push {
    GPU_PTR_READ(RasterCmds) commands;
    GPU_PTR_READ(WorkRows) work;
    GPU_PTR_WRITE(History) history;
    uint commandCapacity;
    uint instanceSlots;
    uint historySlots;
    uint mode; // 0 = clear this flight's snapshot, 1 = commit survivors
};
GPU_PUSH(Push, pc);
[numthreads(256, 1, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    if (pc.mode == 0u) {
        if (tid.x < pc.historySlots && tid.x < GS_MAX_INSTANCES)
            pc.history.Get().generations[tid.x] = 0u;
        return;
    }
    const uint i = tid.x;
    if (i >= pc.commandCapacity || i >= GS_MAX_COMMANDS) return;
    const RasterIndirectCmd cmd = pc.commands.Get().rows[i];
    if (cmd.instanceCount == 0u || cmd.indexCount == 0u ||
        cmd.firstInstance >= GS_MAX_WORK) return;
    const WorkRow w = pc.work.Get().rows[cmd.firstInstance];
    if (w.identity.y == 0u || w.identity.x >= pc.instanceSlots ||
        w.identity.x >= pc.historySlots || w.identity.x >= GS_MAX_INSTANCES) return;
    uint ignored;
    InterlockedExchange(pc.history.Get().generations[w.identity.x],
                        w.identity.y, ignored);
}
