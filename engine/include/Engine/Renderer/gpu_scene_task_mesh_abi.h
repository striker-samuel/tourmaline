// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
// Scalar-address mirrors of gpu_scene_task_mesh.hlsli. Keep pointer
// and word order identical; check DXC SPIR-V offsets before enabling.
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace tour::gpu_scene {
struct TaskMeshGpuGroup {
    uint32_t workSlot;
    uint32_t firstCluster;
    uint32_t clusterCount;
    uint32_t rasterClass;
};
struct TaskMeshGpuParams {
    uint64_t groups, work, clusters, instances, cullView, rasterView;
    uint64_t geometry, aliases, indices, positions, shading, taskOffsets;
    uint32_t workCount, instanceCount, clusterCount, geometryCount;
    uint32_t aliasCount, indexBase, indexWordCapacity, vertexCapacity;
    uint32_t viewValid, coneEnabled, workCapacity, debugMode; // 0 lit, 1 meshlets, 2 LODs
    uint64_t hiz; // reversed-Z MIN Hi-Z (meshlet occlusion), 0 = disabled
    uint32_t hizWidth, hizHeight, hizMips, hizValid;
    uint64_t meshletVertices;  // indexed-meshlet unique vertex windows (0 = none)
    uint64_t meshletTriangles; // indexed-meshlet local triangle ids (3 u8/uint)
    uint64_t historyPrevious;  // previous group masks predict this frame's depth seed
    uint64_t historyCurrent;   // current group masks for Main and motion
    uint32_t historyCapacity;  // one uint32_t per task group, zero disables temporal culling
    uint32_t historyValid;     // previous history matches scene/geometry revision
    // Motion tail (batched motion mesh shader): the previous camera-relative
    // view + previous instance transforms. 0 = no history (first frame /
    // camera cut); prevSlots bounds the prev read against a shrunken snapshot.
    uint64_t prevView = 0;
    uint64_t prevTransforms = 0;
    uint32_t prevValid = 0;
    uint32_t prevSlots = 0;
    // Main raster extent, independent of the Hi-Z pyramid and swapchain.
    uint32_t sampleWidth = 0, sampleHeight = 0;
};
// Host packet for disjoint writes into the existing 256-byte scene range.
struct TaskMeshGpuPrefix {
    uint64_t work, instances, clusters, positions;
    uint64_t shading, meshletVertices, meshletTriangles, rasterView;
};
inline constexpr uint32_t kTaskMeshPrefixOffset = 0u;
inline constexpr uint32_t kTaskMeshTailOffset = 192u;
inline constexpr uint32_t kTaskMeshTailSize = 48u;
struct TaskMeshGpuPush {
    uint64_t params;
    uint32_t groupBase;
    uint32_t groupCount;
    uint32_t rasterClass;
    uint32_t taskGridX;
    uint32_t temporalPhase;  // 0 normal, 1 seed, 2 remainder, 3 Main
    uint32_t vertexOptFlags; // bit 0 = rigid-transform normalize elision
    // Skinned tail (mirrors GsTaskMeshPush): the frame's deformed heap
    // (5 words/vertex) + the skinned span's global base. Pushed AT DISPATCH
    // (after the skinning pass — the parity-flipped BDA is only known then),
    // never baked into the params buffer. A skinned instance's mesh shader
    // fetches (vertexId - skinDeformedBase) * 5. skinValid = 1 only when the
    // frame ran the skinning pass.
    uint64_t skinDeformed = 0;
    uint32_t skinDeformedBase = 0;
    uint32_t skinValid = 0;
    TaskMeshGpuPrefix prefix{}; // host-only suffix, pushed separately at byte 0
};
struct TaskMeshIndirectCommand {
    uint32_t groupCountX;
    uint32_t groupCountY;
    uint32_t groupCountZ;
};
static_assert(sizeof(TaskMeshGpuGroup) == 16);
static_assert(sizeof(TaskMeshGpuParams) == 240);
static_assert(offsetof(TaskMeshGpuParams, sampleWidth) == 232);
static_assert(offsetof(TaskMeshGpuParams, sampleHeight) == 236);
static_assert(offsetof(TaskMeshGpuParams, shading) == 80);
static_assert(offsetof(TaskMeshGpuParams, workCount) == 96);
static_assert(offsetof(TaskMeshGpuParams, hiz) == 144);
static_assert(offsetof(TaskMeshGpuParams, hizValid) == 164);
static_assert(offsetof(TaskMeshGpuParams, meshletVertices) == 168);
static_assert(offsetof(TaskMeshGpuParams, historyPrevious) == 184);
static_assert(offsetof(TaskMeshGpuParams, historyCapacity) == 200);
static_assert(sizeof(TaskMeshGpuPrefix) == 64);
static_assert(offsetof(TaskMeshGpuPrefix, work) == 0);
static_assert(offsetof(TaskMeshGpuPrefix, instances) == 8);
static_assert(offsetof(TaskMeshGpuPrefix, clusters) == 16);
static_assert(offsetof(TaskMeshGpuPrefix, positions) == 24);
static_assert(offsetof(TaskMeshGpuPrefix, shading) == 32);
static_assert(offsetof(TaskMeshGpuPrefix, meshletVertices) == 40);
static_assert(offsetof(TaskMeshGpuPrefix, meshletTriangles) == 48);
static_assert(offsetof(TaskMeshGpuPrefix, rasterView) == 56);
static_assert(offsetof(TaskMeshGpuPush, prefix) == kTaskMeshTailSize);
static_assert(sizeof(TaskMeshGpuPush) == 112);
static_assert(std::is_trivially_copyable_v<TaskMeshGpuPush>);
static_assert(kTaskMeshPrefixOffset + sizeof(TaskMeshGpuPrefix) == 64);
static_assert(kTaskMeshTailOffset + kTaskMeshTailSize == 240);
static_assert(sizeof(TaskMeshIndirectCommand) == 12);
static_assert(std::is_trivially_copyable_v<TaskMeshGpuParams>);
} // namespace tour::gpu_scene
