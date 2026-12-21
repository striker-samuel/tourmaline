// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Device-side indexed raster command builder. ONE compute writer owns all
// 20 bytes of each command (no mixed transfer/compute writes). Missing geometry
// yields a zero-instance command, never an out-of-bounds memory fetch.
// The caller must validate group and geometry buffer capacities before dispatch,
// and barrier compute storage writes before DrawIndexedIndirect command reads.
#include "gpu_table.hlsli"
#include "gpu_scene_geometry_limits.hlsli"

struct RasterIndexedGeometry {
    uint indexCount;
    uint firstIndex;
    int vertexOffset;
    uint flags;
};
struct RasterDrawGroup {
    uint geometryIndex;
    uint firstInstance;
    uint instanceCount;
    uint flags;
};
struct RasterIndirectCmd {
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int vertexOffset;
    uint firstInstance;
};
typedef gpu::Table<RasterIndexedGeometry, GS_MAX_GEO> RasterGeometryBuffer;
typedef gpu::Table<RasterDrawGroup, GS_MAX_GEO> RasterGroupBuffer;
typedef gpu::Table<RasterIndirectCmd, GS_MAX_GEO> RasterCommandBuffer;

struct RasterDrawBuildPush {
    GPU_PTR_READ(RasterGeometryBuffer) indexedGeometry;
    GPU_PTR_READ(RasterGroupBuffer) groups;
    GPU_PTR_WRITE(RasterCommandBuffer) indirect;
    uint groupCount;
    uint geometryCount;
};
GPU_PUSH(RasterDrawBuildPush, pc);

[numthreads(64, 1, 1)]
void mainCS(uint3 threadId : SV_DispatchThreadID) {
    uint i = threadId.x;
    RasterDrawGroup group;
    if (!gpu::TryLoad(pc.groups, pc.groupCount, i, group))
        return;
    RasterIndirectCmd cmd;
    cmd.indexCount = 0;
    cmd.instanceCount = 0;
    cmd.firstIndex = 0;
    cmd.vertexOffset = 0;
    cmd.firstInstance = 0;
    RasterIndexedGeometry geom;
    if (gpu::TryLoad(pc.indexedGeometry, pc.geometryCount, group.geometryIndex, geom)) {
        cmd.indexCount = geom.indexCount;
        cmd.instanceCount = group.instanceCount;
        cmd.firstIndex = geom.firstIndex;
        cmd.vertexOffset = geom.vertexOffset;
        cmd.firstInstance = group.firstInstance;
    }
    gpu::TryStore(pc.indirect, pc.groupCount, i, cmd);
}
