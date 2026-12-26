// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// Opt-in GPU Scene visibility parity path. Production draws are unchanged.
// WorldRenderer calls BeginFlight only AFTER that flight's acquire fence.
// Validation uses a per-flight buffer and a blocking diagnostic readback
// when that slot is next reused. Never share ResourceManager's async ticket.

#include <Engine/RHI/resource_manager.h>
#include <Engine/Renderer/gpu_scene_candidates.h>
#include <Engine/Renderer/gpu_scene_hierarchy.h>
#include <Engine/Renderer/gpu_scene_meshlet_compact_abi.h>
#include <Engine/Renderer/gpu_scene_meshlet_prefix.h>
#include <Engine/Renderer/gpu_scene_pso_prefix.h>
#include <Engine/Renderer/gpu_scene_raster.h>
#include <Engine/Renderer/renderview.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <vector>

namespace tour::gpu_scene {

// Existing RenderView's inward planes are ABSOLUTE float32-world planes.
// This adapter rebases the SAME planes to a separate relative-space view,
// without affecting raster, HZB, or the current RenderView layout.
// This cannot restore precision lost in the float32 scene/camera.
[[nodiscard]] inline RelativeFrustum LegacyRelativeFrustum(const smvk::RenderView& view,
                                                           glm::dvec3 origin) {
    RelativeFrustum out{};
    out.originWorld = origin;
    for (int i = 0; i < 6; ++i) {
        const glm::dvec4 p(view.m_viewPlanes[i]);
        const glm::dvec3 n(p);
        if (glm::dot(n, n) < 1e-20) {
            // Reversed-Z infinite far: disabled half-space.
            out.planes[i] = glm::dvec4(0, 0, 0, 1e30);
        } else {
            out.planes[i] = glm::dvec4(n, p.w + glm::dot(n, origin));
        }
    }
    return out;
}

// Extract the main planes from the same translation-free matrix used for
// raster. Do not recover the plane distances from an absolute float VP.
[[nodiscard]] inline RelativeFrustum CameraRelativeFrustum(const glm::mat4& relativeVP,
                                                           glm::dvec3 eye,
                                                           glm::vec2 size,
                                                           float guardPixels) {
    glm::vec4 planes[6];
    smvk::ExtractViewPlanes(relativeVP,
                            planes,
                            size.x > 0 ? 2.f * guardPixels / size.x : 0.f,
                            size.y > 0 ? 2.f * guardPixels / size.y : 0.f);
    RelativeFrustum result{};
    result.originWorld = eye;
    for (size_t i = 0; i < 6; ++i) {
        const glm::vec3 normal(planes[i]);
        result.planes[i] =
            glm::dot(normal, normal) < 1e-20f ? glm::dvec4(0, 0, 0, 1e30) : glm::dvec4(planes[i]);
    }
    return result;
}

// Genuine double VP variant: caller must construct worldToClip in double
// using authoritative double CPU transforms for true large-world culling.
// Extracted half-spaces use Vulkan [0,1] depth, reversed-Z safe.
[[nodiscard]] inline RelativeFrustum DoubleRelativeFrustum(const glm::dmat4& vp,
                                                           glm::dvec3 origin) {
    const auto row = [&](int r) { return glm::dvec4(vp[0][r], vp[1][r], vp[2][r], vp[3][r]); };
    const glm::dvec4 a = row(0), b = row(1), c = row(2), d = row(3);
    const std::array<glm::dvec4, 6> raw{{d + a, d - a, d + b, d - b, c, d - c}};
    RelativeFrustum out{};
    out.originWorld = origin;
    for (size_t i = 0; i < 6; ++i) {
        const glm::dvec4 clipPlane = raw[i];
        bool finite = true;
        for (int axis = 0; axis < 4; ++axis)
            finite &= std::isfinite(clipPlane[axis]);
        const glm::dvec3 n(clipPlane);
        const double len = glm::length(n);
        if (!finite || !std::isfinite(len) || !(len > 1e-16)) {
            // Only a depth plane may be omitted by an infinite-far
            // projection. Reversed-Z swaps which depth plane vanishes.
            // Side-plane degeneracy, NaNs and zero matrices are invalid:
            // never turn a broken VP into an all-pass culling frustum.
            if (finite && i >= 4 && !(len > 1e-16) && clipPlane.w > 0.0) {
                out.planes[i] = glm::dvec4(0, 0, 0, 1e30);
            } else {
                out.planes[i] = glm::dvec4(0.0); // !Valid()
            }
        } else {
            const glm::dvec4 p = clipPlane / len;
            out.planes[i] = glm::dvec4(glm::dvec3(p), p.w + glm::dot(glm::dvec3(p), origin));
        }
    }
    return out;
}

// The future authoritative camera contract: projection and rotation are
// evaluated in double, with no large absolute translation in the matrix.
// The view origin is carried separately as dvec3 and split for the GPU.
// This avoids large-world cancellation in a conventional double VP too.
[[nodiscard]] inline RelativeFrustum AuthoritativeRelativeFrustum(
    const glm::dmat4& projection,
    const glm::dmat4& worldToViewRotation,
    const glm::dvec3& cameraWorld) {
    // Projection * rotation acts on (worldPosition - cameraWorld).
    // Pass a zero origin to the plane extractor because the matrix is
    // ALREADY relative. Only then attach the actual absolute origin.
    RelativeFrustum view = DoubleRelativeFrustum(projection * worldToViewRotation, glm::dvec3(0.0));
    view.originWorld = cameraWorld;
    return view;
}

[[nodiscard]] inline bool PackInstanceCullView(const RelativeFrustum& view,
                                               InstanceCullGpuView& out) {
    if (!view.Valid())
        return false;
    out = {};
    out.origin = tour::SplitDoubleFloat(view.originWorld);
    for (size_t i = 0; i < 6; ++i)
        for (int j = 0; j < 4; ++j) {
            const float v = float(view.planes[i][j]);
            if (!std::isfinite(v))
                return false;
            out.inwardPlanes[i][j] = v;
        }
    return true;
}

// Invalid references fail closed; missing bounds pass visibility with
// bypass=1. This mirrors gpu_scene_instance_cull.cs.hlsl for debug parity.
[[nodiscard]] inline InstanceCullVerdict ReferenceCandidate(const RenderDatabase& db,
                                                            uint32_t memberIndex,
                                                            const RelativeFrustum& view) {
    InstanceCullVerdict result{};
    if (memberIndex >= db.leafMembers.Size())
        return result;
    const auto& member = db.leafMembers.Rows()[memberIndex];
    if (member.identity.y != 1u)
        return result;
    const Handle<Instance> id{member.value.ref.x, member.value.ref.y};
    const Instance* inst = db.instances.Get(id);
    if (!inst)
        return result;
    bool bypass = true;
    if (inst->refs.x < db.meshes.Size()) {
        const auto& mesh = db.meshes.Rows()[inst->refs.x];
        bypass = mesh.identity.y != 1u || mesh.identity.x != inst->refs.y ||
                 (mesh.value.flags & MeshFlagCompleteBounds) == 0;
    }
    const bool visible = bypass || ReferenceInstanceVisible(db, id, view);
    result.value = glm::uvec4(id.slot, id.generation, visible ? 1u : 0u, bypass ? 1u : 0u);
    return result;
}

// GPU Scene stable verdict compaction. Each stage is dispatched in order
// with an explicit compute memory barrier; BDA pointers alone do not
// establish RenderGraph dependencies.
struct CompactCountPush {
    uint64_t verdicts = 0, counts = 0;
    uint32_t candidateCount = 0, groupCount = 0;
};
struct CompactPrefixPush {
    uint64_t counts = 0, offsets = 0;
    uint32_t groupCount = 0, unused = 0;
};
struct CompactScatterPush {
    uint64_t verdicts = 0, offsets = 0, output = 0;
    uint32_t candidateCount = 0, groupCount = 0;
};
static_assert(sizeof(CompactCountPush) == 24);
static_assert(sizeof(CompactPrefixPush) == 24);
static_assert(sizeof(CompactScatterPush) == 32);

// Stable order is essential for future LOD/submesh expansion: atomics
// would return a nondeterministic permutation of visible instances.
[[nodiscard]] inline std::vector<InstanceCullVerdict> CompactVisibleVerdicts(
    std::span<const InstanceCullVerdict> verdicts) {
    std::vector<InstanceCullVerdict> out;
    out.reserve(verdicts.size());
    for (const auto& verdict : verdicts)
        if (verdict.value.x != InvalidIndex && verdict.value.y != 0u && verdict.value.z != 0u)
            out.push_back(verdict);
    return out;
}

// One GPU work record per selected, registered submesh. These records
// are intermediate GPU-scene work, not Vulkan indirect draw commands.
struct alignas(16) SceneSubmeshWork {
    glm::uvec4 identity{InvalidIndex, 0u, InvalidIndex, InvalidIndex};
    glm::uvec4 detail{InvalidIndex, InvalidIndex, InvalidIndex, 0u};
};
static_assert(sizeof(SceneSubmeshWork) == 32);
// GPU work-selector streaming-demand feedback (mirrors gpu_scene_work_select's
// DemandEntry): mesh (GS_INVALID = empty) + (drawnLod << 8) | desiredLod.
struct SceneDemandEntry {
    uint32_t mesh = 0xffffffffu;
    uint32_t lods = 0u;
};
static_assert(sizeof(SceneDemandEntry) == 8);
struct WorkSelectPush {
    uint64_t compact = 0, compactOffsets = 0;
    uint64_t instances = 0, meshes = 0, lods = 0, submeshes = 0;
    uint64_t choices = 0, counts = 0;
    uint64_t demand = 0;     // streaming-demand readback (mesh | drawn/desired LOD)
    glm::vec2 lodEyeLowXY{}; // use alignment space so the dispatch remains 160 bytes
    alignas(16) glm::uvec4 limits{0u};
    glm::uvec2 limits2{0u};
    float minDetailPixels = 0.0f; // Main view diameter, zero disables
    float lodEyeLowZ = 0.f;
    glm::vec4 lodEyeBudget{0.0f};
    glm::vec4 lodProjection{0.0f}; // w = orthographic texels/world, 0 = perspective
    // Optional per-dispatch statistics sink (benchmark): the work-select
    // atomically histograms the selected LOD. statsEnabled==0 skips it.
    uint64_t stats = 0;
    uint32_t statsEnabled = 0;
    float minCasterRadius = 0.0f; // world units, directional shadows only

    void SetLodEye(const DoubleFloat3& eye, float budget) {
        lodEyeBudget = glm::vec4(glm::vec3(eye.high), budget);
        lodEyeLowXY = glm::vec2(eye.low);
        lodEyeLowZ = eye.low.z;
    }
};
struct WorkPrefixPush {
    uint64_t counts = 0, offsets = 0;
    uint32_t candidateCount = 0, reserved = 0;
};
struct WorkScatterPush {
    uint64_t choices = 0, offsets = 0, submeshes = 0, output = 0;
    alignas(16) glm::uvec4 limits{0u};
    uint64_t bases = 0; // fused prefix-add: exclusive group base (local offset + base)
};
static_assert(sizeof(WorkSelectPush) == 160);
static_assert(offsetof(WorkSelectPush, demand) == 64);
static_assert(offsetof(WorkSelectPush, lodEyeLowXY) == 72);
static_assert(offsetof(WorkSelectPush, lodEyeLowZ) == 108);
static_assert(offsetof(WorkSelectPush, limits) == 80);
static_assert(offsetof(WorkSelectPush, minDetailPixels) == 104);
static_assert(offsetof(WorkSelectPush, lodEyeBudget) == 112);
static_assert(offsetof(WorkSelectPush, stats) == 144);
static_assert(offsetof(WorkSelectPush, minCasterRadius) == 156);
static_assert(sizeof(WorkPrefixPush) == 24);
static_assert(sizeof(WorkScatterPush) == 64);
static_assert(offsetof(WorkScatterPush, limits) == 32);
static_assert(offsetof(WorkScatterPush, bases) == 48);

// Three-stage production work scan: 256 candidates per workgroup; group
// offsets are a much smaller bounded scan, never per-instance serial work.
struct ParallelWorkBlockPush {
    uint64_t counts = 0, offsets = 0, sums = 0;
    uint32_t candidateCount = 0, groupCount = 0;
};
struct ParallelWorkGroupPush {
    uint64_t sums = 0, bases = 0, offsets = 0;
    uint32_t groupCount = 0, candidateCount = 0;
};
struct ParallelWorkAddPush {
    uint64_t offsets = 0, sums = 0, bases = 0;
    uint32_t candidateCount = 0, groupCount = 0;
};
static_assert(sizeof(ParallelWorkBlockPush) == 32);
static_assert(sizeof(ParallelWorkGroupPush) == 32);
static_assert(sizeof(ParallelWorkAddPush) == 32);

// GPU work expansion reference with optional projected-error selection.
// The default disabled policy retains the legacy finest-resident tests.
struct GpuLodView {
    glm::vec3 eye{0.0f};
    float pixelBudget = 1.0f;
    float viewportHeight = 1080.0f;
    float fovY = 0.7853982f;
    bool enabled = false;
    float minDetailPixels = 0.0f;
};

[[nodiscard]] inline float GpuLodPixelScale(const Instance& instance,
                                            const GpuLodView& view) noexcept {
    const glm::vec3 bx(instance.basisX), by(instance.basisY), bz(instance.basisZ);
    const float scale = std::max(glm::length(bx), std::max(glm::length(by), glm::length(bz)));
    const glm::vec3 center = glm::vec3(instance.worldPosition.high) - view.eye +
                             glm::vec3(instance.worldPosition.low) + bx * instance.localSphere.x +
                             by * instance.localSphere.y + bz * instance.localSphere.z;
    // The perspective work selector uses the longest basis column for
    // both sphere-surface distance and the local simplification error.
    const float radius = instance.localSphere.w * scale;
    const float distance = std::max(glm::length(center) - radius, 0.0f);
    if (!view.enabled || !(view.pixelBudget >= 0.0f) || !std::isfinite(view.pixelBudget) ||
        !(view.viewportHeight > 0.0f) || !(view.fovY > 0.0f && view.fovY < 3.14159f) ||
        !(distance > 0.0f) || !std::isfinite(distance) || !(scale > 0.0f) || !std::isfinite(scale))
        return -1.0f;
    return scale * view.viewportHeight / (2.0f * std::tan(view.fovY * 0.5f) * distance);
}

[[nodiscard]] inline std::vector<SceneSubmeshWork> ReferenceExpandWork(
    const RenderDatabase& db,
    std::span<const InstanceCullVerdict> compacted,
    const GpuLodView& view = {}) {
    std::vector<SceneSubmeshWork> result;
    for (const auto& verdict : compacted) {
        if (verdict.value.x == InvalidIndex || verdict.value.y == 0u || verdict.value.z == 0u)
            continue;
        const Instance* inst = db.instances.Get({verdict.value.x, verdict.value.y});
        if (!inst)
            continue;
        const Mesh* mesh = db.meshes.Get({inst->refs.x, inst->refs.y});
        if (!mesh || mesh->lodCount == 0u || mesh->lodCount > 16u ||
            mesh->firstLod >= db.lods.Size() || mesh->lodCount > db.lods.Size() - mesh->firstLod)
            continue;

        const float pixelScale = GpuLodPixelScale(*inst, view);
        constexpr uint32_t forceKeep = InstanceFlagSkinned | kInstanceOverrideMask;
        if (view.minDetailPixels > 0.0f && (inst->refs.w & forceKeep) == 0u &&
            inst->localSphere.w > 0.0f && pixelScale > 0.0f &&
            2.0f * inst->localSphere.w * pixelScale < view.minDetailPixels)
            continue;
        bool found = false;
        std::vector<SceneSubmeshWork> selected;
        for (uint32_t level = 0; level < mesh->lodCount; ++level) {
            if ((mesh->residentMask & (1u << level)) == 0u)
                continue;
            const auto& lodRow = db.lods.Rows()[mesh->firstLod + level];
            const Lod& lod = lodRow.value;
            if (lodRow.identity.y != 1u || (lod.flags & LodFlagShadowOnly) != 0u ||
                (lod.flags & (LodFlagResident | LodFlagFilterable)) !=
                    (LodFlagResident | LodFlagFilterable) ||
                lod.submeshCount == 0u || lod.submeshCount > 16u ||
                lod.firstSubmesh >= db.submeshes.Size() ||
                lod.submeshCount > db.submeshes.Size() - lod.firstSubmesh)
                continue;

            std::vector<SceneSubmeshWork> candidate;
            for (uint32_t sub = 0; sub < lod.submeshCount; ++sub) {
                const uint32_t slot = lod.firstSubmesh + sub;
                const auto& subRow = db.submeshes.Rows()[slot];
                if (subRow.identity.y != 1u || subRow.value.geometryId == InvalidIndex)
                    continue;
                SceneSubmeshWork work{};
                work.identity = glm::uvec4(verdict.value.x,
                                           verdict.value.y,
                                           subRow.value.geometryId,
                                           subRow.value.materialId);
                work.detail =
                    glm::uvec4(level,
                               slot,
                               ((inst->refs.w & InstanceFlagDoubleSided) != 0u ? 1u : 0u) |
                                   ((inst->refs.w & InstanceFlagMasked) != 0u ? 2u : 0u) |
                                   ((inst->refs.w & InstanceFlagProjectLit) != 0u ? 4u : 0u),
                               subRow.value.passMask);
                candidate.push_back(work);
            }
            if (candidate.empty())
                continue;
            if (found && (pixelScale < 0.0f || !std::isfinite(pixelScale) ||
                          !std::isfinite(lod.simplifyError) || lod.simplifyError < 0.0f ||
                          lod.simplifyError * pixelScale > view.pixelBudget))
                continue;
            selected = std::move(candidate);
            found = true;
        }
        result.insert(result.end(), selected.begin(), selected.end());
    }
    return result;
}

// VkDispatchIndirectCommand is three consecutive uint32 words.
struct SceneIndirectDispatch {
    uint32_t x = 0u, y = 1u, z = 1u;
};
struct SceneIndirectArgsPush {
    uint64_t offsets = 0, args = 0;
    uint32_t candidateCount = 0, workCapacity = 0;
};
struct SceneIndirectVerifyPush {
    uint64_t offsets = 0, work = 0, verified = 0;
    uint32_t candidateCount = 0, workCapacity = 0;
};
static_assert(sizeof(SceneIndirectDispatch) == 12);
static_assert(sizeof(SceneIndirectArgsPush) == 24);
static_assert(sizeof(SceneIndirectVerifyPush) == 32);

[[nodiscard]] inline SceneIndirectDispatch ReferenceIndirectDispatch(uint32_t workCount,
                                                                     uint32_t capacity) {
    if (workCount > capacity || capacity > 524288u)
        return {0u, 1u, 1u};
    return {(workCount + 63u) / 64u, 1u, 1u};
}

// A shader invocation always writes a verdict header, including rejected
// candidates (slot=InvalidIndex). An all-zero tuple therefore indicates an
// unwritten/incorrectly addressed output, not an ordinary invisible object.
[[nodiscard]] inline bool IsUnwrittenCullVerdict(const InstanceCullVerdict& value) noexcept {
    return value.value.x == 0u && value.value.y == 0u && value.value.z == 0u && value.value.w == 0u;
}

class CandidateValidator {
  public:
    static constexpr uint32_t Flights = smvk::limits::MaxFramesInFlight;
    static constexpr uint32_t MaxShaderRowSlots = 4194304u;

    // MUST run after acquire fence on a slot, BEFORE replacing its buffers.
    void BeginFlight(smvk::ResourceManager& ctx, uint32_t flight) {
        if (flight >= Flights)
            return;
        auto& f = flight_[flight];
        f.prepared = false;
        if (!f.pending)
            return;
        f.pending = false;
        if (f.expected.empty())
            return;
        std::vector<InstanceCullVerdict> readback(f.expected.size());
        if (!ctx.DownloadDataFromBuffer(
                f.verdicts, readback.data(), readback.size() * sizeof(readback[0]))) {
            std::fprintf(stderr, "[GpuSceneValidate] readback failed\n");
            f.expected.clear();
            f.expectedCompact.clear();
            f.expectedWork.clear();
            f.compactPrepared = false;
            f.workPrepared = false;
            f.indirectPrepared = false;
            return;
        }
        // Zero is not a legal verdict from the shader: even invalid
        // candidates initialize slot=InvalidIndex. Distinguish an unwritten
        // output from an ordinary visibility mismatch.
        const size_t zeroVerdicts =
            std::count_if(readback.begin(), readback.end(), [](const InstanceCullVerdict& v) {
                return IsUnwrittenCullVerdict(v);
            });
        if (zeroVerdicts != 0)
            std::fprintf(stderr,
                         "[GpuSceneValidate] unwritten/zero verdicts=%zu/%zu; "
                         "check compute dispatch, BDA, and graph write dependencies\n",
                         zeroVerdicts,
                         readback.size());
        uint64_t wrong = 0;
        for (size_t i = 0; i < readback.size(); ++i) {
            const auto& a = readback[i].value;
            const auto& b = f.expected[i].value;
            if (a.x != b.x || a.y != b.y || a.z != b.z || a.w != b.w) {
                ++wrong;
                if (wrong <= 4)
                    std::fprintf(stderr,
                                 "[GpuSceneValidate] mismatch candidate=%zu gpu=(%u,%u,%u,%u) "
                                 "cpu=(%u,%u,%u,%u)\n",
                                 i,
                                 a.x,
                                 a.y,
                                 a.z,
                                 a.w,
                                 b.x,
                                 b.y,
                                 b.z,
                                 b.w);
            }
        }
        tested_ += readback.size();
        mismatches_ += wrong;
        std::fprintf(stderr,
                     "[GpuSceneValidate] flight=%u compared=%zu mismatches=%llu total=%llu/%llu\n",
                     flight,
                     readback.size(),
                     (unsigned long long)wrong,
                     (unsigned long long)mismatches_,
                     (unsigned long long)tested_);
        if (f.compactPrepared) {
            f.compactPrepared = false;
            const uint32_t expectedCount = static_cast<uint32_t>(f.expectedCompact.size());
            uint32_t gpuCount = UINT32_MAX;
            if (!ctx.DownloadDataFromBuffer(f.offsets,
                                            &gpuCount,
                                            sizeof(gpuCount),
                                            size_t(f.groupCount) * sizeof(uint32_t))) {
                ++compactMismatches_;
                std::fprintf(stderr, "[GpuSceneCompact] count readback failed\n");
            } else if (gpuCount != expectedCount) {
                ++compactMismatches_;
                std::fprintf(stderr,
                             "[GpuSceneCompact] visible count gpu=%u cpu=%u\n",
                             gpuCount,
                             expectedCount);
            } else if (gpuCount != 0u) {
                std::vector<InstanceCullVerdict> compact(gpuCount);
                if (!ctx.DownloadDataFromBuffer(
                        f.compact, compact.data(), compact.size() * sizeof(compact[0]))) {
                    ++compactMismatches_;
                    std::fprintf(stderr, "[GpuSceneCompact] data readback failed\n");
                } else {
                    for (size_t i = 0; i < compact.size(); ++i) {
                        const auto& a = compact[i].value;
                        const auto& b = f.expectedCompact[i].value;
                        if (a.x != b.x || a.y != b.y || a.z != b.z || a.w != b.w) {
                            ++compactMismatches_;
                            if (compactMismatches_ <= 4)
                                std::fprintf(stderr, "[GpuSceneCompact] mismatch at %zu\n", i);
                        }
                    }
                }
            }
            std::fprintf(stderr,
                         "[GpuSceneCompact] expected=%u errors=%llu\n",
                         expectedCount,
                         (unsigned long long)compactMismatches_);
            if (f.workPrepared) {
                f.workPrepared = false;
                const uint32_t expectedWork = static_cast<uint32_t>(f.expectedWork.size());
                uint32_t gpuWork = UINT32_MAX;
                if (!ctx.DownloadDataFromBuffer(f.workOffsets,
                                                &gpuWork,
                                                sizeof(gpuWork),
                                                size_t(f.workCandidates) * sizeof(uint32_t))) {
                    ++workMismatches_;
                    std::fprintf(stderr, "[GpuSceneWork] count readback failed\n");
                } else if (gpuWork != expectedWork) {
                    ++workMismatches_;
                    std::fprintf(
                        stderr, "[GpuSceneWork] count gpu=%u cpu=%u\n", gpuWork, expectedWork);
                } else if (gpuWork != 0u) {
                    std::vector<SceneSubmeshWork> downloaded(gpuWork);
                    if (!ctx.DownloadDataFromBuffer(f.workOutput,
                                                    downloaded.data(),
                                                    downloaded.size() * sizeof(SceneSubmeshWork))) {
                        ++workMismatches_;
                        std::fprintf(stderr, "[GpuSceneWork] records readback failed\n");
                    } else {
                        for (size_t i = 0; i < downloaded.size(); ++i) {
                            const auto& a = downloaded[i];
                            const auto& b = f.expectedWork[i];
                            if (!glm::all(glm::equal(a.identity, b.identity)) ||
                                !glm::all(glm::equal(a.detail, b.detail))) {
                                ++workMismatches_;
                                if (workMismatches_ <= 4)
                                    std::fprintf(stderr, "[GpuSceneWork] mismatch at %zu\n", i);
                            }
                        }
                    }
                }
                std::fprintf(stderr,
                             "[GpuSceneWork] expected=%u mismatches=%llu\n",
                             expectedWork,
                             (unsigned long long)workMismatches_);
            }
            if (f.indirectPrepared) {
                f.indirectPrepared = false;
                SceneIndirectDispatch gpuArgs{};
                if (!ctx.DownloadDataFromBuffer(f.indirectArgs, &gpuArgs, sizeof(gpuArgs))) {
                    ++indirectMismatches_;
                    std::fprintf(stderr, "[GpuSceneIndirect] args readback failed\n");
                } else {
                    const auto expected = ReferenceIndirectDispatch(uint32_t(f.expectedWork.size()),
                                                                    f.indirectCapacity);
                    if (gpuArgs.x != expected.x || gpuArgs.y != expected.y ||
                        gpuArgs.z != expected.z) {
                        ++indirectMismatches_;
                        std::fprintf(stderr,
                                     "[GpuSceneIndirect] groups gpu=(%u,%u,%u) cpu=(%u,%u,%u)\n",
                                     gpuArgs.x,
                                     gpuArgs.y,
                                     gpuArgs.z,
                                     expected.x,
                                     expected.y,
                                     expected.z);
                    }
                    if (gpuArgs.x == expected.x && gpuArgs.x > 0u) {
                        std::vector<SceneSubmeshWork> verify(f.expectedWork.size());
                        if (!ctx.DownloadDataFromBuffer(f.indirectVerified,
                                                        verify.data(),
                                                        verify.size() * sizeof(SceneSubmeshWork))) {
                            ++indirectMismatches_;
                        } else {
                            for (size_t i = 0; i < verify.size(); ++i) {
                                if (!glm::all(glm::equal(verify[i].identity,
                                                         f.expectedWork[i].identity)) ||
                                    !glm::all(
                                        glm::equal(verify[i].detail, f.expectedWork[i].detail))) {
                                    ++indirectMismatches_;
                                    if (indirectMismatches_ <= 4)
                                        std::fprintf(
                                            stderr, "[GpuSceneIndirect] record mismatch %zu\n", i);
                                }
                            }
                        }
                    }
                }
                std::fprintf(stderr,
                             "[GpuSceneIndirect] expected=%zu errors=%llu\n",
                             f.expectedWork.size(),
                             (unsigned long long)indirectMismatches_);
            }
            f.expectedWork.clear();
            f.expectedCompact.clear();
        }
        f.expected.clear();
    }

    template <typename Selection>
    [[nodiscard]] bool Prepare(smvk::ResourceManager& ctx,
                               uint32_t flight,
                               const RenderDatabase& db,
                               const Addresses& addresses,
                               const Selection& selected,
                               const RelativeFrustum& view,
                               InstanceCullGpuPush& push,
                               bool validate = true,
                               const HierarchyReceiverHull& receivers = {}) {
        if (flight >= Flights || !selected.Valid() || selected.candidateCount == 0 ||
            selected.candidateCount > MaxPassedInstanceCandidates ||
            selected.ranges.size() > MaxPassedLeafRanges || db.leaves.Size() > MaxShaderRowSlots ||
            db.leafMembers.Size() > MaxShaderRowSlots || db.instances.Size() > MaxShaderRowSlots ||
            db.meshes.Size() > MaxShaderRowSlots || !addresses.leaves || !addresses.leafMembers ||
            !addresses.instances || !addresses.meshes)
            return false;
        auto& f = flight_[flight];
        if (f.pending)
            return false;
        f.prepared = false;
        f.validate = validate;
        f.candidateCount = selected.candidateCount;
        HierarchyCullGpuView viewData{};
        if (!PackInstanceCullView(view, viewData.frustum))
            return false;
        // The validation oracle and main view only use the six frustum planes.
        if (!validate)
            viewData.receivers = receivers;
        const size_t bytes = selected.ranges.size() * sizeof(PassedInstanceRange);
        const size_t outBytes = size_t(selected.candidateCount) * sizeof(InstanceCullVerdict);
        // Fused compact-count: the cull workgroup publishes per-group counts,
        // so the count buffer is created here (before the cull dispatch) rather
        // than in PrepareCompaction.
        const uint32_t groups = (selected.candidateCount + 63u) / 64u;
        if (!Ensure(ctx, f.ranges, f.rangesSize, bytes, "scene candidate ranges") ||
            !Ensure(ctx, f.verdicts, f.verdictSize, outBytes, "scene candidate verdicts") ||
            !Ensure(ctx,
                    f.counts,
                    f.countsSize,
                    size_t(groups) * sizeof(uint32_t),
                    "scene compact counts"))
            return false;
        if (f.view.empty()) {
            f.view =
                ctx.CreateBuffer(sizeof(viewData), smvk::BufferType_Storage, "scene cull view");
            if (f.view.empty())
                return false;
        }
        push = {};
        push.ranges = ctx.GetBufferDeviceAddress(f.ranges);
        push.verdicts = ctx.GetBufferDeviceAddress(f.verdicts);
        push.view = ctx.GetBufferDeviceAddress(f.view);
        push.leaves = addresses.leaves;
        push.members = addresses.leafMembers;
        push.instances = addresses.instances;
        push.meshes = addresses.meshes;
        if (!push.ranges || !push.verdicts || !push.view)
            return false;
        push.counts = glm::uvec4(uint32_t(selected.ranges.size()),
                                 selected.candidateCount,
                                 db.leafMembers.Size(),
                                 db.instances.Size());
        push.counts2 = glm::uvec4(db.leaves.Size(), db.meshes.Size(), 1, 0);
        push.groupCounts = ctx.GetBufferDeviceAddress(f.counts);

        // Production GPU raster must never build a CPU per-candidate oracle.
        // The opt-in validation path retains reference comparison/readback.
        std::vector<InstanceCullVerdict> expected;
        if (validate) {
            expected.reserve(selected.candidateCount);
            for (const auto& range : selected.ranges) {
                const Leaf* leaf = db.leaves.Get({range.leaf.x, range.leaf.y});
                if (!leaf || leaf->range.x != range.members.x || leaf->range.y != range.members.y)
                    return false;
                for (uint32_t i = 0; i < range.members.y; ++i)
                    expected.push_back(ReferenceCandidate(db, range.members.x + i, view));
            }
            if (expected.size() != selected.candidateCount)
                return false;
        }
        ctx.UploadDataToBuffer(f.ranges,
                               selected.ranges.data(),
                               bytes,
                               smvk::PipelineStageBit_Compute,
                               smvk::AccessFlags::ShaderRead);
        ctx.UploadDataToBuffer(f.view,
                               &viewData,
                               sizeof(viewData),
                               smvk::PipelineStageBit_Compute,
                               smvk::AccessFlags::ShaderRead);
        f.expected = std::move(expected);
        f.prepared = true;
        return true;
    }

    // Fused-path entry (#372): the CPU coarse selector is bypassed and the
    // per-instance fused verdict stream (gpu_scene_fused_cull -> expand) is
    // the source. This sizes the flight's verdict buffer to the DENSE instance
    // count so the existing compaction/work/raster prep consumes it unchanged.
    // The caller dispatches fused-expand to fill the verdict buffer before the
    // compact stage, then calls PrepareCompaction/PrepareWorkExpansion/etc.
    // exactly as the CPU path does. No validation readback (the fused chain is
    // validated separately); the CPU path stays the fallback.
    [[nodiscard]] bool PrepareFusedVerdicts(smvk::ResourceManager& ctx,
                                            uint32_t flight,
                                            uint32_t instanceCount) {
        if (flight >= Flights || instanceCount == 0u || instanceCount > MaxPassedInstanceCandidates)
            return false;
        auto& f = flight_[flight];
        if (f.pending)
            return false;
        f.prepared = false;
        f.validate = false;
        f.candidateCount = instanceCount;
        const size_t outBytes = size_t(instanceCount) * sizeof(InstanceCullVerdict);
        if (!Ensure(ctx, f.verdicts, f.verdictSize, outBytes, "scene candidate verdicts"))
            return false;
        f.prepared = true;
        return true;
    }

    // Allocate scratch and produce BDA push blocks for the three-pass
    // compaction. No resources survive a flight reuse without its fence.
    [[nodiscard]] bool PrepareCompaction(smvk::ResourceManager& ctx,
                                         uint32_t flight,
                                         uint32_t candidateCount,
                                         CompactCountPush& count,
                                         CompactPrefixPush& prefix,
                                         CompactScatterPush& scatter) {
        if (flight >= Flights || candidateCount == 0u ||
            candidateCount > MaxPassedInstanceCandidates)
            return false;
        auto& f = flight_[flight];
        if (!f.prepared || f.candidateCount != candidateCount)
            return false;
        const uint32_t groups = (candidateCount + 63u) / 64u;
        if (!Ensure(ctx,
                    f.counts,
                    f.countsSize,
                    size_t(groups) * sizeof(uint32_t),
                    "scene compact counts") ||
            !Ensure(ctx,
                    f.offsets,
                    f.offsetsSize,
                    size_t(groups + 1u) * sizeof(uint32_t),
                    "scene compact offsets") ||
            !Ensure(ctx,
                    f.compact,
                    f.compactSize,
                    size_t(candidateCount) * sizeof(InstanceCullVerdict),
                    "scene compact output"))
            return false;
        const uint64_t verdicts = ctx.GetBufferDeviceAddress(f.verdicts);
        const uint64_t counts = ctx.GetBufferDeviceAddress(f.counts);
        const uint64_t offsets = ctx.GetBufferDeviceAddress(f.offsets);
        const uint64_t output = ctx.GetBufferDeviceAddress(f.compact);
        if (!verdicts || !counts || !offsets || !output)
            return false;
        count = {verdicts, counts, candidateCount, groups};
        prefix = {counts, offsets, groups, 0u};
        scatter = {verdicts, offsets, output, candidateCount, groups};
        f.groupCount = groups;
        if (f.validate)
            f.expectedCompact = CompactVisibleVerdicts(f.expected);
        else
            f.expectedCompact.clear();
        f.compactPrepared = true;
        return true;
    }

    // The three work-generation stages consume the compacted output of
    // the same flight. Their input count remains entirely GPU-resident.
    [[nodiscard]] bool PrepareWorkExpansion(smvk::ResourceManager& ctx,
                                            uint32_t flight,
                                            const RenderDatabase& db,
                                            const Addresses& addresses,
                                            uint32_t candidateCount,
                                            WorkSelectPush& select,
                                            WorkPrefixPush& prefix,
                                            WorkScatterPush& scatter,
                                            uint64_t instancesOverride = 0,
                                            uint32_t instanceCountOverride = 0,
                                            const GpuLodView* mainView = nullptr) {
        // Validation reserves 16 submesh work records per candidate for
        // arbitrary reference fixtures. Production supports the current
        // one-submesh-per-LOD database and reserves one work per candidate.
        // Admission checks must reject multi-submesh production scenes.
        // The instance-source override (hierarchical instancing) swaps the
        // transient expanded instance buffer in place of the persistent flat
        // table; the override BDA/count are validated alongside the base.
        const uint32_t instanceSlots =
            instanceCountOverride ? instanceCountOverride : db.instances.Size();
        const uint64_t instanceBda = instancesOverride ? instancesOverride : addresses.instances;
        if (flight >= Flights || candidateCount == 0u ||
            candidateCount > (flight_[flight].validate ? 32768u : 1048576u) ||
            instanceSlots > MaxShaderRowSlots || db.meshes.Size() > MaxShaderRowSlots ||
            db.lods.Size() > MaxShaderRowSlots || db.submeshes.Size() > MaxShaderRowSlots ||
            !instanceBda || !addresses.meshes || !addresses.lods || !addresses.submeshes)
            return false;
        auto& f = flight_[flight];
        if (!f.compactPrepared || f.candidateCount != candidateCount)
            return false;
        const size_t maxWork = size_t(candidateCount) * (f.validate ? 16u : 1u);
        if (!Ensure(ctx,
                    f.workChoices,
                    f.workChoicesSize,
                    size_t(candidateCount) * 32u,
                    "scene work choices") ||
            !Ensure(ctx,
                    f.workCounts,
                    f.workCountsSize,
                    size_t(candidateCount) * sizeof(uint32_t),
                    "scene work counts") ||
            !Ensure(ctx,
                    f.workOffsets,
                    f.workOffsetsSize,
                    size_t(candidateCount + 1u) * sizeof(uint32_t),
                    "scene work offsets") ||
            !Ensure(ctx,
                    f.workOutput,
                    f.workOutputSize,
                    maxWork * sizeof(SceneSubmeshWork),
                    "scene submesh work") ||
            !Ensure(ctx,
                    f.workDemand,
                    f.workDemandSize,
                    size_t(candidateCount) * sizeof(SceneDemandEntry),
                    "scene work demand"))
            return false;
        const uint64_t compact = ctx.GetBufferDeviceAddress(f.compact);
        const uint64_t compactOffsets = ctx.GetBufferDeviceAddress(f.offsets);
        const uint64_t choices = ctx.GetBufferDeviceAddress(f.workChoices);
        const uint64_t counts = ctx.GetBufferDeviceAddress(f.workCounts);
        const uint64_t offsets = ctx.GetBufferDeviceAddress(f.workOffsets);
        const uint64_t output = ctx.GetBufferDeviceAddress(f.workOutput);
        const uint64_t demand = ctx.GetBufferDeviceAddress(f.workDemand);
        if (!compact || !compactOffsets || !choices || !counts || !offsets || !output || !demand)
            return false;

        if (f.validate) {
            f.expectedWork =
                ReferenceExpandWork(db, f.expectedCompact, mainView ? *mainView : GpuLodView{});
            if (f.expectedWork.size() > maxWork) {
                f.expectedWork.clear();
                return false;
            }
        } else {
            f.expectedWork.clear();
        }
        select = {};
        if (mainView) {
            select.minDetailPixels = mainView->minDetailPixels;
            select.lodEyeBudget = glm::vec4(mainView->eye, mainView->pixelBudget);
            select.lodProjection = glm::vec4(
                mainView->viewportHeight, mainView->fovY, mainView->enabled ? 1.0f : 0.0f, 0.0f);
        }
        select.compact = compact;
        select.compactOffsets = compactOffsets;
        select.instances = instanceBda;
        select.meshes = addresses.meshes;
        select.lods = addresses.lods;
        select.submeshes = addresses.submeshes;
        select.choices = choices;
        select.counts = counts;
        select.demand = demand;
        select.limits = glm::uvec4(candidateCount, f.groupCount, instanceSlots, db.meshes.Size());
        select.limits2 = glm::uvec2(db.lods.Size(), db.submeshes.Size());
        prefix = {counts, offsets, candidateCount, 0u};
        scatter = {};
        scatter.choices = choices;
        scatter.offsets = offsets;
        scatter.submeshes = addresses.submeshes;
        scatter.output = output;
        scatter.limits = glm::uvec4(candidateCount,
                                    db.submeshes.Size(),
                                    uint32_t(maxWork),
                                    GpuSceneFusedWorkAdd() ? 1u : 0u);
        f.workCandidates = candidateCount;
        f.workPrepared = true;
        return true;
    }

    [[nodiscard]] bool PrepareParallelWorkPrefix(smvk::ResourceManager& ctx,
                                                 uint32_t flight,
                                                 ParallelWorkBlockPush& block,
                                                 ParallelWorkGroupPush& groups,
                                                 ParallelWorkAddPush& add,
                                                 WorkScatterPush& scatter) {
        if (flight >= Flights)
            return false;
        auto& f = flight_[flight];
        if (!f.workPrepared || f.workCandidates == 0 || f.workCandidates > 1048576u)
            return false;
        const uint32_t blockCount = (f.workCandidates + 255u) / 256u;
        if (blockCount == 0 || blockCount > 4096u ||
            !Ensure(ctx,
                    f.workBlockSums,
                    f.workBlockSumsSize,
                    size_t(blockCount) * sizeof(uint32_t),
                    "scene work block sums") ||
            !Ensure(ctx,
                    f.workBlockBases,
                    f.workBlockBasesSize,
                    size_t(blockCount) * sizeof(uint32_t),
                    "scene work block bases"))
            return false;
        const uint64_t counts = ctx.GetBufferDeviceAddress(f.workCounts);
        const uint64_t offsets = ctx.GetBufferDeviceAddress(f.workOffsets);
        const uint64_t sums = ctx.GetBufferDeviceAddress(f.workBlockSums);
        const uint64_t bases = ctx.GetBufferDeviceAddress(f.workBlockBases);
        if (!counts || !offsets || !sums || !bases)
            return false;
        block = {counts, offsets, sums, f.workCandidates, blockCount};
        // The groups scan publishes the terminal total only in the fused path;
        // the non-fused prefix-add kernel writes it (0xFFFFFFFF skips it).
        groups = {sums,
                  bases,
                  offsets,
                  blockCount,
                  GpuSceneFusedWorkAdd() ? f.workCandidates : 0xFFFFFFFFu};
        add = {offsets, sums, bases, f.workCandidates, blockCount};
        scatter.bases = bases;
        return true;
    }

    // Prepare two fully GPU-driven passes: arg generation (one thread)
    // and an indirect compute consumer of the expanded work records.
    // The ResourceManager creates Storage buffers with INDIRECT usage too
    // (the same convention used by GfxFilter's indirect buffers).
    [[nodiscard]] bool PrepareIndirect(smvk::ResourceManager& ctx,
                                       uint32_t flight,
                                       uint32_t candidateCount,
                                       SceneIndirectArgsPush& args,
                                       SceneIndirectVerifyPush& verify,
                                       smvk::BufferHandle& indirect) {
        if (flight >= Flights || candidateCount == 0u || candidateCount > 32768u)
            return false;
        auto& f = flight_[flight];
        if (!f.workPrepared || f.workCandidates != candidateCount)
            return false;
        const size_t maxWork = size_t(candidateCount) * 16u;
        if (f.indirectArgs.empty()) {
            f.indirectArgs = ctx.CreateBuffer(sizeof(SceneIndirectDispatch),
                                              smvk::BufferType_Storage,
                                              "scene indirect compute arguments");
            if (f.indirectArgs.empty())
                return false;
        }
        if (!Ensure(ctx,
                    f.indirectVerified,
                    f.indirectVerifiedSize,
                    maxWork * sizeof(SceneSubmeshWork),
                    "scene indirect verification"))
            return false;
        const uint64_t offsets = ctx.GetBufferDeviceAddress(f.workOffsets);
        const uint64_t work = ctx.GetBufferDeviceAddress(f.workOutput);
        const uint64_t argAddress = ctx.GetBufferDeviceAddress(f.indirectArgs);
        const uint64_t checked = ctx.GetBufferDeviceAddress(f.indirectVerified);
        if (!offsets || !work || !argAddress || !checked)
            return false;
        args = {offsets, argAddress, candidateCount, uint32_t(maxWork)};
        verify = {offsets, work, checked, candidateCount, uint32_t(maxWork)};
        indirect = f.indirectArgs;
        f.indirectCapacity = uint32_t(maxWork);
        f.indirectPrepared = true;
        return true;
    }

    // Flight-safe raster indirect command output. Unlike the diagnostic
    // VkDispatchIndirectCommand, these are actual 20-byte Vulkan indexed
    // draw records derived entirely from GPU work + indexed geometry.
    // The caller still owns the shader dispatch and the compute->draw barrier.
    [[nodiscard]] bool PrepareRasterCommands(smvk::ResourceManager& ctx,
                                             uint32_t flight,
                                             uint64_t geometryAddress,
                                             uint32_t geometryCount,
                                             uint64_t aliasAddress,
                                             uint32_t aliasCount,
                                             RasterWorkDrawBuildPush& push,
                                             smvk::BufferHandle& commands,
                                             bool directionalShadow = false) {
        if (flight >= Flights || !geometryAddress || geometryCount == 0 ||
            geometryCount > kMaxRasterDrawGroups || !aliasAddress || aliasCount == 0 ||
            aliasCount > kMaxRasterDrawGroups)
            return false;
        auto& f = flight_[flight];
        if (!f.workPrepared || f.workCandidates == 0 ||
            f.workCandidates > (f.validate ? 32768u : 1048576u))
            return false;
        const uint64_t workCapacity = uint64_t(f.workCandidates) * (f.validate ? 16u : 1u);
        // Keep the original work slot as firstInstance in both layouts.
        const uint32_t bins =
            directionalShadow ? kShadowPipelineClassCount : kRasterPipelineClassCount;
        const uint64_t maxCommands = uint64_t(bins) * workCapacity;
        if (workCapacity > 1048576u || maxCommands > UINT32_MAX)
            return false;
        if (!Ensure(ctx,
                    f.rasterCommands,
                    f.rasterSize,
                    // A count word per shadow class in the indexCount field
                    // of three trailing rows, outside all drawable ranges.
                    size_t(maxCommands + (directionalShadow ? bins : 0u)) *
                        sizeof(RasterIndirectCommand),
                    "GPU scene raster indirect commands"))
            return false;
        const uint64_t work = ctx.GetBufferDeviceAddress(f.workOutput);
        const uint64_t offsets = ctx.GetBufferDeviceAddress(f.workOffsets);
        const uint64_t output = ctx.GetBufferDeviceAddress(f.rasterCommands);
        if (!work || !offsets || !output)
            return false;
        push = {work,
                offsets,
                geometryAddress,
                output,
                f.workCandidates,
                geometryCount,
                uint32_t(maxCommands),
                uint32_t(workCapacity),
                aliasAddress,
                aliasCount,
                0u};
        push.directionalShadow = directionalShadow ? 1u : 0u;
        commands = f.rasterCommands;
        return true;
    }

    [[nodiscard]] uint64_t RasterWorkAddress(const smvk::ResourceManager& ctx,
                                             uint32_t flight) const {
        return flight < Flights && !flight_[flight].workOutput.empty()
                   ? ctx.GetBufferDeviceAddress(flight_[flight].workOutput)
                   : 0;
    }

    // ---- Compact-meshlet publication (dense candidates -> #301 PSO
    // compaction -> indirect-count command bins). The candidate stream is
    // one record per ACTUAL work/cluster pair (plus one whole-submesh
    // fallback for oversized/unknown registrations) — never a fixed
    // PSO x lane reservation. firstInstance stays the ORIGINAL work slot,
    // so the unmodified gpu_scene_raster VS (work[SV_InstanceID]) and the
    // temporal identity contract both hold.
    struct MeshletCompactPlan {
        // Stage pushes, in dispatch order.
        MeshletCandidateCountPush count{};
        ParallelWorkBlockPush scanBlock{};
        ParallelWorkGroupPush scanGroups{};
        ParallelWorkAddPush scanAdd{};
        MeshletCandidateScatterPush scatter{};
        MeshletPsoCountPush psoCount{};
        PsoPrefixScanPush psoScan{}; // the unchanged #301 kernel
        MeshletPsoScatterPush psoScatter{};
        // Consumer state.
        smvk::BufferHandle commands{};    // 20B VkDrawIndexedIndirectCommand rows
        smvk::BufferHandle classCounts{}; // 4 exact GPU counts + 4 overflow words
        smvk::BufferHandle clusterIds{};  // one uint32 cluster id per command row
        uint32_t candidateCapacity = 0;   // CPU-proved dense candidate bound
        uint32_t commandCapacity = 0;     // reserved commands (sum of bins)
        uint32_t workCapacity = 0;        // work-row scan extent
        uint32_t psoBlocks = 0;           // ceil(candidateCapacity / 256)
        uint32_t scanBlocks = 0;          // ceil(workCapacity / 256)
        uint32_t binOffsets[4] = {};
        uint32_t binCapacities[4] = {};
    };

    // worstMeshlets = max over the flight's registered meshes of
    // min(clusterCount, 1024) — computed CPU-side from the gfx mesh table.
    // A workCapacity*worstMeshlets bound above kMeshletCandidateLimit
    // declines (the caller falls back to the four-bin whole-submesh path):
    // the dense stream is capacity-gated by design, and the conservative
    // bound makes a GPU overflow IMPOSSIBLE by construction (the overflow
    // words are diagnostics, never a partial-render gate).
    [[nodiscard]] bool PrepareMeshletCompact(smvk::ResourceManager& ctx,
                                             uint32_t flight,
                                             uint32_t worstMeshlets,
                                             uint64_t meshesAddress,
                                             uint32_t meshCount,
                                             uint64_t clustersAddress,
                                             uint32_t clusterCount,
                                             uint32_t clusterIndexBase,
                                             uint64_t geometryAddress,
                                             uint32_t geometryCount,
                                             uint64_t aliasAddress,
                                             uint32_t aliasCount,
                                             uint64_t instancesAddress,
                                             uint32_t instanceCount,
                                             uint64_t viewAddress,
                                             const MeshletScatterParams& scatterParams,
                                             MeshletCompactPlan& plan) {
        if (flight >= Flights || worstMeshlets == 0 || !meshesAddress || !clustersAddress ||
            !geometryAddress || !aliasAddress || !instancesAddress || !viewAddress ||
            clusterIndexBase == 0xffffffffu)
            return false;
        auto& f = flight_[flight];
        // The validate fixtures reserve 16 work rows per candidate and are
        // not meshlet-mapped; the dense stream is a production path.
        if (f.validate || !f.workPrepared || f.workCandidates == 0 ||
            f.workCandidates > kMeshletCandidateLimit)
            return false;
        // The scan extent is the work buffer's row capacity: every row
        // (live or the zero padding beyond the GPU live count) gets a
        // definitive count write, so meshletOffsets[workCapacity] is the
        // exact GPU candidate total.
        const uint32_t extent = f.workCandidates;
        const uint64_t bound = uint64_t(extent) * uint64_t(worstMeshlets);
        if (bound == 0 || bound > kMeshletCandidateLimit)
            return false;
        const uint32_t candidateCapacity = uint32_t(bound);
        // Four disjoint per-class command bins, each sized to the worst
        // case (all candidates in one class). The indirect-count consumer
        // reads only up to the exact GPU count, never the reservation.
        uint32_t binOffsets[4] = {};
        uint32_t binCapacities[4] = {};
        for (uint32_t c = 0; c < 4; ++c) {
            binOffsets[c] = c * candidateCapacity;
            binCapacities[c] = candidateCapacity;
        }
        const uint32_t commandCapacity = 4u * candidateCapacity;
        const uint32_t scanBlocks = (extent + 255u) / 256u;
        const uint32_t psoBlocks = (candidateCapacity + 255u) / 256u;
        if (scanBlocks == 0 || scanBlocks > 4096u || psoBlocks == 0 || psoBlocks > 4096u)
            return false;
        if (!Ensure(ctx,
                    f.meshletCounts,
                    f.meshletCountsSize,
                    size_t(extent) * sizeof(uint32_t),
                    "scene meshlet counts") ||
            !Ensure(ctx,
                    f.meshletOffsets,
                    f.meshletOffsetsSize,
                    size_t(extent + 1u) * sizeof(uint32_t),
                    "scene meshlet offsets") ||
            !Ensure(ctx,
                    f.meshletBlockSums,
                    f.meshletBlockSumsSize,
                    size_t(scanBlocks) * sizeof(uint32_t),
                    "scene meshlet block sums") ||
            !Ensure(ctx,
                    f.meshletBlockBases,
                    f.meshletBlockBasesSize,
                    size_t(scanBlocks) * sizeof(uint32_t),
                    "scene meshlet block bases") ||
            !Ensure(ctx,
                    f.meshletCandidates,
                    f.meshletCandidatesSize,
                    size_t(candidateCapacity) * sizeof(CompactMeshletCandidate),
                    "scene meshlet candidates") ||
            !Ensure(ctx,
                    f.meshletPsoBlocks,
                    f.meshletPsoBlocksSize,
                    size_t(psoBlocks) * 4u * sizeof(uint32_t),
                    "scene meshlet PSO blocks") ||
            !Ensure(ctx,
                    f.meshletPsoBases,
                    f.meshletPsoBasesSize,
                    size_t(psoBlocks) * 4u * sizeof(uint32_t),
                    "scene meshlet PSO bases") ||
            !Ensure(ctx,
                    f.meshletClassCounts,
                    f.meshletClassCountsSize,
                    8u * sizeof(uint32_t),
                    "scene meshlet PSO class counts") ||
            !Ensure(ctx,
                    f.meshletCommands,
                    f.meshletCommandsSize,
                    size_t(commandCapacity) * sizeof(RasterIndirectCommand),
                    "scene meshlet compact commands") ||
            !Ensure(ctx,
                    f.meshletClusterIds,
                    f.meshletClusterIdsSize,
                    size_t(commandCapacity) * sizeof(uint32_t),
                    "scene meshlet compact cluster ids"))
            return false;
        const uint64_t work = ctx.GetBufferDeviceAddress(f.workOutput);
        const uint64_t sceneOffsets = ctx.GetBufferDeviceAddress(f.workOffsets);
        const uint64_t counts = ctx.GetBufferDeviceAddress(f.meshletCounts);
        const uint64_t offsets = ctx.GetBufferDeviceAddress(f.meshletOffsets);
        const uint64_t sums = ctx.GetBufferDeviceAddress(f.meshletBlockSums);
        const uint64_t bases = ctx.GetBufferDeviceAddress(f.meshletBlockBases);
        const uint64_t candidates = ctx.GetBufferDeviceAddress(f.meshletCandidates);
        const uint64_t psoBlocksBda = ctx.GetBufferDeviceAddress(f.meshletPsoBlocks);
        const uint64_t psoBasesBda = ctx.GetBufferDeviceAddress(f.meshletPsoBases);
        const uint64_t classCounts = ctx.GetBufferDeviceAddress(f.meshletClassCounts);
        const uint64_t commands = ctx.GetBufferDeviceAddress(f.meshletCommands);
        const uint64_t clusterIds = ctx.GetBufferDeviceAddress(f.meshletClusterIds);
        if (!work || !sceneOffsets || !counts || !offsets || !sums || !bases || !candidates ||
            !psoBlocksBda || !psoBasesBda || !classCounts || !commands || !clusterIds)
            return false;
        // Temporal/HZB scatter params (uploaded per flight; the BDA rides the
        // scatter push). Allocated lazily and re-uploaded when the caller's
        // params change (the temporal phase is a push field, not part of the
        // params buffer, so a single upload serves all three phases).
        if (f.meshletScatterParams.empty() ||
            f.meshletScatterParamsSize < sizeof(MeshletScatterParams)) {
            auto next = ctx.CreateBuffer(sizeof(MeshletScatterParams),
                                         smvk::BufferType_Storage,
                                         "GPU scene meshlet scatter params");
            if (next.empty())
                return false;
            f.meshletScatterParams = std::move(next);
            f.meshletScatterParamsSize = sizeof(MeshletScatterParams);
        }
        const uint64_t paramsBda = ctx.GetBufferDeviceAddress(f.meshletScatterParams);
        if (paramsBda == 0u)
            return false;
        ctx.UploadDataToBuffer(f.meshletScatterParams,
                               &scatterParams,
                               sizeof(scatterParams),
                               smvk::PipelineStage(smvk::PipelineStageBit_Compute),
                               smvk::AccessFlags::ShaderRead);
        f.meshletCandidateCapacity = candidateCapacity;
        f.meshletCommandCapacity = commandCapacity;
        plan = {};
        plan.count = {};
        plan.count.work = work;
        plan.count.workOffsets = sceneOffsets;
        plan.count.meshes = meshesAddress;
        plan.count.geometry = geometryAddress;
        plan.count.aliases = aliasAddress;
        plan.count.counts = counts;
        plan.count.selectedCount = f.candidateCount;
        plan.count.workCapacity = extent;
        plan.count.meshCount = meshCount;
        plan.count.geometryCount = geometryCount;
        plan.count.aliasCount = aliasCount;
        plan.scanBlock = {counts, offsets, sums, extent, scanBlocks};
        plan.scanGroups = {sums, bases, 0u, scanBlocks, 0xFFFFFFFFu};
        plan.scanAdd = {offsets, sums, bases, extent, scanBlocks};
        plan.scatter = {};
        plan.scatter.work = work;
        plan.scatter.sceneWorkOffsets = sceneOffsets;
        plan.scatter.meshletOffsets = offsets;
        plan.scatter.meshes = meshesAddress;
        plan.scatter.geometry = geometryAddress;
        plan.scatter.aliases = aliasAddress;
        plan.scatter.clusters = clustersAddress;
        plan.scatter.instances = instancesAddress;
        plan.scatter.view = viewAddress;
        plan.scatter.candidates = candidates;
        plan.scatter.sceneCandidateCount = f.candidateCount;
        plan.scatter.workCapacity = extent;
        plan.scatter.meshCount = meshCount;
        plan.scatter.geometryCount = geometryCount;
        plan.scatter.aliasCount = aliasCount;
        plan.scatter.clusterCount = clusterCount;
        plan.scatter.instanceCount = instanceCount;
        plan.scatter.candidateCapacity = candidateCapacity;
        plan.scatter.indexBase = clusterIndexBase;
        plan.scatter.params = paramsBda;
        plan.scatter.temporalPhase = 0u; // caller overrides per temporal phase
        plan.psoCount = {
            candidates, offsets, psoBlocksBda, extent, candidateCapacity, psoBlocks, 0u};
        // The #301 scan, unchanged: workOffsets = the meshlet offsets (the
        // total lives at index candidateCount = the work extent), and
        // workCapacity = the candidate capacity that total is checked
        // against. Its internal consistency checks hold verbatim.
        plan.psoScan = {};
        plan.psoScan.blockCounts = psoBlocksBda;
        plan.psoScan.blockBases = psoBasesBda;
        plan.psoScan.classCounts = classCounts;
        plan.psoScan.workOffsets = offsets;
        plan.psoScan.blockCount = psoBlocks;
        plan.psoScan.commandCapacity = commandCapacity;
        plan.psoScan.candidateCount = extent;
        plan.psoScan.workCapacity = candidateCapacity;
        std::copy_n(binOffsets, 4, plan.psoScan.binOffsets);
        std::copy_n(binCapacities, 4, plan.psoScan.binCapacities);
        plan.psoScatter = {};
        plan.psoScatter.candidates = candidates;
        plan.psoScatter.meshletOffsets = offsets;
        plan.psoScatter.blockBases = psoBasesBda;
        plan.psoScatter.classCounts = classCounts;
        plan.psoScatter.commands = commands;
        plan.psoScatter.clusterIds = clusterIds;
        plan.psoScatter.workCapacity = extent;
        plan.psoScatter.candidateCapacity = candidateCapacity;
        plan.psoScatter.blockCount = psoBlocks;
        plan.psoScatter.commandCapacity = commandCapacity;
        std::copy_n(binOffsets, 4, plan.psoScatter.binOffsets);
        std::copy_n(binCapacities, 4, plan.psoScatter.binCapacities);
        plan.commands = f.meshletCommands;
        plan.classCounts = f.meshletClassCounts;
        plan.clusterIds = f.meshletClusterIds;
        plan.candidateCapacity = candidateCapacity;
        plan.commandCapacity = commandCapacity;
        plan.workCapacity = extent;
        plan.psoBlocks = psoBlocks;
        plan.scanBlocks = scanBlocks;
        std::copy_n(binOffsets, 4, plan.binOffsets);
        std::copy_n(binCapacities, 4, plan.binCapacities);
        return true;
    }

    // Register the actual verdict allocation as a render-graph compute output.
    // BDA accesses are otherwise invisible to render-graph dependency tracking.
    [[nodiscard]] smvk::BufferHandle VerdictBuffer(uint32_t flight) const {
        return flight < Flights ? smvk::BufferHandle(flight_[flight].verdicts)
                                : smvk::BufferHandle{};
    }

    [[nodiscard]] smvk::BufferHandle RasterWorkBuffer(uint32_t flight) const {
        return flight < Flights ? smvk::BufferHandle(flight_[flight].workOutput)
                                : smvk::BufferHandle{};
    }

    // Streaming-demand feedback buffer (the LOD work selector's DemandEntry
    // stream): read back by the CPU so GeometryStreamer sees GPU-selected
    // drawn/desired LODs. Empty when the flight never prepared work.
    [[nodiscard]] smvk::BufferHandle WorkDemandBuffer(uint32_t flight) const {
        return flight < Flights ? smvk::BufferHandle(flight_[flight].workDemand)
                                : smvk::BufferHandle{};
    }

    void MarkDispatched(uint32_t flight) {
        if (flight >= Flights)
            return;
        auto& f = flight_[flight];
        if (f.prepared) {
            f.pending = f.validate;
            f.prepared = false;
        }
    }

    [[nodiscard]] uint64_t Compared() const {
        return tested_;
    }
    [[nodiscard]] uint64_t Mismatches() const {
        return mismatches_;
    }
    [[nodiscard]] uint64_t CompactMismatches() const {
        return compactMismatches_;
    }
    [[nodiscard]] uint64_t WorkMismatches() const {
        return workMismatches_;
    }
    [[nodiscard]] uint64_t IndirectMismatches() const {
        return indirectMismatches_;
    }

    // Fused-path validation readback (test/debug): the work-record count the
    // fused -> expand -> compact -> work chain produced. Call only after the
    // flight's fence. UINT32_MAX on any failure (never a false zero).
    [[nodiscard]] uint32_t ReadbackWorkCount(smvk::ResourceManager& ctx, uint32_t flight) {
        if (flight >= Flights)
            return UINT32_MAX;
        auto& f = flight_[flight];
        if (!f.workPrepared || f.workCandidates == 0 || f.workOffsets.empty())
            return UINT32_MAX;
        uint32_t count = 0;
        if (!ctx.DownloadDataFromBuffer(
                f.workOffsets, &count, sizeof(count), size_t(f.workCandidates) * sizeof(uint32_t)))
            return UINT32_MAX;
        f.workPrepared = false;
        return count;
    }

    // Non-mutating compact-count readback (diagnostic): the terminal prefix
    // offset == the number of visible verdicts the compaction admitted. Reads
    // the PREVIOUS flight's result (the current frame's compact has not run
    // yet when the caller dispatches), so it is one frame stale by design.
    [[nodiscard]] uint32_t ReadbackCompactCount(smvk::ResourceManager& ctx, uint32_t flight) const {
        if (flight >= Flights)
            return UINT32_MAX;
        const auto& f = flight_[flight];
        if (!f.compactPrepared || f.groupCount == 0 || f.offsets.empty())
            return UINT32_MAX;
        uint32_t total = 0;
        if (!ctx.DownloadDataFromBuffer(
                f.offsets, &total, sizeof(total), size_t(f.groupCount) * sizeof(uint32_t)))
            return UINT32_MAX;
        return total;
    }

  private:
    struct Flight {
        smvk::Holder<smvk::BufferHandle> ranges{}, view{}, verdicts{};
        smvk::Holder<smvk::BufferHandle> counts{}, offsets{}, compact{};
        size_t countsSize = 0, offsetsSize = 0, compactSize = 0;
        uint32_t groupCount = 0;
        std::vector<InstanceCullVerdict> expectedCompact{};
        bool compactPrepared = false;
        smvk::Holder<smvk::BufferHandle> workChoices{}, workCounts{}, workOffsets{}, workOutput{};
        smvk::Holder<smvk::BufferHandle> workDemand{};
        smvk::Holder<smvk::BufferHandle> workBlockSums{}, workBlockBases{};
        size_t workBlockSumsSize = 0, workBlockBasesSize = 0;
        size_t workChoicesSize = 0, workCountsSize = 0, workOffsetsSize = 0, workOutputSize = 0;
        size_t workDemandSize = 0;
        std::vector<SceneSubmeshWork> expectedWork{};
        uint32_t workCandidates = 0;
        bool workPrepared = false;
        smvk::Holder<smvk::BufferHandle> indirectArgs{}, indirectVerified{};
        smvk::Holder<smvk::BufferHandle> rasterCommands{};
        size_t rasterSize = 0;
        // Compact-meshlet chain (production only; the validate fixtures
        // stay on the four-bin path). All capacities CPU-proved per flight.
        smvk::Holder<smvk::BufferHandle> meshletCounts{}, meshletOffsets{};
        smvk::Holder<smvk::BufferHandle> meshletBlockSums{}, meshletBlockBases{};
        smvk::Holder<smvk::BufferHandle> meshletCandidates{};
        smvk::Holder<smvk::BufferHandle> meshletPsoBlocks{}, meshletPsoBases{};
        smvk::Holder<smvk::BufferHandle> meshletClassCounts{};
        smvk::Holder<smvk::BufferHandle> meshletCommands{};
        smvk::Holder<smvk::BufferHandle> meshletClusterIds{};
        smvk::Holder<smvk::BufferHandle> meshletScatterParams{};
        size_t meshletCountsSize = 0, meshletOffsetsSize = 0;
        size_t meshletBlockSumsSize = 0, meshletBlockBasesSize = 0;
        size_t meshletCandidatesSize = 0;
        size_t meshletPsoBlocksSize = 0, meshletPsoBasesSize = 0;
        size_t meshletClassCountsSize = 0, meshletCommandsSize = 0;
        size_t meshletClusterIdsSize = 0;
        size_t meshletScatterParamsSize = 0;
        uint32_t meshletCandidateCapacity = 0;
        uint32_t meshletCommandCapacity = 0;
        size_t indirectVerifiedSize = 0;
        uint32_t indirectCapacity = 0;
        bool indirectPrepared = false;
        size_t rangesSize = 0, verdictSize = 0;
        std::vector<InstanceCullVerdict> expected{};
        uint32_t candidateCount = 0;
        bool validate = true;
        bool pending = false, prepared = false;
    };
    static bool Ensure(smvk::ResourceManager& ctx,
                       smvk::Holder<smvk::BufferHandle>& holder,
                       size_t& capacity,
                       size_t minimum,
                       const char* label) {
        if (!holder.empty() && capacity >= minimum)
            return true;
        size_t n = std::max<size_t>(256, capacity);
        while (n < minimum) {
            if (n > std::numeric_limits<size_t>::max() / 2)
                return false;
            n *= 2;
        }
        auto fresh = ctx.CreateBuffer(n, smvk::BufferType_Storage, label);
        if (fresh.empty())
            return false;
        // This flight was acquired before Prepare. Submit unrelated copies
        // queued during frame setup so retiring the previous scratch buffer
        // does not force a synchronous wait for the whole upload queue.
        if (!holder.empty())
            ctx.FlushUploadsLocal();
        holder = std::move(fresh);
        capacity = n;
        return true;
    }
    std::array<Flight, Flights> flight_{};
    uint64_t tested_ = 0, mismatches_ = 0, compactMismatches_ = 0, workMismatches_ = 0,
             indirectMismatches_ = 0;
};

} // namespace tour::gpu_scene
