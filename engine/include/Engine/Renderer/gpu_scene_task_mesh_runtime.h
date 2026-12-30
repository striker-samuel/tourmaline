// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
// Flight-safe GPU Scene task/mesh resources. No GPU readback and no
// 1024-meshlet-per-submesh gate. See MaxTaskGroups below.
#include <Engine/RHI/resource_manager.h>
#include <Engine/Renderer/gpu_scene_raster.h>
#include <Engine/Renderer/gpu_scene_task_mesh_abi.h>
#include <Engine/Rendergraph/rendergraph.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace tour::gpu_scene {

// Scalar layout of GsTaskOffsets. Four (start, count) pairs followed by
// one four-class prefix per block of work. Only active blocks are allocated.
struct TaskMeshClassRange {
    uint32_t first = 0, count = 0;
};
inline constexpr uint32_t kTaskRasterClasses = 4;
inline constexpr uint32_t kTaskWorkBlockSize = 256;
static_assert(sizeof(TaskMeshClassRange) == 8);
[[nodiscard]] constexpr size_t TaskMeshRangeBytes(uint32_t blocks) {
    return kTaskRasterClasses * (sizeof(TaskMeshClassRange) + size_t(blocks) * sizeof(uint32_t));
}

struct TaskMeshGroupCountPush {
    uint64_t work = 0, sceneOffsets = 0, meshes = 0;
    uint64_t aliases = 0, geometry = 0, ranks = 0;
    uint32_t sceneCandidateCount = 0, workCapacity = 0, meshCount = 0;
    uint32_t aliasCount = 0, geometryCount = 0, clusterCount = 0;
    uint64_t taskOffsets = 0;
};
struct TaskMeshGroupScatterPush {
    uint64_t work = 0, taskOffsets = 0, ranks = 0;
    uint64_t meshes = 0, groups = 0;
    uint32_t sceneCandidateCount = 0, workCapacity = 0;
    uint32_t taskGroupCapacity = 0, meshCount = 0;
};
struct TaskMeshDispatchPush {
    uint64_t taskOffsets = 0, arguments = 0;
    uint32_t blocks = 0, taskGroupCapacity = 0; // zero blocks selects unsorted atomic append
    uint32_t maxX = 0, maxY = 0;
};
// The optional wave-aggregated append path shares an unsorted group range
// between classes. Its counter occupies the first range's count word.
struct TaskMeshGroupAppendPush {
    uint64_t work = 0, sceneOffsets = 0, meshes = 0;
    uint64_t aliases = 0, geometry = 0, groups = 0, taskOffsets = 0;
    uint32_t sceneCandidateCount = 0, workCapacity = 0;
    uint32_t taskGroupCapacity = 0, meshCount = 0;
    uint32_t aliasCount = 0, geometryCount = 0, clusterCount = 0;
    uint32_t reserved = 0;
};
struct TaskMeshGroupClearPush {
    uint64_t taskOffsets = 0;
};
static_assert(sizeof(TaskMeshGroupCountPush) == 80);
static_assert(offsetof(TaskMeshGroupCountPush, taskOffsets) == 72);
static_assert(offsetof(TaskMeshGroupScatterPush, ranks) == 16);
static_assert(sizeof(TaskMeshGroupScatterPush) == 56);
static_assert(sizeof(TaskMeshDispatchPush) == 32);
static_assert(sizeof(TaskMeshGroupAppendPush) == 88);
static_assert(sizeof(TaskMeshGroupClearPush) == 8);

struct TaskMeshInputs {
    uint64_t work = 0, sceneOffsets = 0, meshes = 0, aliases = 0;
    uint64_t geometry = 0, clusters = 0, instances = 0;
    uint64_t cullView = 0, rasterView = 0;
    uint64_t indices = 0, positions = 0, shading = 0;
    uint32_t sceneCandidateCount = 0, workCapacity = 0;
    uint32_t meshCount = 0, aliasCount = 0, geometryCount = 0;
    uint32_t clusterCount = 0, instanceCount = 0, indexBase = 0;
    uint32_t indexWordCapacity = 0, vertexCapacity = 0;
    uint32_t worstMeshlets = 0;
    // Tight per-instance upper bound on the total mesh-group count (the
    // "tighter per-instance sum" follow-up). When nonzero, Prepare sizes the
    // groups buffer by this instead of the worst-case workCapacity *
    // ceil(worstMeshlets/32) product — a single high-meshlet mesh (the
    // island's 56k-cluster terrain section) inflates the worst case ~500x
    // past the exact total and would otherwise reject the whole island.
    uint64_t totalGroups = 0;
    uint32_t coneEnabled = 1;
    uint32_t viewValid = 1; // 0 = skip the task-shader frustum rejection (diagnostic)
    uint32_t debugMode = 0; // 0 lit, 1 meshlet colors, 2 LOD colors
    uint64_t hiz = 0;       // reversed-Z MIN Hi-Z BDA (meshlet occlusion)
    uint32_t hizWidth = 0, hizHeight = 0, hizMips = 0, hizValid = 0;
    uint64_t meshletVertices = 0;  // indexed-meshlet unique vertex windows
    uint64_t meshletTriangles = 0; // indexed-meshlet local triangle ids
    uint64_t historyPrevious = 0;
    uint64_t historyCurrent = 0;
    uint32_t historyCapacity = 0;
    uint32_t historyValid = 0;
    // Motion tail (batched motion mesh shader): previous camera-relative
    // view + previous instance transforms, generation-validated. 0 = no
    // history (first frame / camera cut).
    uint64_t prevView = 0;
    uint64_t prevTransforms = 0;
    uint32_t prevValid = 0;
    uint32_t prevSlots = 0;
    // Main raster extent, independent of the Hi-Z pyramid and swapchain.
    uint32_t sampleWidth = 0, sampleHeight = 0;
};
// The task path clears four masks per thread. Indexed clears one hash state.
struct TaskMeshHistoryClearPush {
    uint64_t current = 0;
    uint32_t capacity = 0, groupMasks = 0, pad1 = 0, pad2 = 0;
};
static_assert(sizeof(TaskMeshHistoryClearPush) == 24);
struct TaskMeshTemporalFrame {
    uint64_t current = 0, previous = 0;
    uint32_t capacity = 0, previousValid = 0;
    smvk::LogicalBufferHandle currentLogical{}, previousLogical{};
    TaskMeshHistoryClearPush clear{};
};
struct TaskMeshGroupPrograms {
    smvk::ShaderProgram& count;
    smvk::ShaderProgram& scatter;
    smvk::ShaderProgram& dispatch;
    smvk::ShaderProgram* append;
    smvk::ShaderProgram* clear;
};
struct TaskMeshDispatchPlan {
    TaskMeshGroupCountPush count{};
    TaskMeshGroupScatterPush scatter{};
    TaskMeshDispatchPush indirect{};
    TaskMeshGroupAppendPush append{};
    TaskMeshGroupClearPush clear{};
    TaskMeshGpuPush graphics{};
    uint32_t workCapacity = 0;
    uint32_t taskGroupCapacity = 0;
    uint32_t scanBlocks = 0;
    smvk::BufferHandle indirectHandle{};
    smvk::LogicalBufferHandle indirectLogical{};
    smvk::LogicalBufferHandle groupLogical{};
    smvk::LogicalBufferHandle offsetLogical{};

    // Both paths publish ranges and indirect arguments. Only the stable
    // path needs to scatter after the class bases are known. The caller
    // supplies the cull chain's barrier policy for the two internal edges.
    template <class Dependency>
    void RecordGroups(smvk::CommandBuffer& cmd,
                      const TaskMeshGroupPrograms& programs,
                      bool atomicAppend,
                      Dependency dependency) const {
        const auto run = [&](smvk::ShaderProgram& program, const auto& push, uint32_t x) {
            cmd.BindComputePipeline(program);
            cmd.PushConstants(0, sizeof(push), &push, smvk::ShaderStage::Compute);
            cmd.Dispatch(x, 1, 1);
        };
        auto args = indirect;
        if (atomicAppend) {
            run(*programs.clear, clear, 1);
            dependency(cmd);
            run(*programs.append, append, scanBlocks);
            args.blocks = 0;
        } else {
            run(programs.count, count, scanBlocks);
        }
        dependency(cmd);
        run(programs.dispatch, args, 1);
        if (!atomicAppend) {
            dependency(cmd);
            run(programs.scatter, scatter, scanBlocks);
        }
    }
};

class TaskMeshRuntime {
  public:
    static constexpr uint32_t Flights = smvk::limits::MaxFramesInFlight;
    // Worst-case task-group bound = workCapacity * ceil(worstMeshlets/32).
    // A single instanced high-meshlet mesh (the imported terrain section,
    // 6645 meshlets -> 208 groups/instance) inflates this far above the
    // exact GPU total; 2M rejected the island's framed view outright and
    // silently dropped the task/mesh leg back to indexed raster. 16M covers
    // the full terrain set with headroom. Prefer the tighter per-instance
    // sum whenever the producer supplies it.
    static constexpr uint32_t MaxTaskGroups = 16777216u;
    [[nodiscard]] static constexpr uint32_t GroupCapacity(const TaskMeshInputs& in) {
        uint64_t bound = uint64_t(in.workCapacity) * ((uint64_t(in.worstMeshlets) + 31u) / 32u);
        if (in.totalGroups)
            bound = std::min(bound, in.totalGroups);
        return bound <= MaxTaskGroups ? uint32_t(bound) : 0u;
    }
    static constexpr uint32_t TaskGridX = 1024u;
    struct Flight {
        smvk::Holder<smvk::BufferHandle> ranks, offsets;
        smvk::Holder<smvk::BufferHandle> groups, indirect, params;
        size_t ranksBytes = 0, offsetsBytes = 0;
        size_t groupsBytes = 0, indirectBytes = 0, paramsBytes = 0;
        smvk::LogicalBufferHandle groupsLogical{}, indirectLogical{}, offsetsLogical{};
        smvk::BufferHandle groupsBacking{}, indirectBacking{}, offsetsBacking{};
    };
    std::array<Flight, Flights> flights{};
    struct TemporalFlight {
        smvk::Holder<smvk::BufferHandle> history;
        smvk::LogicalBufferHandle logical{};
        smvk::BufferHandle backing{};
        size_t allocatedBytes = 0;
        uint32_t capacity = 0;
        bool groupMasks = false;
    };
    std::array<TemporalFlight, Flights> temporalFlights{};
    uint32_t previousTemporalFlight = UINT32_MAX;
    uint64_t temporalRevision = 0;

    // Caller derives revision from source topology AND meshlet geometry.
    // Indexed scatter needs exact meshlet keys. Task draws share the same group
    // list throughout one frame, so each group owns one 32-bit visibility mask.
    // Across frames that mask is only a prediction of which current geometry
    // to seed. The remainder tests every lane against the current pyramid.
    // In-flight handoff must be synchronized in the RenderGraph before reading
    // previousLogical and before Main reads the current frame's writes.
    [[nodiscard]] bool PrepareTemporal(smvk::ResourceManager& ctx,
                                       smvk::RenderGraph& rg,
                                       uint32_t flight,
                                       uint32_t expectedMeshlets,
                                       uint64_t revision,
                                       TaskMeshTemporalFrame& out,
                                       bool groupMasks = false) {
        if (flight >= Flights || expectedMeshlets == 0u ||
            (groupMasks && expectedMeshlets > MaxTaskGroups))
            return false;
        if (revision != temporalRevision) {
            previousTemporalFlight = UINT32_MAX;
            temporalRevision = revision;
        }
        uint32_t capacity = expectedMeshlets;
        if (!groupMasks) {
            capacity = 256u;
            while (uint64_t(capacity) < uint64_t(expectedMeshlets) * 2u && capacity < 1048576u)
                capacity <<= 1u;
        }
        TemporalFlight& f = temporalFlights[flight];
        const size_t bytes =
            groupMasks ? size_t(capacity) * sizeof(uint32_t) : size_t(16u) + size_t(capacity) * 16u;
        if (f.history.empty() || f.allocatedBytes < bytes) {
            auto buffer =
                ctx.CreateBuffer(bytes, smvk::BufferType_Storage, "GpuSceneMeshletTemporalHistory");
            if (buffer.empty())
                return false;
            if (!f.logical.empty())
                rg.FreeBuffer(f.logical);
            f.history = std::move(buffer);
            f.logical = rg.AddExternalBuffer(f.history, "GpuSceneMeshletTemporalHistory");
            if (f.logical.empty())
                return false;
            f.backing = smvk::BufferHandle(f.history);
            f.allocatedBytes = bytes;
            f.capacity = capacity;
            if (previousTemporalFlight == flight)
                previousTemporalFlight = UINT32_MAX;
        } else {
            f.capacity = capacity;
        }
        f.groupMasks = groupMasks;
        TaskMeshTemporalFrame next{};
        next.current = ctx.GetBufferDeviceAddress(f.history);
        next.currentLogical = f.logical;
        next.capacity = capacity;
        next.clear = {next.current, capacity, uint32_t(groupMasks), 0u, 0u};
        if (previousTemporalFlight < Flights && previousTemporalFlight != flight) {
            const auto& previous = temporalFlights[previousTemporalFlight];
            // The hash probe mapping depends on table capacity. A resize
            // invalidates the previous cache, never interprets it through
            // the current frame's different mask.
            if (!previous.history.empty() && previous.capacity == capacity &&
                previous.groupMasks == groupMasks) {
                next.previous = ctx.GetBufferDeviceAddress(previous.history);
                next.previousLogical = previous.logical;
                next.previousValid = next.previous != 0u ? 1u : 0u;
            }
        }
        if (next.current == 0u)
            return false;
        out = next;
        return true;
    }

    // Call only once seed, remainder and Main passes were all scheduled.
    void CommitTemporal(uint32_t flight) noexcept {
        previousTemporalFlight = flight < Flights ? flight : UINT32_MAX;
    }
    void InvalidateTemporal() noexcept {
        previousTemporalFlight = UINT32_MAX;
    }

    void Destroy(smvk::RenderGraph& rg) {
        for (auto& f : temporalFlights) {
            if (!f.logical.empty())
                rg.FreeBuffer(f.logical);
            f = TemporalFlight{};
        }
        InvalidateTemporal();
        for (auto& f : flights) {
            if (!f.groupsLogical.empty())
                rg.FreeBuffer(f.groupsLogical);
            if (!f.indirectLogical.empty())
                rg.FreeBuffer(f.indirectLogical);
            if (!f.offsetsLogical.empty())
                rg.FreeBuffer(f.offsetsLogical);
            f = Flight{};
        }
    }

    [[nodiscard]] bool Prepare(smvk::ResourceManager& ctx,
                               smvk::RenderGraph& rg,
                               uint32_t flight,
                               const TaskMeshInputs& in,
                               TaskMeshDispatchPlan& out) {
        if (flight >= Flights || !in.work || !in.sceneOffsets || !in.meshes || !in.aliases ||
            !in.geometry || !in.clusters || !in.instances || !in.cullView || !in.rasterView ||
            !in.indices || !in.positions || !in.shading || !in.workCapacity || !in.worstMeshlets ||
            !in.meshCount || !in.aliasCount || !in.geometryCount || !in.instanceCount ||
            !in.indexWordCapacity || !in.vertexCapacity || in.workCapacity > 1048576u ||
            in.sceneCandidateCount > 1048576u || in.meshCount > kMaxRasterDrawGroups ||
            in.aliasCount > kMaxRasterDrawGroups || in.geometryCount > kMaxRasterDrawGroups ||
            in.clusterCount > 4194304u || in.instanceCount > 4194304u ||
            in.indexWordCapacity > 2048u * 1024u * 1024u / 4u || in.vertexCapacity > 44739242u)
            return false;
        const uint32_t groupCapacity = GroupCapacity(in);
        if (!groupCapacity || (in.historyCapacity != 0u &&
                               (in.historyCapacity != groupCapacity || !in.historyCurrent ||
                                (in.historyValid && !in.historyPrevious))))
            return false;
        const uint32_t blocks = (in.workCapacity + kTaskWorkBlockSize - 1u) / kTaskWorkBlockSize;
        Flight& f = flights[flight];
        const auto ensure = [&](smvk::Holder<smvk::BufferHandle>& h,
                                size_t& capacity,
                                size_t bytes,
                                const char* name) -> bool {
            if (!h.empty() && capacity >= bytes)
                return true;
            auto next = ctx.CreateBuffer(bytes, smvk::BufferType_Storage, name);
            if (next.empty())
                return false;
            h = std::move(next);
            capacity = bytes;
            return true;
        };
        if (!ensure(f.ranks,
                    f.ranksBytes,
                    size_t(in.workCapacity) * sizeof(uint32_t),
                    "Task mesh ranks") ||
            !ensure(
                f.offsets, f.offsetsBytes, TaskMeshRangeBytes(blocks), "Task mesh class ranges") ||
            !ensure(f.groups,
                    f.groupsBytes,
                    size_t(groupCapacity) * sizeof(TaskMeshGpuGroup),
                    "Task mesh groups") ||
            !ensure(f.indirect,
                    f.indirectBytes,
                    kTaskRasterClasses * sizeof(TaskMeshIndirectCommand),
                    "Task mesh indirect") ||
            !ensure(f.params, f.paramsBytes, sizeof(TaskMeshGpuParams), "Task mesh parameters"))
            return false;

        const uint64_t ranks = ctx.GetBufferDeviceAddress(f.ranks);
        const uint64_t offsets = ctx.GetBufferDeviceAddress(f.offsets);
        const uint64_t groups = ctx.GetBufferDeviceAddress(f.groups);
        const uint64_t indirect = ctx.GetBufferDeviceAddress(f.indirect);
        const uint64_t params = ctx.GetBufferDeviceAddress(f.params);
        if (!ranks || !offsets || !groups || !indirect || !params)
            return false;

        if (f.groupsBacking != smvk::BufferHandle(f.groups)) {
            if (!f.groupsLogical.empty())
                rg.FreeBuffer(f.groupsLogical);
            f.groupsLogical = rg.AddExternalBuffer(f.groups, "GpuSceneTaskMeshGroups");
            f.groupsBacking = smvk::BufferHandle(f.groups);
        }
        if (f.indirectBacking != smvk::BufferHandle(f.indirect)) {
            if (!f.indirectLogical.empty())
                rg.FreeBuffer(f.indirectLogical);
            f.indirectLogical = rg.AddExternalBuffer(f.indirect, "GpuSceneTaskMeshIndirect");
            f.indirectBacking = smvk::BufferHandle(f.indirect);
        }
        if (f.offsetsBacking != smvk::BufferHandle(f.offsets)) {
            if (!f.offsetsLogical.empty())
                rg.FreeBuffer(f.offsetsLogical);
            f.offsetsLogical = rg.AddExternalBuffer(f.offsets, "GpuSceneTaskMeshOffsets");
            f.offsetsBacking = smvk::BufferHandle(f.offsets);
        }
        if (f.groupsLogical.empty() || f.indirectLogical.empty() || f.offsetsLogical.empty())
            return false;

        TaskMeshGpuParams p{groups,
                            in.work,
                            in.clusters,
                            in.instances,
                            in.cullView,
                            in.rasterView,
                            in.geometry,
                            in.aliases,
                            in.indices,
                            in.positions,
                            in.shading,
                            offsets,
                            in.workCapacity,
                            in.instanceCount,
                            in.clusterCount,
                            in.geometryCount,
                            in.aliasCount,
                            in.indexBase,
                            in.indexWordCapacity,
                            in.vertexCapacity,
                            in.viewValid,
                            in.coneEnabled,
                            in.workCapacity,
                            in.debugMode,
                            in.hiz,
                            in.hizWidth,
                            in.hizHeight,
                            in.hizMips,
                            in.hizValid,
                            in.meshletVertices,
                            in.meshletTriangles,
                            in.historyPrevious,
                            in.historyCurrent,
                            in.historyCapacity,
                            in.historyValid,
                            in.prevView,
                            in.prevTransforms,
                            in.prevValid,
                            in.prevSlots,
                            in.sampleWidth,
                            in.sampleHeight};
        ctx.UploadDataToBuffer(
            f.params,
            &p,
            sizeof(p),
            smvk::PipelineStage(smvk::PipelineStageBit_Task | smvk::PipelineStageBit_Mesh),
            smvk::AccessFlags::ShaderRead);

        TaskMeshDispatchPlan next{};
        next.count = {in.work,
                      in.sceneOffsets,
                      in.meshes,
                      in.aliases,
                      in.geometry,
                      ranks,
                      in.sceneCandidateCount,
                      in.workCapacity,
                      in.meshCount,
                      in.aliasCount,
                      in.geometryCount,
                      in.clusterCount,
                      offsets};
        next.scatter = {in.work,
                        offsets,
                        ranks,
                        in.meshes,
                        groups,
                        in.sceneCandidateCount,
                        in.workCapacity,
                        groupCapacity,
                        in.meshCount};
        next.append = {in.work,
                       in.sceneOffsets,
                       in.meshes,
                       in.aliases,
                       in.geometry,
                       groups,
                       offsets,
                       in.sceneCandidateCount,
                       in.workCapacity,
                       groupCapacity,
                       in.meshCount,
                       in.aliasCount,
                       in.geometryCount,
                       in.clusterCount};
        next.clear = {offsets};
        // Task-dispatch X/Y grid, sized from the device's mesh-shader limits
        // (VkPhysicalDeviceMeshShaderPropertiesEXT) instead of a hardcoded
        // 1024x1024. The old fixed grid capped the total at 1,048,576 task
        // groups; scenes past that (the Bistro 1024 grid at ~2.8M groups)
        // overflowed y > maxY in the indirect fill, which zeroed the dispatch
        // and drew nothing while smaller scenes (Sponza) drew correctly.
        const smvk::MeshShaderLimits& meshLimits = smvk::GetMeshShaderLimits();
        uint32_t taskGridX = meshLimits.maxTaskWorkGroupCount[0] != 0u
                                 ? meshLimits.maxTaskWorkGroupCount[0]
                                 : TaskGridX;
        uint32_t taskMaxY = meshLimits.maxTaskWorkGroupCount[1] != 0u
                                ? meshLimits.maxTaskWorkGroupCount[1]
                                : TaskGridX;
        if (meshLimits.maxTaskWorkGroupTotalCount != 0u) {
            taskGridX = std::min(taskGridX, meshLimits.maxTaskWorkGroupTotalCount);
            taskMaxY = std::min(taskMaxY, meshLimits.maxTaskWorkGroupTotalCount / taskGridX);
        }
        next.indirect = {offsets, indirect, blocks, groupCapacity, taskGridX, taskMaxY};
        // vertexOptFlags (was reservedTemporal): bit 0 = rigid-transform
        // normalize elision, toggled by TOURMALINE_FAST_VERTEX for the A/B
        // measurement of the mesh-stage vertex cost.
        static const uint32_t s_vertexOptFlags = [] {
            const char* e = std::getenv("TOURMALINE_FAST_VERTEX");
            return (e && std::atoi(e) != 0) ? 1u : 0u;
        }();
        next.graphics = {
            params, 0u, groupCapacity, 0u, taskGridX, 0u, s_vertexOptFlags, 0u, 0u, 0u};
        next.graphics.prefix = {in.work,
                                in.instances,
                                in.clusters,
                                in.positions,
                                in.shading,
                                in.meshletVertices,
                                in.meshletTriangles,
                                in.rasterView};
        next.workCapacity = in.workCapacity;
        next.taskGroupCapacity = groupCapacity;
        next.scanBlocks = blocks;
        next.indirectHandle = f.indirect;
        next.indirectLogical = f.indirectLogical;
        next.groupLogical = f.groupsLogical;
        next.offsetLogical = f.offsetsLogical;
        out = next;
        return true;
    }
};
} // namespace tour::gpu_scene
