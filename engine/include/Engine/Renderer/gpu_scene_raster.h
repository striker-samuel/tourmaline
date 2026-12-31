// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// Indexed raster ABI for GPU-scene-generated indirect graphics commands.
// This is distinct from transient meshlet geometryId. A publisher must
// resolve the actual index/vertex ranges before a raster work item can use it.
// ABI mirrors engine/shaders/gpu_scene_raster_drawbuild.cs.hlsl.

#include <Engine/Core/double_float.h>

#include <glm/glm.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <type_traits>

namespace tour::gpu_scene {

// World-level raster draw-group budget. One draw group is one (mesh, LOD,
// surface) native indexed range; a multi-surface mesh consumes several. The
// ceiling MUST exceed kMaxMeshes (gpu_scene_static.h) with headroom for the
// Gfx-prefix slots + multi-surface meshes: at kMaxMeshes == this ceiling the
// native-range table fills before every resident mesh registers, and the
// highest-indexed meshes get InvalidIndex -> lod-not-filterable -> held
// (holes). The per-flight publisher buffers double to the ACTUAL geometry
// count, so this is an admission ceiling, not a reservation.
// HLSL mirror: GS_MAX_GEO (gpu_scene_geometry_limits.hlsli).
inline constexpr uint32_t kMaxRasterDrawGroups = 524288;
// Sorted CPU work only. Ordinary raster classes occupy the low bits of detail.z.
inline constexpr uint32_t kSortedBlendRejectBack = 0x80000000u;
// Eight fixed PSO classes: bit 0 = double-sided, bit 1 = alpha-mask,
// bit 2 = material shader family (ProjectLit). Classes 0-3 are StandardLit,
// classes 4-7 are the same coverage/culling matrix with the ProjectLit
// fragment shader. Each class occupies one contiguous indirect range; each
// work record selects exactly one class, preserving its original
// firstInstance slot. Depth/G-buffer/motion need no family distinction
// (ProjectLit hooks are color-only), so those passes draw the family bit as
// an extra bin with the SAME program.
inline constexpr uint32_t kRasterPipelineClassCount = 8;
// Directional cascades bind one opaque pipeline (front cull), then masked
// with back cull and masked with no cull. Neither shader uses the lit family.
inline constexpr uint32_t kShadowPipelineClassCount = 3;
// Eight bins at full work capacity would take 65,536 groups at 128 lanes.
// Keep each raster command pass inside the portable 65,535 X-group limit.
inline constexpr uint32_t kRasterCommandThreads = 256;
[[nodiscard]] constexpr uint32_t RasterCommandGroups(uint32_t count) {
    return (count + kRasterCommandThreads - 1u) / kRasterCommandThreads;
}
inline constexpr uint32_t kRasterPipelineDoubleSided = 1;
inline constexpr uint32_t kRasterPipelineMasked = 2;
inline constexpr uint32_t kRasterPipelineMaskedDoubleSided = 3;
inline constexpr uint32_t kRasterPipelineProjectLit = 4;

// Data-driven pipeline-class key (the "bin description"): the raster /
// coverage / culling matrix that selects one PSO class. The fixed 8-class
// encoding above is the CURRENT manifest; the key form lets the class set
// grow (more cull modes, raster modes, blend modes, shader families) without
// renumbering the hot path. rasterMode is reserved for the future
// indexed-vs-meshlet / blend split.
struct RasterPipelineKey {
    uint32_t doubleSided = 0; // 0 = back-culled, 1 = no cull
    uint32_t masked = 0;      // 0 = opaque, 1 = alpha-tested cutout
    uint32_t projectLit = 0;  // 0 = StandardLit, 1 = ProjectLit family
    uint32_t rasterMode = 0;  // reserved (future bins)
    bool operator==(const RasterPipelineKey&) const = default;
};

// The current manifest: 8 classes = (doubleSided, masked, projectLit).
// Extensible: a future manifest appends rasterMode / blendMode bits and
// grows kRasterPipelineClassCount without renumbering the low 8.
[[nodiscard]] inline constexpr uint32_t RasterPipelineClass(RasterPipelineKey k) {
    return (k.doubleSided ? kRasterPipelineDoubleSided : 0u) |
           (k.masked ? kRasterPipelineMasked : 0u) |
           (k.projectLit ? kRasterPipelineProjectLit : 0u);
}

// Immutable, GPU-addressable indexed-geometry descriptor. One per compatible
// raster geometry registration; managed separately from per-frame visibility.
struct alignas(16) IndexedGeometry {
    uint32_t indexCount = 0;
    uint32_t firstIndex = 0;
    int32_t vertexOffset = 0;
    uint32_t flags = 0; // reserved; not a residency/generation proof
};

// One group of compacted visible references, after GPU selection/grouping.
// firstInstance is an offset into the per-flight visible-reference stream.
struct alignas(16) RasterGroup {
    uint32_t geometryIndex = 0;
    uint32_t firstInstance = 0;
    uint32_t instanceCount = 0;
    uint32_t flags = 0;
};

// VkDrawIndexedIndirectCommand exact ABI; written in full by compute.
struct RasterIndirectCommand {
    uint32_t indexCount = 0;
    uint32_t instanceCount = 0;
    uint32_t firstIndex = 0;
    int32_t vertexOffset = 0;
    uint32_t firstInstance = 0;
};

// A task-only frame can have an allocated raster stream containing
// nothing but empty commands. Main and motion must agree on when the
// native meshes after the meshlet boundary still need indexed draws.
[[nodiscard]] constexpr bool NeedsIndexedRaster(bool taskActive, bool nativeSuffix) noexcept {
    return !taskActive || nativeSuffix;
}

// A task frame only builds indexed commands for the native suffix.
// If only indexed motion is available, retain the full indexed stream
// before raster work is partitioned. A suffix cannot cover meshlets.
[[nodiscard]] constexpr bool NeedsFullIndexedMotion(bool requested,
                                                    bool indexedReady,
                                                    bool taskReady) noexcept {
    return requested && indexedReady && !taskReady;
}

// A successfully prepared empty raster view owns its GPU sources too.
// No motion shader runs for it. Failed admission, missing motion programs
// with nonempty work and genuinely legacy items still need direct draws.
[[nodiscard]] constexpr bool MotionOwnsGpuSources(bool taskMotion,
                                                  bool indexedMotion,
                                                  bool rasterActive,
                                                  bool taskActive,
                                                  uint32_t commandCapacity) noexcept {
    return taskMotion || (!taskActive && (indexedMotion || (rasterActive && commandCapacity == 0)));
}

// Choose once at startup. Indexed meshlet selection takes precedence over
// a task override. Placement requests its own backend independently.
[[nodiscard]] constexpr bool WantsTaskMesh(bool indexedMeshlets,
                                           std::optional<bool> taskOverride,
                                           bool preferIndexed) noexcept {
    return !indexedMeshlets && taskOverride.value_or(!preferIndexed);
}

// Only eight-bin indexed raster carries the ProjectLit family bit. An
// explicit task request still runs the strict admission diagnostics.
[[nodiscard]] constexpr bool NeedsIndexedProjectLit(uint32_t projectLitCount,
                                                    bool forceTaskMesh) noexcept {
    return projectLitCount != 0 && !forceTaskMesh;
}

// The compact kernel only emits the four StandardLit classes and cannot
// address native geometry appended after the cooked meshlet table.
[[nodiscard]] constexpr bool CanCompactIndexedMeshlets(uint32_t projectLitCount,
                                                       bool nativeSuffix) noexcept {
    return projectLitCount == 0 && !nativeSuffix;
}

// Counted whole-submesh draws keep the sparse source intact for Hi-Z and
// visibility history. Each flight reuses one scratch buffer, laid out as
// [8 draw counts][block prefixes + end per bin][aligned indirect commands].
struct RasterPackLayout {
    uint32_t stride = 0;
    uint32_t bins = 0;
    uint32_t blocks = 0;
    uint32_t commandOffset = 0; // bytes, zero selects the fixed-stride path
    [[nodiscard]] constexpr size_t Bytes() const {
        return commandOffset + size_t(bins) * stride * sizeof(RasterIndirectCommand);
    }
};
[[nodiscard]] constexpr RasterPackLayout PlanRasterPack(uint32_t capacity,
                                                        bool projectLit,
                                                        uint32_t deviceLimit) {
    const uint32_t stride = capacity / kRasterPipelineClassCount;
    if (capacity % kRasterPipelineClassCount || !stride || stride > (1u << 20) ||
        stride > deviceLimit)
        return {};
    const uint32_t bins = projectLit ? kRasterPipelineClassCount : kRasterPipelineProjectLit;
    const uint32_t blocks = (stride + 255u) / 256u;
    const uint32_t words = kRasterPipelineClassCount + bins * (blocks + 1u);
    return {stride, bins, blocks, (words * 4u + 15u) & ~15u};
}

// Mirrors gpu_scene_raster_pack.cs.hlsl. The output command address is
// the same buffer as the count table, advanced by layout.commandOffset.
struct alignas(8) RasterPackPush {
    uint64_t source, table, output;
    uint32_t stride, phase;
};
static_assert(sizeof(RasterPackPush) == 32 && offsetof(RasterPackPush, phase) == 28);

// Main and motion replay the same indirect stream. Compact bins have
// independent offsets and GPU-written counts, with undefined tails.
template <typename CommandBuffer, typename Buffer>
inline void DrawIndexedRasterBin(CommandBuffer& cmd,
                                 Buffer commands,
                                 uint32_t commandCapacity,
                                 uint32_t bin,
                                 bool compact,
                                 Buffer classCounts,
                                 const uint32_t (&offsets)[4],
                                 const uint32_t (&capacities)[4],
                                 uint32_t packedOffset = 0) {
    constexpr uint32_t stride = sizeof(RasterIndirectCommand);
    if (compact) {
        if (bin >= kRasterPipelineProjectLit)
            return;
        cmd.DrawIndexedIndirectCount(commands,
                                     uint64_t(offsets[bin]) * stride,
                                     classCounts,
                                     uint64_t(bin) * sizeof(uint32_t),
                                     capacities[bin],
                                     stride);
        return;
    }
    if (bin >= kRasterPipelineClassCount)
        return;
    constexpr uint32_t chunk = 65535;
    const uint32_t binStride = commandCapacity / kRasterPipelineClassCount;
    if (packedOffset) {
        cmd.DrawIndexedIndirectCount(commands,
                                     packedOffset + uint64_t(bin * binStride) * stride,
                                     commands,
                                     uint64_t(bin) * sizeof(uint32_t),
                                     binStride,
                                     stride);
        return;
    }
    for (uint32_t first = 0; first < binStride; first += chunk)
        cmd.DrawIndexedIndirect(commands,
                                uint64_t(bin * binStride + first) * stride,
                                std::min(chunk, binStride - first),
                                stride);
}

// Stable identity carried in a transient visible-reference list.
struct InstanceReference {
    uint32_t slot = 0xffffffffu;
    uint32_t generation = 0;
};

// The direct GPU-scene work-to-raster path: each GPU-produced submesh work
// record maps to one indirect command and one SV_InstanceID work slot.
// Work rows already carry the persistent instance (slot,generation) pair.
// This intermediate form does not require CPU per-instance grouping.
struct RasterWorkDrawBuildPush {
    uint64_t work = 0;        // SceneSubmeshWork[] generated on GPU
    uint64_t workOffsets = 0; // workOffsets[candidateCount] = GPU work count
    uint64_t indexedGeometry = 0;
    uint64_t indirect = 0;
    uint32_t candidateCount = 0;
    uint32_t geometryCount = 0;
    uint32_t commandCapacity = 0;
    uint32_t reserved = 0;        // per-class command stride (work capacity)
    uint64_t geometryAliases = 0; // revision-local ID -> stable descriptor slot
    uint32_t aliasCount = 0;
    // Meshlet ownership boundary (mixed path): when the task/mesh path owns
    // the meshleted meshes this frame, the draw-build skips transient ids
    // below this boundary (they are drawn by the mesh shader), leaving only
    // the native-suffix (indexed-raster) subset. 0 disables the skip.
    uint32_t meshletBoundary = 0;
    // Optional per-dispatch statistics sink (benchmark): a ShadowCasterStats
    // BDA plus an enable flag. The draw-build atomically accumulates the
    // submitted triangle count; the caller zeroes the buffer before dispatch
    // and reads it back after. statsEnabled==0 skips the atomics entirely.
    uint64_t stats = 0;
    uint32_t statsEnabled = 0;
    // 0 lit, 1 fixed shadow bins, 2 compact shadow bins, 3 clear shadow counts.
    uint32_t directionalShadow = 0;
};

// GPU-side shadow-caster statistics (atomic-accumulated; caller-cleared).
// triCount/casterCount are written by the draw-build; lodHist by the
// work-select (the selected LOD distribution).
struct alignas(16) ShadowCasterStats {
    uint32_t triCount = 0;     // sum of indexCount/3 over emitted draw commands
    uint32_t casterCount = 0;  // emitted command count (visible casters)
    uint32_t lodHist[16] = {}; // selected-LOD histogram (LOD 0 = finest)
    uint32_t reserved0 = 0;
    uint32_t reserved1 = 0;
};
static_assert(sizeof(ShadowCasterStats) == 80);

// CPU oracle for GPU Scene's camera-relative dither input. Subtract the
// real double-precision eye before rounding to shader float: a float32
// absolute-world position cannot express the 0.5m..3m dissolve at 1e12.
[[nodiscard]] inline float GpuSceneCloseupDitherCoverage(const glm::dvec3& worldPosition,
                                                         const glm::dvec3& cameraWorld) {
    constexpr float hideM = 0.5f;
    constexpr float solidM = 3.0f;
    const glm::vec3 relative(worldPosition - cameraWorld);
    const float distance = glm::length(relative);
    return std::clamp((distance - hideM) / (solidM - hideM), 0.0f, 1.0f);
}

// Static-opaque raster VS input: world position is rebased against this
// double-float origin before the relative VP is evaluated. The lit fragment
// still uses float world positions like the legacy raster shaders.
struct alignas(16) RasterViewData {
    glm::mat4 relativeViewProjection{1.0f};
    tour::DoubleFloat3 origin{};
};

// HLSL RasterVsPush begins at byte offset 192 of the shared 256B
// scene push. Shader locations 0..10 match gfxmesh_lit.frag.hlsl.
inline constexpr uint32_t kRasterVsPushOffset = 192;
struct RasterVsPush {
    uint64_t work = 0;
    uint64_t instances = 0;
    uint64_t view = 0;
    uint32_t instanceSlots = 0;
    uint32_t workSlots = 0;
    // Skinned-instance tail (mirrors gpu_scene_raster.vert.hlsl): the frame's
    // deformed heap (5 words/vertex) + the skinned span's global base. A
    // skinned instance fetches (vertexID - skinDeformedBase) * 5 instead of
    // the bind-pose POSITION. skinValid bit 0 is set only after the
    // skinning pass (a null BDA/unknown base must fall back to bind pose,
    // never fault).
    uint64_t skinDeformed = 0;
    uint32_t skinDeformedBase = 0;
    // Bits above bit 0 carry ScenePaletteMode for Main or the number
    // of deformed vertices for the directional shadow shader.
    uint32_t skinValid = 0;
};
static_assert(sizeof(RasterViewData) == 96);
static_assert(sizeof(RasterVsPush) == 48);
static_assert(offsetof(RasterVsPush, skinDeformed) == 32);

// A conservative half-open span of motion history rows. Consecutive actors
// share one copy. Widely separated edits may copy unchanged rows between them.
// A missing or dense journal on a changed revision needs a full refresh.
struct MotionRowRange {
    uint32_t first = UINT32_MAX;
    uint32_t end = 0;

    static MotionRowRange Changed(std::span<const uint32_t> rows, uint32_t count) {
        if (rows.empty() || rows.size() >= count)
            return {0, count};
        const auto bounds = std::minmax_element(rows.begin(), rows.end());
        if (*bounds.second >= count)
            return {0, count};
        return {*bounds.first, *bounds.second + 1};
    }

    void Include(MotionRowRange more) {
        first = std::min(first, more.first);
        end = std::max(end, more.end);
    }

    MotionRowRange ForUpload(uint32_t count, bool initialized) const {
        if (!initialized || first >= end || end > count)
            return {0, count};
        return *this;
    }
};

// Previous-frame instance transform for the batched motion-vector VS.
// Indexed by PERSISTENT instance slot; generation matches the instance
// row's identity.x at snapshot time so a recycled slot never ghosts
// motion. The translation stays DoubleFloat3 (double-precision high/low)
// so moving objects retain the same camera-relative precision as the
// current GPU Scene raster path.
struct alignas(16) GpuScenePrevTransform {
    tour::DoubleFloat3 worldPosition{};
    glm::vec4 basisX{1.0f, 0.0f, 0.0f, 0.0f};
    glm::vec4 basisY{0.0f, 1.0f, 0.0f, 0.0f};
    glm::vec4 basisZ{0.0f, 0.0f, 1.0f, 0.0f};
    uint32_t generation = 0;
    uint32_t pad[3] = {};
};
static_assert(sizeof(GpuScenePrevTransform) == 96);

// Batched motion-vector VS push: the RasterVsPush tail extended with the
// previous-transform buffer, the previous camera-relative view and a
// validity flag. Reuses the identical work/instance/indirect streams as the
// lit raster VS, so the motion pass submits the same visibility set.
struct RasterMotionVsPush {
    uint64_t work = 0;
    uint64_t instances = 0;
    uint64_t view = 0;
    uint32_t instanceSlots = 0;
    uint32_t workSlots = 0;
    uint64_t prevTransforms = 0; // GpuScenePrevTransform[] by slot
    uint64_t prevView = 0;       // RasterViewData (previous origin + relative VP)
    uint32_t prevValid = 0;      // bit 0: persistent transforms, bit 1: static expansion
    // Length of the shared persistent prefix. Never read past the previous
    // allocation or interpret a newly expanded row as an old persistent slot.
    uint32_t prevSlots = 0;
};
static_assert(sizeof(RasterMotionVsPush) == 56);

// Synthetic rows after the persistent prefix can change slot on every
// selection. Their world transforms are immutable for a topology revision.
// Only a matching prefix may use prevSlots as the start of this suffix.
[[nodiscard]] constexpr uint32_t RasterMotionHistoryFlags(bool viewReady,
                                                          bool transformsReady,
                                                          uint32_t prevSlots,
                                                          uint32_t persistent,
                                                          bool stableHierarchy) {
    if (!viewReady)
        return 0u;
    return (prevSlots && persistent && transformsReady ? 1u : 0u) |
           (stableHierarchy && prevSlots == persistent ? 2u : 0u);
}

[[nodiscard]] constexpr uint32_t RasterMotionHistorySlots(uint32_t prevSlots, uint32_t persistent) {
    return std::min(prevSlots, persistent);
}

// CPU reference for the GPU seed shader. A work-slot index is NOT a
// visibility identity; only the persistent instance (slot,generation)
// from the current work row may match the previous survivor snapshot.
[[nodiscard]] inline bool RasterTemporalSeedMember(std::span<const uint32_t> previousGenerations,
                                                   InstanceReference instance) noexcept {
    return instance.generation != 0u && instance.slot < previousGenerations.size() &&
           previousGenerations[instance.slot] == instance.generation;
}

// GPU-created temporal commands preserve ALL per-work-slot identities.
// The seed is prev-visible intersect current-frustum-visible, and the
// remainder is its exact complement. Neither list is built on the CPU.
struct RasterSeedPush {
    uint64_t commands = 0;
    uint64_t work = 0;
    uint64_t previous = 0;
    uint64_t seed = 0;
    uint64_t remainder = 0;
    uint32_t commandCapacity = 0;
    uint32_t instanceSlots = 0;
    uint32_t historySlots = 0;
    uint32_t historyValid = 0;
};
static_assert(sizeof(RasterSeedPush) == 56);

struct RasterHistoryPush {
    uint64_t commands = 0;
    uint64_t work = 0;
    uint64_t history = 0;
    uint32_t commandCapacity = 0;
    uint32_t instanceSlots = 0;
    uint32_t historySlots = 0;
    // 0 = clear this flight's snapshot, 1 = commit survivors. The two legs
    // share ONE mainCS entry point (the DXC single-entry-point rule) and
    // the host binds the same pipeline twice with different pushes.
    uint32_t mode = 0;
};
static_assert(sizeof(RasterHistoryPush) == 40);

// Same-frame GPU-scene Hi-Z gate. The raster work builder first publishes
// frustum-visible commands; an occluder depth pass builds the reversed-Z
// MIN pyramid; this compute pass zeros occluded command instance counts.
// The view BDA is the same camera-relative RasterViewData as the raster VS.
struct RasterHizCullPush {
    uint64_t commands = 0;
    uint64_t remainder = 0;
    uint64_t work = 0;
    uint64_t instances = 0;
    uint64_t meshes = 0;
    uint64_t view = 0;
    uint64_t hiz = 0;
    uint64_t previous = 0;
    uint32_t commandCapacity = 0;
    uint32_t instanceSlots = 0;
    uint32_t meshSlots = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t mips = 0;
    uint32_t historySlots = 0;
    uint32_t historyValid = 0;
    uint32_t reserved = 0;
};
static_assert(sizeof(RasterHizCullPush) == 104);

// Push constants for the independent indirect raster command build kernel.
struct RasterDrawBuildPush {
    uint64_t indexedGeometry = 0;
    uint64_t groups = 0;
    uint64_t indirect = 0;
    uint32_t groupCount = 0;
    uint32_t geometryCount = 0;
};

static_assert(sizeof(IndexedGeometry) == 16 && alignof(IndexedGeometry) == 16);
static_assert(sizeof(RasterGroup) == 16 && alignof(RasterGroup) == 16);
static_assert(sizeof(RasterIndirectCommand) == 20);
static_assert(sizeof(InstanceReference) == 8);
static_assert(sizeof(RasterDrawBuildPush) == 32);
static_assert(sizeof(RasterWorkDrawBuildPush) == 80);
static_assert(offsetof(RasterWorkDrawBuildPush, directionalShadow) == 76);
static_assert(offsetof(RasterIndirectCommand, firstInstance) == 16);
static_assert(std::is_trivially_copyable_v<RasterIndirectCommand>);

// Match the opt-in HLSL debug permutation; never poison indexCount or
// instanceCount. Both must remain zero to keep empty commands harmless.
[[nodiscard]] inline RasterIndirectCommand EmptyRasterIndirectCommand() noexcept {
    RasterIndirectCommand command{};
#if defined(GS_RASTER_DEBUG_EMPTY_COMMAND_SENTINEL) && GS_RASTER_DEBUG_EMPTY_COMMAND_SENTINEL
    command.firstIndex = 0xDEADBEEFu;
    command.vertexOffset = 0x7BADBEEF;
    command.firstInstance = 0xDEADBEEFu;
#endif
    return command;
}

// CPU oracle for the lit and directional shadow builders. A command slot
// belongs to exactly one bin; firstInstance always denotes the ORIGINAL
// work index, not the PSO-sorted command index.
[[nodiscard]] inline RasterIndirectCommand MakeRasterBinnedCommand(
    const IndexedGeometry& geometry,
    uint32_t workIndex,
    uint32_t rasterClass,
    uint32_t bin,
    bool directionalShadow = false) noexcept {
    if (rasterClass >= kRasterPipelineClassCount || geometry.indexCount == 0u)
        return EmptyRasterIndirectCommand();
    if (directionalShadow)
        rasterClass = (rasterClass & kRasterPipelineMasked)
                          ? 1u + (rasterClass & kRasterPipelineDoubleSided)
                          : 0u;
    if (rasterClass != bin)
        return EmptyRasterIndirectCommand();
    return RasterIndirectCommand{
        geometry.indexCount, 1u, geometry.firstIndex, geometry.vertexOffset, workIndex};
}

[[nodiscard]] inline RasterIndirectCommand MakeRasterCommand(const IndexedGeometry& geometry,
                                                             const RasterGroup& group) noexcept {
    return RasterIndirectCommand{geometry.indexCount,
                                 group.instanceCount,
                                 geometry.firstIndex,
                                 geometry.vertexOffset,
                                 group.firstInstance};
}
} // namespace tour::gpu_scene
